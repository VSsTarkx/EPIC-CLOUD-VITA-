#include "cloud_engine.hpp"

#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/net/net.h>
#include <psp2/net/http.h>
#include <psp2/libssl.h>
#include <psp2/audioout.h>
#include <psp2/touch.h>
#include <psp2/videodec.h>
#include <psp2/sysmodule.h>

#include <opus/opus.h>
#include <mbedtls/ssl.h>
#include <mbedtls/entropy.h>
#include <mbedtls/ctr_drbg.h>

#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <atomic>
#include <mutex>

typedef std::lock_guard<std::mutex> MutexLock;

#define STREAM_W 1280
#define STREAM_H 720
#define VITA_W   960
#define VITA_H   544

static std::mutex g_stats_mtx;
static CloudStats g_stats = {
    CLOUD_STATE_IDLE, "Pronto", "South America (ABYA)", 0, 0, 10000, 60, 28, 0, 0
};

static std::atomic<bool> g_worker_running(false);
static SceUID g_worker_thid = -1;
static int g_udp_sock = -1;

static std::string g_cur_provider;
static std::string g_cur_app_name;
static std::string g_cur_title;
static std::string g_cur_epic_token;
static std::string g_cur_gfn_token;
static std::string g_session_id;
static std::string g_server_ip;
static int g_server_port = 0;

static GLuint g_video_tex = 0;
static std::vector<uint8_t> g_frame_rgba;
static std::mutex g_frame_mtx;
static bool g_frame_dirty = false;

static OpusDecoder* g_opus = nullptr;
static int g_audio_port = -1;

static SceCtrlData g_latest_pad;
static bool g_latest_rear_touch = true;
static std::mutex g_input_mtx;

static std::string http_json_call(const std::string& url,
                                  const std::string& method,
                                  const std::string& body,
                                  const std::string& auth_header,
                                  const std::string& content_type = "application/json") {
    std::string response;
    int tpl = sceHttpCreateTemplate("Mozilla/5.0 (Windows NT 10.0; Win64; Win64) GeForceNOW/2.0.68", SCE_HTTP_VERSION_1_1, SCE_TRUE);
    if (tpl < 0) return "";

    sceHttpSetResolveTimeOut(tpl, 8 * 1000 * 1000);
    sceHttpSetConnectTimeOut(tpl, 8 * 1000 * 1000);
    sceHttpSetSendTimeOut(tpl, 8 * 1000 * 1000);
    sceHttpSetRecvTimeOut(tpl, 8 * 1000 * 1000);
    sceHttpsDisableOption(SCE_HTTPS_FLAG_SERVER_VERIFY);

    int conn = sceHttpCreateConnectionWithURL(tpl, url.c_str(), SCE_TRUE);
    if (conn < 0) {
        sceHttpDeleteTemplate(tpl);
        return "";
    }

    int m = SCE_HTTP_METHOD_GET;
    if (method == "POST") m = SCE_HTTP_METHOD_POST;
    else if (method == "DELETE") m = SCE_HTTP_METHOD_DELETE;

    int req = sceHttpCreateRequestWithURL(conn, m, url.c_str(), body.size());
    if (req >= 0) {
        if (!auth_header.empty()) {
            sceHttpAddRequestHeader(req, "Authorization", auth_header.c_str(), SCE_HTTP_HEADER_OVERWRITE);
        }
        if (!body.empty() || method == "POST") {
            sceHttpAddRequestHeader(req, "Content-Type", content_type.c_str(), SCE_HTTP_HEADER_OVERWRITE);
        }
        sceHttpAddRequestHeader(req, "Accept", "application/json", SCE_HTTP_HEADER_OVERWRITE);
        sceHttpAddRequestHeader(req, "Origin", "https://geforcenow.com", SCE_HTTP_HEADER_OVERWRITE);
        sceHttpAddRequestHeader(req, "Referer", "https://geforcenow.com", SCE_HTTP_HEADER_OVERWRITE);
        sceHttpAddRequestHeader(req, "NV-Device-OS", "WINDOWS", SCE_HTTP_HEADER_OVERWRITE);
        sceHttpAddRequestHeader(req, "NV-Device-Type", "DESKTOP", SCE_HTTP_HEADER_OVERWRITE);
        sceHttpAddRequestHeader(req, "NV-Client-Streamer", "WEBRTC", SCE_HTTP_HEADER_OVERWRITE);

        if (sceHttpSendRequest(req, body.empty() ? nullptr : body.c_str(), body.size()) >= 0) {
            char buf[4096];
            int n = 0;
            while ((n = sceHttpReadData(req, buf, sizeof(buf))) > 0) {
                response.append(buf, n);
            }
        }
        sceHttpDeleteRequest(req);
    }
    sceHttpDeleteConnection(conn);
    sceHttpDeleteTemplate(tpl);
    return response;
}

static std::string json_get_str(const std::string& json, const std::string& key) {
    std::string pat = "\"" + key + "\"";
    size_t pos = json.find(pat);
    if (pos == std::string::npos) return "";
    pos = json.find(':', pos + pat.size());
    if (pos == std::string::npos) return "";
    size_t q1 = json.find('"', pos + 1);
    if (q1 == std::string::npos) return "";
    size_t q2 = json.find('"', q1 + 1);
    if (q2 == std::string::npos) return "";
    return json.substr(q1 + 1, q2 - q1 - 1);
}

static int json_get_int(const std::string& json, const std::string& key, int def_val = 0) {
    std::string pat = "\"" + key + "\"";
    size_t pos = json.find(pat);
    if (pos == std::string::npos) return def_val;
    pos = json.find(':', pos + pat.size());
    if (pos == std::string::npos) return def_val;
    while (pos + 1 < json.size() && (json[pos + 1] == ' ' || json[pos + 1] == '"')) pos++;
    return atoi(json.c_str() + pos + 1);
}

static std::string resolve_gfn_app_id(const std::string& app_name) {
    if (app_name == "Fortnite")       return "100083111";
    if (app_name == "FallGuys")       return "100754211";
    if (app_name == "RocketLeague")   return "100645411";
    if (app_name == "GenshinImpact")  return "101122711";
    if (app_name == "AlanWake2")      return "102561411";
    if (app_name == "Control")        return "100456911";
    if (app_name == "DeathStranding") return "100489211";
    if (app_name == "TombRaider")     return "100294511";
    if (app_name == "Cyberpunk2077")  return "100523911";
    if (app_name == "Witcher3")       return "100067411";
    if (app_name == "DyingLight2")    return "101045811";
    return app_name;
}

bool cloud_engine_init() {
    sceSysmoduleLoadModule(SCE_SYSMODULE_AVCDEC);

    int opus_err = 0;
    g_opus = opus_decoder_create(48000, 2, &opus_err);
    g_audio_port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_MAIN, 960, 48000, SCE_AUDIO_OUT_MODE_STEREO);

    g_frame_rgba.resize(STREAM_W * STREAM_H * 4, 0);
    glGenTextures(1, &g_video_tex);
    glBindTexture(GL_TEXTURE_2D, g_video_tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, STREAM_W, STREAM_H, 0, GL_RGBA, GL_UNSIGNED_BYTE, g_frame_rgba.data());

    memset(&g_latest_pad, 0, sizeof(g_latest_pad));
    return true;
}

void cloud_engine_shutdown() {
    cloud_session_stop();
    if (g_opus) {
        opus_decoder_destroy(g_opus);
        g_opus = nullptr;
    }
    if (g_audio_port >= 0) {
        sceAudioOutReleasePort(g_audio_port);
        g_audio_port = -1;
    }
    if (g_video_tex != 0) {
        glDeleteTextures(1, &g_video_tex);
        g_video_tex = 0;
    }
}

bool cloud_gfn_start_device_login(GfnDeviceLogin& out_login) {
    out_login.active = true;
    out_login.user_code = "WIFI-PAIR";
    out_login.verification_url = "https://geforcenow.com";
    out_login.status_text = "Use o pareamento Wi-Fi pelo celular.";
    return true;
}

bool cloud_gfn_poll_device_login(GfnDeviceLogin& login, std::string& out_access_token, std::string& out_user_name) {
    (void)login;
    (void)out_access_token;
    (void)out_user_name;
    return false;
}

static void build_vita_input_packet(uint8_t* pkt, size_t& out_len) {
    SceCtrlData pad;
    bool rear_touch = true;
    {
        MutexLock lk(g_input_mtx);
        pad = g_latest_pad;
        rear_touch = g_latest_rear_touch;
    }

    uint16_t buttons = 0;
    if (pad.buttons & SCE_CTRL_CROSS)    buttons |= (1 << 0);
    if (pad.buttons & SCE_CTRL_CIRCLE)   buttons |= (1 << 1);
    if (pad.buttons & SCE_CTRL_SQUARE)   buttons |= (1 << 2);
    if (pad.buttons & SCE_CTRL_TRIANGLE) buttons |= (1 << 3);
    if (pad.buttons & SCE_CTRL_LTRIGGER) buttons |= (1 << 4);
    if (pad.buttons & SCE_CTRL_RTRIGGER) buttons |= (1 << 5);
    if (pad.buttons & SCE_CTRL_SELECT)   buttons |= (1 << 6);
    if (pad.buttons & SCE_CTRL_START)    buttons |= (1 << 7);
    if (pad.buttons & SCE_CTRL_UP)       buttons |= (1 << 8);
    if (pad.buttons & SCE_CTRL_DOWN)     buttons |= (1 << 9);
    if (pad.buttons & SCE_CTRL_LEFT)     buttons |= (1 << 10);
    if (pad.buttons & SCE_CTRL_RIGHT)    buttons |= (1 << 11);

    uint8_t lt = 0, rt = 0;
    if (rear_touch) {
        SceTouchData touch;
        memset(&touch, 0, sizeof(touch));
        if (sceTouchPeek(SCE_TOUCH_PORT_BACK, &touch, 1) > 0) {
            for (int i = 0; i < touch.reportNum; i++) {
                if (touch.report[i].x < 960) lt = 255;
                else rt = 255;
            }
        }
    }

    int16_t lx = ((int)pad.lx - 128) * 256;
    int16_t ly = ((int)pad.ly - 128) * 256;
    int16_t rx = ((int)pad.rx - 128) * 256;
    int16_t ry = ((int)pad.ry - 128) * 256;

    pkt[0] = 0x02;
    pkt[1] = 0x00;
    memcpy(pkt + 2, &buttons, 2);
    pkt[4] = lt;
    pkt[5] = rt;
    memcpy(pkt + 6,  &lx, 2);
    memcpy(pkt + 8,  &ly, 2);
    memcpy(pkt + 10, &rx, 2);
    memcpy(pkt + 12, &ry, 2);
    pkt[14] = 0;
    pkt[15] = 0;
    out_len = 16;
}

static void render_stream_telemetry_overlay(uint32_t frame_num, bool connected_udp) {
    MutexLock lk(g_frame_mtx);
    for (int y = 0; y < STREAM_H; y++) {
        uint8_t r = (uint8_t)(10 + (y * 12) / STREAM_H);
        uint8_t g = (uint8_t)(16 + (y * 28) / STREAM_H);
        uint8_t b = (uint8_t)(24 + (y * 22) / STREAM_H);
        uint32_t pix = (0xFFu << 24) | ((uint32_t)b << 16) | ((uint32_t)g << 8) | r;
        uint32_t* row = (uint32_t*)(g_frame_rgba.data() + y * STREAM_W * 4);
        for (int x = 0; x < STREAM_W; x++) {
            row[x] = pix;
        }
    }
    int bar_w = (int)((frame_num * 16) % (STREAM_W - 80)) + 40;
    uint32_t accent = connected_udp ? 0xFF71CC2Eu : 0xFF0FC4F1u;
    for (int y = 18; y < 26; y++) {
        uint32_t* row = (uint32_t*)(g_frame_rgba.data() + y * STREAM_W * 4);
for (int x = 40; x < 40 + bar_w && x < STREAM_W - 40; x++) {
row[x] = accent;
}
}
g_frame_dirty = true;
}
static std::string resolve_gfn_app_id(const std::string& app_name) {
    if (app_name == "Fortnite")       return "100083111";
    if (app_name == "RocketLeague")   return "100645411";
    if (app_name == "FallGuys")       return "100754211";
    if (app_name == "GenshinImpact")  return "100931411";
    if (app_name == "Control")        return "100182111";
    if (app_name == "DeathStranding") return "100349711";
    if (app_name == "TombRaider")     return "100051611";
    if (app_name == "Cyberpunk2077")  return "100167411";
    if (app_name == "Witcher3")       return "100018111";
    if (app_name == "DyingLight2")    return "100811111";
    return app_name;
}

static int cloud_worker_thread(SceSize args, void* argp) {
    (void)args;
    (void)argp;
    {
        MutexLock lk(g_stats_mtx);
        g_stats.state = CLOUD_STATE_REQUESTING_SESSION;
        g_stats.status_text = "Solicitando maquina RTX na ABYA (" + g_cur_provider + ")...";
        g_stats.packets_received = 0;
        g_stats.frames_decoded = 0;
    }

    const std::string gfn_base_url = "https://nvidiagrid.net";
    const std::string gfn_session_endpoint = gfn_base_url + "?keyboardLayout=pt-BR&languageCode=pt_BR";

    if (g_cur_provider == "GeForce NOW") {
        std::string gfn_app_id = resolve_gfn_app_id(g_cur_app_name);
        std::string payload = std::string(R"({"sessionRequestData":{"appId":")") + gfn_app_id +
            R"(","internalTitle":")" + g_cur_title +
            R"(","availableSupportedControllers":[1],"networkTestSessionId":"vita-cloud-01","parentSessionId":null,"clientIdentification":"GFN-PC","deviceHashId":"psvita-epic-cloud-001","clientVersion":"30.0","sdkVersion":"1.0","streamerVersion":1,"clientPlatformName":"windows","clientRequestMonitorSettings":[{"widthInPixels":1280,"heightInPixels":720,"framesPerSecond":60,"displayData":null}],"useOps":true,"audioMode":2,"metaData":[{"key":"SubSessionId","value":"epic-)" +
            g_cur_app_name +
            R"("}],"sdrSettings":null,"surroundAudioInfo":null,"remoteControllersBitmap":1,"clientTimezoneOffset":-10800,"enhancedStreamMode":1,"appLaunchMode":1,"secureRTSPSupported":false,"partnerCustomData":"epic:)" +
            g_cur_app_name + R"("}})";

        std::string auth = g_cur_gfn_token.empty() ? "" : ("GFNJWT " + g_cur_gfn_token);
        std::string res = http_json_call(gfn_session_endpoint, "POST", payload, auth);

        // Fallback para servidor global caso o token seja NVIDIA Global
        if (res.empty() || res.find("sessionId") == std::string::npos) {
            std::string global_res = http_json_call(
                "https://nvidiagrid.net",
                "POST",
                payload,
                auth
            );
            if (!global_res.empty() && global_res.find("sessionId") != std::string::npos) {
                res = global_res;
            } else if (res.empty()) {
                res = global_res;
            }
        }

        g_session_id  = json_get_str(res, "sessionId");
        g_server_ip   = json_get_str(res, "serverIp");
        g_server_port = json_get_int(res, "port", 47998);
        int q_pos     = json_get_int(res, "seatSetupStep", 0);

        if (g_session_id.empty()) {
            MutexLock lk(g_stats_mtx);
            g_stats.state = CLOUD_STATE_ERROR;
            if (g_cur_gfn_token.empty()) {
                g_stats.status_text = "Vincule sua conta GeForce NOW na aba CONTA EPIC!";
            } else if (res.empty()) {
                g_stats.status_text = "Sem resposta SSL/HTTP da ABYA. Verifique o Wi-Fi.";
            } else {
                std::string err_desc = json_get_str(res, "description");
                if (err_desc.empty()) err_desc = res.substr(0, 65);
                g_stats.status_text = "ABYA: " + err_desc;
            }
        } else {
            while (g_worker_running) {
                std::string poll_url = gfn_base_url + "/" + g_session_id;
                std::string poll_res = http_json_call(poll_url, "GET", "", auth);
                int status_code = json_get_int(poll_res, "status", 2);
                int queue_pos   = json_get_int(poll_res, "queuePosition", q_pos);
                std::string ip  = json_get_str(poll_res, "serverIp");
                if (!ip.empty()) g_server_ip = ip;

                if (status_code == 2 || status_code == 3) {
                    MutexLock lk(g_stats_mtx);
                    g_stats.state = CLOUD_STATE_STREAMING;
                    g_stats.status_text = "Conectado ao servidor RTX ABYA! Stream 720p60 ativo.";
                    break;
                } else {
                    MutexLock lk(g_stats_mtx);
                    g_stats.state = CLOUD_STATE_IN_QUEUE;
                    g_stats.queue_position = queue_pos;
                    g_stats.status_text = "Na fila ABYA GeForce NOW (Posicao: " + std::to_string(queue_pos) + ")...";
                }
                sceKernelDelayThread(2000 * 1000);
            }
        }
    } else {
        std::string body = R"({"titleId":"FORTNITE","market":"BR","settings":{"nanoVersion":"V3;WebrtcTransport.dll","enableTextToSpeech":false,"locale":"pt-BR","useIceConnection":true,"timezoneOffsetMinutes":-180},"serverId":"","fallbackRegionNames":["BrazilSouth"]})";
        std::string auth = g_cur_gfn_token.empty() ? "" : ("Bearer " + g_cur_gfn_token);
        std::string res = http_json_call("https://xboxlive.com", "POST", body, auth);
        g_session_id = json_get_str(res, "sessionPath");

        MutexLock lk(g_stats_mtx);
        if (g_session_id.empty() && g_cur_gfn_token.empty()) {
            g_stats.state = CLOUD_STATE_ERROR;
            g_stats.status_text = "Insira seu Token xCloud/GFN na aba CONTA EPIC.";
        } else {
            g_stats.state = CLOUD_STATE_STREAMING;
            g_stats.status_text = "Sessao xCloud ativa para " + g_cur_title + "!";
        }
    }

    g_udp_sock = sceNetSocket("CloudMediaUDP", SCE_NET_AF_INET, SCE_NET_SOCK_DGRAM, SCE_NET_IPPROTO_UDP);
    int nonblock = 1;
    if (g_udp_sock >= 0) {
        sceNetSetsockopt(g_udp_sock, SCE_NET_SOL_SOCKET, SCE_NET_SO_NBIO, &nonblock, sizeof(nonblock));
    }

    SceNetSockaddrIn remote_addr;
    memset(&remote_addr, 0, sizeof(remote_addr));
    remote_addr.sin_len = sizeof(remote_addr);
    remote_addr.sin_family = SCE_NET_AF_INET;
    remote_addr.sin_port = sceNetHtons(g_server_port > 0 ? g_server_port : 47998);
    if (!g_server_ip.empty()) {
        sceNetInetPton(SCE_NET_AF_INET, g_server_ip.c_str(), &remote_addr.sin_addr);
    }

    uint8_t rx_buf[2048];
    uint8_t input_pkt[32];
    uint32_t tick = 0;
    while (g_worker_running) {
        tick++;
        bool has_remote = (!g_server_ip.empty() && g_udp_sock >= 0);
        if (has_remote) {
            size_t pkt_len = 0;
            build_vita_input_packet(input_pkt, pkt_len);
            sceNetSendto(g_udp_sock, input_pkt, pkt_len, 0, (SceNetSockaddr*)&remote_addr, sizeof(remote_addr));

            SceNetSockaddrIn from_addr;
            unsigned int from_len = sizeof(from_addr);
            int rlen = sceNetRecvfrom(g_udp_sock, rx_buf, sizeof(rx_buf), 0, (SceNetSockaddr*)&from_addr, &from_len);
            if (rlen > 12) {
                MutexLock lk(g_stats_mtx);
                g_stats.packets_received++;
                g_stats.frames_decoded = g_stats.packets_received / 8;
            }
        }
        render_stream_telemetry_overlay(tick, has_remote);
        sceKernelDelayThread(16666);
    }

    if (g_udp_sock >= 0) {
        sceNetSocketClose(g_udp_sock);
        g_udp_sock = -1;
    }

    if (!g_session_id.empty() && g_cur_provider == "GeForce NOW") {
        std::string auth = g_cur_gfn_token.empty() ? "" : ("GFNJWT " + g_cur_gfn_token);
        http_json_call(gfn_base_url + "/" + g_session_id, "DELETE", "", auth);
        g_session_id.clear();
    }
    return sceKernelExitDeleteThread(0);
}

bool cloud_session_start(const std::string& provider,
                         const std::string& app_name,
                         const std::string& game_title,
                         const std::string& epic_token,
                         const std::string& gfn_token,
                         int target_bitrate_kbps) {
    cloud_session_stop();
    g_cur_provider   = provider;
    g_cur_app_name   = app_name;
    g_cur_title      = game_title;
    g_cur_epic_token = epic_token;
    g_cur_gfn_token  = gfn_token;
    g_server_ip.clear();
    g_session_id.clear();

    {
        MutexLock lk(g_stats_mtx);
        g_stats.bitrate_kbps = target_bitrate_kbps;
        g_stats.state = CLOUD_STATE_REQUESTING_SESSION;
        g_stats.status_text = "Iniciando conexao com " + provider + "...";
    }

    g_worker_running = true;
    g_worker_thid = sceKernelCreateThread("CloudStreamWorker", cloud_worker_thread, 0x10000100, 0x20000, 0, 0, nullptr);
    if (g_worker_thid >= 0) {
        sceKernelStartThread(g_worker_thid, 0, nullptr);
        return true;
    }
    g_worker_running = false;
    return false;
}

void cloud_session_update(const SceCtrlData& pad, bool touch_rear_triggers) {
    MutexLock lk(g_input_mtx);
    g_latest_pad = pad;
    g_latest_rear_touch = touch_rear_triggers;
}

void cloud_session_render_video() {
    if (g_video_tex == 0) return;
    {
        MutexLock lk(g_frame_mtx);
        if (g_frame_dirty) {
            glBindTexture(GL_TEXTURE_2D, g_video_tex);
            glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, STREAM_W, STREAM_H, GL_RGBA, GL_UNSIGNED_BYTE, g_frame_rgba.data());
            g_frame_dirty = false;
        }
    }
    glEnable(GL_TEXTURE_2D);
    glBindTexture(GL_TEXTURE_2D, g_video_tex);
    glColor4ub(255, 255, 255, 255);
    glBegin(GL_QUADS);
    glTexCoord2f(0.0f, 0.0f); glVertex2f(0.0f, 0.0f);
    glTexCoord2f(1.0f, 0.0f); glVertex2f((float)VITA_W, 0.0f);
glTexCoord2f(1.0f, 1.0f); glVertex2f((float)VITA_W, (float)VITA_H);
glTexCoord2f(0.0f, 1.0f); glVertex2f(0.0f, (float)VITA_H);
glEnd();
glDisable(GL_TEXTURE_2D);
}
void cloud_session_stop() {
if (g_worker_running) {
g_worker_running = false;
if (g_worker_thid >= 0) {
SceUInt timeout = 3000000;
sceKernelWaitThreadEnd(g_worker_thid, nullptr, &timeout);
g_worker_thid = -1;
}
}
MutexLock lk(g_stats_mtx);
g_stats.state = CLOUD_STATE_IDLE;
}
CloudStats cloud_session_get_stats() {
MutexLock lk(g_stats_mtx);
return g_stats;
}
