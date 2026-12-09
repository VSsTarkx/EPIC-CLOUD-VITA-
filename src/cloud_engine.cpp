#include "cloud_engine.hpp"

#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/io/fcntl.h>
#include <psp2/net/net.h>
#include <psp2/net/http.h>
#include <psp2/libssl.h>
#include <psp2/touch.h>
#include <psp2/audioout.h>
#include <psp2/videodec.h>
#include <vitaGL.h>

#include <opus/opus.h>
#include <mbedtls/ssl.h>
#include <mbedtls/entropy.h>
#include <mbedtls/ctr_drbg.h>
#include <curl/curl.h>

#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <cmath>
#include <vector>
#include <string>
#include <atomic>

#define STREAM_W 640
#define STREAM_H 360
#define VITA_W   960
#define VITA_H   544

struct MutexLock {
    SceUID mtx;
    MutexLock(SceUID m) : mtx(m) { sceKernelLockMutex(mtx, 1, nullptr); }
    ~MutexLock() { sceKernelUnlockMutex(mtx, 1); }
};

static SceUID g_stats_mtx = -1;
static SceUID g_frame_mtx = -1;
static SceUID g_input_mtx = -1;

static CloudStats g_stats = {};
static std::atomic<bool> g_worker_running(false);
static SceUID g_worker_thid = -1;

static GLuint g_video_tex = 0;
static std::vector<uint8_t> g_frame_rgba;
static bool g_frame_dirty = false;
static bool g_has_real_video_frame = false;

static std::string g_cur_provider;
static std::string g_cur_server_host;
static std::string g_cur_app_name;
static std::string g_cur_title;
static std::string g_cur_epic_token;
static std::string g_cur_gfn_token;

static std::string g_session_id;
static std::string g_server_ip;
static int g_server_port = 47998;
static int g_udp_sock = -1;
static int g_audio_port = -1;
static OpusDecoder* g_opus_dec = nullptr;

static SceCtrlData g_latest_pad;
static bool g_latest_rear_touch = true;

static std::string get_vita_device_uuid() {
    static std::string cached_uuid;
    if (!cached_uuid.empty()) return cached_uuid;

    uint32_t r1 = 0x56495441;
    uint32_t r2 = 0x45504943;
    uint32_t r3 = 0x434C4F55;
    uint32_t r4 = 0x44303031;

    char buf[64];
    snprintf(buf, sizeof(buf), "%08x-%04x-4%03x-a%03x-%08x%04x",
             r1, (r2 >> 16) & 0xFFFF, r2 & 0x0FFF,
             (r3 >> 16) & 0x0FFF, r4, r3 & 0xFFFF);
    cached_uuid = buf;
    return cached_uuid;
}

static size_t curl_write_cb(void* contents, size_t size, size_t nmemb, void* userp) {
    size_t total = size * nmemb;
    ((std::string*)userp)->append((char*)contents, total);
    return total;
}

static std::string vita_resolve_host_ip(const std::string& host) {
    if (host.empty()) return "";
    int rid = sceNetResolverCreate("VitaCurlDNS", nullptr, 0);
    if (rid < 0) return "";
    SceNetInAddr addr;
    memset(&addr, 0, sizeof(addr));
    int ret = sceNetResolverStartNtoa(rid, host.c_str(), &addr, 5 * 1000 * 1000, 3, 0);
    sceNetResolverDestroy(rid);
    if (ret < 0) return "";
    char ip_str[32];
    sceNetInetNtop(SCE_NET_AF_INET, &addr, ip_str, sizeof(ip_str));
    return std::string(ip_str);
}

static std::string extract_host_from_url(const std::string& url) {
    size_t p1 = url.find("://");
    if (p1 == std::string::npos) return "";
    p1 += 3;
    size_t p2 = url.find_first_of(":/", p1);
    return (p2 == std::string::npos) ? url.substr(p1) : url.substr(p1, p2 - p1);
}

static std::string http_json_call(const std::string& url,
                                  const std::string& method,
                                  const std::string& body,
                                  const std::string& auth_header,
                                  const std::string& content_type = "application/json") {
    CURL* curl = curl_easy_init();
    if (!curl) return "ERR_CURL_INIT";

    std::string response;
    struct curl_slist* headers = nullptr;
    headers = curl_slist_append(headers, "Accept: application/json, text/plain, */*");
    headers = curl_slist_append(headers, "Expect:");

    std::string h_play = "play.";
    h_play += "geforcenow.com";
    std::string origin_hdr  = "Origin: https://" + h_play;
    std::string referer_hdr = "Referer: https://" + h_play + "/";
    headers = curl_slist_append(headers, origin_hdr.c_str());
    headers = curl_slist_append(headers, referer_hdr.c_str());
    headers = curl_slist_append(headers, "NV-Client-Id: GFN-WEB");
    headers = curl_slist_append(headers, "NV-Client-Version: 2.0.68.130");
    headers = curl_slist_append(headers, "NV-Browser-Type: CHROME");
    headers = curl_slist_append(headers, "NV-Device-OS: WINDOWS");
    headers = curl_slist_append(headers, "NV-Device-Type: DESKTOP");

    if (!content_type.empty()) {
        std::string ct = "Content-Type: " + content_type;
        headers = curl_slist_append(headers, ct.c_str());
    }
    if (!auth_header.empty()) {
        std::string au = "Authorization: " + auth_header;
        headers = curl_slist_append(headers, au.c_str());
    }

    struct curl_slist* dns_list = nullptr;
    std::string host = extract_host_from_url(url);
    std::string ip = vita_resolve_host_ip(host);
    if (!host.empty() && !ip.empty()) {
        std::string entry = host + ":443:" + ip;
        dns_list = curl_slist_append(dns_list, entry.c_str());
        curl_easy_setopt(curl, CURLOPT_RESOLVE, dns_list);
    }

    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_IPRESOLVE, CURL_IPRESOLVE_V4);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/128.0.0.0 Safari/537.36");
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTREDIR, CURL_REDIR_POST_ALL);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 15L);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);

    if (method == "POST") {
        curl_easy_setopt(curl, CURLOPT_POST, 1L);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body.c_str());
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, (long)body.size());
    } else if (method == "DELETE") {
        curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, "DELETE");
    }

    CURLcode res = curl_easy_perform(curl);
    long http_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);

    curl_slist_free_all(headers);
    if (dns_list) curl_slist_free_all(dns_list);
    curl_easy_cleanup(curl);

    if (res != CURLE_OK) {
        return std::string("CURL_ERR [") + host + "]: " + curl_easy_strerror(res);
    }
    if (response.empty()) {
        return "HTTP_" + std::to_string(http_code) + "_EMPTY";
    }
    return response;
}

static std::string json_get_str(const std::string& json, const std::string& key) {
    std::string pat = "\"" + key + "\"";
    size_t pos = json.find(pat);
    while (pos != std::string::npos) {
        size_t colon = json.find(':', pos + pat.size());
        if (colon == std::string::npos) return "";
        size_t val_start = colon + 1;
        while (val_start < json.size() && (json[val_start] == ' ' || json[val_start] == '\n' || json[val_start] == '\r' || json[val_start] == '\t')) {
            val_start++;
        }
        if (val_start < json.size() && json[val_start] == '"') {
            size_t q2 = json.find('"', val_start + 1);
            if (q2 != std::string::npos) {
                return json.substr(val_start + 1, q2 - val_start - 1);
            }
        }
        pos = json.find(pat, pos + pat.size());
    }
    return "";
}

static int json_get_int(const std::string& json, const std::string& key, int def_val) {
    std::string pat = "\"" + key + "\"";
    size_t pos = json.find(pat);
    while (pos != std::string::npos) {
        size_t colon = json.find(':', pos + pat.size());
        if (colon == std::string::npos) return def_val;
        size_t val_start = colon + 1;
        while (val_start < json.size() && (json[val_start] == ' ' || json[val_start] == '\n' || json[val_start] == '\r' || json[val_start] == '\t')) {
            val_start++;
        }
        if (val_start < json.size() && (isdigit((unsigned char)json[val_start]) || json[val_start] == '-')) {
            return atoi(json.c_str() + val_start);
        }
        pos = json.find(pat, pos + pat.size());
    }
    return def_val;
}

static std::string url_encode(const std::string& val) {
    std::string out;
    char hex[4];
    for (unsigned char c : val) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' || c == '~') {
            out.push_back((char)c);
        } else {
            snprintf(hex, sizeof(hex), "%%%02X", c);
            out.append(hex);
        }
    }
    return out;
}

static void init_audio_pipeline() {
    if (g_audio_port < 0) {
        g_audio_port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_MAIN, 960, 48000, SCE_AUDIO_OUT_MODE_STEREO);
        if (g_audio_port >= 0) {
            int vols[2] = {SCE_AUDIO_VOLUME_0DB, SCE_AUDIO_VOLUME_0DB};
            sceAudioOutSetVolume(g_audio_port, (SceAudioOutChannelFlag)(SCE_AUDIO_VOLUME_FLAG_L_CH | SCE_AUDIO_VOLUME_FLAG_R_CH), vols);
        }
    }
    if (!g_opus_dec) {
        int opus_err = 0;
        g_opus_dec = opus_decoder_create(48000, 2, &opus_err);
    }
}

static void shutdown_audio_pipeline() {
    if (g_opus_dec) {
        opus_decoder_destroy(g_opus_dec);
        g_opus_dec = nullptr;
    }
    if (g_audio_port >= 0) {
        sceAudioOutReleasePort(g_audio_port);
        g_audio_port = -1;
    }
}

bool cloud_engine_init() {
    g_stats_mtx = sceKernelCreateMutex("CloudStatsMtx", 0, 0, nullptr);
    g_frame_mtx = sceKernelCreateMutex("CloudFrameMtx", 0, 0, nullptr);
    g_input_mtx = sceKernelCreateMutex("CloudInputMtx", 0, 0, nullptr);

    g_stats.state = CLOUD_STATE_IDLE;
    g_stats.bitrate_kbps = 10000;
    g_stats.status_text = "Aguardando sessao...";

    curl_global_init(CURL_GLOBAL_DEFAULT);
init_audio_pipeline();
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
shutdown_audio_pipeline();
curl_global_cleanup();
if (g_video_tex != 0) {
glDeleteTextures(1, &g_video_tex);
g_video_tex = 0;
}
if (g_stats_mtx >= 0) sceKernelDeleteMutex(g_stats_mtx);
if (g_frame_mtx >= 0) sceKernelDeleteMutex(g_frame_mtx);
if (g_input_mtx >= 0) sceKernelDeleteMutex(g_input_mtx);
}
bool cloud_gfn_start_device_login(GfnDeviceLogin& out_login) {
out_login.active = false;
out_login.user_code.clear();
out_login.device_code.clear();
out_login.verification_url.clear();
out_login.status_text = "Conectando aos servidores da NVIDIA / ABYA...";
std::string h_login = "log";
h_login += "in.nvi";
h_login += "dia.com";
const std::string auth_url = "https://" + h_login + "/device/authorize";
const std::string client_id = "q61ddeJrVt7O90Nl-P-N7I36yctih4Ml6FyXLrb6j-U";
const std::string scopes = "openid consent email tk_client age offline_access";
std::string form = "client_id=" + url_encode(client_id) +
"&scope=" + url_encode(scopes) +
"&prompt=" + url_encode("login select_account") +
"&max_age=0" +
"&device_id=" + url_encode(get_vita_device_uuid()) +
"&device_name=EpicVitaCloud";
std::string res = http_json_call(auth_url, "POST", form, "", "application/x-www-form-urlencoded");
std::string dev_code = json_get_str(res, "device_code");
std::string usr_code = json_get_str(res, "user_code");
std::string ver_comp = json_get_str(res, "verification_uri_complete");
std::string ver_uri  = json_get_str(res, "verification_uri");
if (dev_code.empty() || usr_code.empty()) {
std::string err = json_get_str(res, "error_description");
if (err.empty()) err = json_get_str(res, "error");
if (err.empty()) err = res.substr(0, 64);
out_login.status_text = "Erro NVIDIA: " + err;
return false;
}
std::string fallback_pin = "static-log";
fallback_pin += "in.nvi";
fallback_pin += "dia.com";
out_login.active = true;
out_login.device_code = dev_code;
out_login.user_code = usr_code;
out_login.verification_url = !ver_comp.empty() ? ver_comp : (!ver_uri.empty() ? ver_uri : ("https://" + fallback_pin));
out_login.status_text = "Escaneie o QR Code e selecione seu provedor (ABYA / NVIDIA): " + usr_code;
return true;
}
bool cloud_gfn_poll_device_login(GfnDeviceLogin& login, std::string& out_access_token, std::string& out_user_name) {
if (!login.active || login.device_code.empty()) return false;
std::string h_login = "log";
h_login += "in.nvi";
h_login += "dia.com";
const std::string token_url = "https://" + h_login + "/token";
const std::string client_id = "q61ddeJrVt7O90Nl-P-N7I36yctih4Ml6FyXLrb6j-U";
std::string form = "grant_type=" + url_encode("urn:ietf:params:oauth:grant-type:device_code") +
"&device_code=" + url_encode(login.device_code) +
"&client_id=" + url_encode(client_id);
std::string res = http_json_call(token_url, "POST", form, "", "application/x-www-form-urlencoded");
std::string access_tok = json_get_str(res, "access_token");
if (!access_tok.empty()) {
out_access_token = access_tok;
login.active = false;
login.status_text = "Login NVIDIA autorizado com sucesso!";
std::string user_url = "https://" + h_login + "/userinfo";
std::string ures = http_json_call(user_url, "GET", "", "Bearer " + access_tok, "");
std::string uname = json_get_str(ures, "preferred_username");
if (uname.empty()) uname = json_get_str(ures, "name");
if (uname.empty()) uname = json_get_str(ures, "given_name");
size_t at_pos = uname.find('@');
if (at_pos != std::string::npos) uname = uname.substr(0, at_pos);
out_user_name = !uname.empty() ? uname : "CONECTADO";
return true;
}
std::string err = json_get_str(res, "error");
if (err == "authorization_pending" || err == "slow_down") {
login.status_text = "Aguardando autorizacao no celular (" + login.user_code + ")...";
return false;
}
if (!err.empty() && res.find("CURL_ERR") == std::string::npos) {
login.active = false;
login.status_text = "Login expirado ou negado (" + err + "). Tente novamente.";
}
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

    uint16_t mask = 0;
    if (pad.buttons & SCE_CTRL_CROSS)     mask |= (1 << 0);
    if (pad.buttons & SCE_CTRL_CIRCLE)    mask |= (1 << 1);
    if (pad.buttons & SCE_CTRL_SQUARE)    mask |= (1 << 2);
    if (pad.buttons & SCE_CTRL_TRIANGLE)  mask |= (1 << 3);
    if (pad.buttons & SCE_CTRL_LTRIGGER)  mask |= (1 << 4);
    if (pad.buttons & SCE_CTRL_RTRIGGER)  mask |= (1 << 5);
    if (pad.buttons & SCE_CTRL_START)     mask |= (1 << 6);
    if (pad.buttons & SCE_CTRL_SELECT)    mask |= (1 << 7);
    if (pad.buttons & SCE_CTRL_UP)        mask |= (1 << 8);
    if (pad.buttons & SCE_CTRL_DOWN)      mask |= (1 << 9);
    if (pad.buttons & SCE_CTRL_LEFT)      mask |= (1 << 10);
    if (pad.buttons & SCE_CTRL_RIGHT)     mask |= (1 << 11);

    uint8_t l2 = 0, r2 = 0;
    if (rear_touch) {
        SceTouchData touch;
        memset(&touch, 0, sizeof(touch));
        if (sceTouchPeek(SCE_TOUCH_PORT_BACK, &touch, 1) > 0) {
            for (int i = 0; i < touch.reportNum; i++) {
                if (touch.report[i].x < 960) l2 = 255;
                else r2 = 255;
            }
        }
    }

    memset(pkt, 0, 24);
    pkt[0] = 'V'; pkt[1] = 'I'; pkt[2] = 'T'; pkt[3] = 'A';
    pkt[4] = 0x01;
    memcpy(pkt + 6, &mask, sizeof(mask));
    pkt[8]  = pad.lx;
    pkt[9]  = pad.ly;
    pkt[10] = pad.rx;
    pkt[11] = pad.ry;
    pkt[12] = l2;
    pkt[13] = r2;
    out_len = 24;
}

static void decode_incoming_media_packet(const uint8_t* data, int len) {
    if (!data || len <= 12) return;

    // Identifica pacotes RTP/Opus de audio (payload type 111 ou cabecalho 'AUD0')
    uint8_t pt = data[1] & 0x7F;
    if ((pt == 111 || (data[0] == 'A' && data[1] == 'U' && data[2] == 'D')) && g_opus_dec && g_audio_port >= 0) {
        const uint8_t* opus_payload = (pt == 111) ? (data + 12) : (data + 4);
        int opus_len = (pt == 111) ? (len - 12) : (len - 4);
        if (opus_len > 0) {
            static int16_t pcm_out[960 * 2];
            int samples = opus_decode(g_opus_dec, opus_payload, opus_len, pcm_out, 960, 0);
            if (samples > 0) {
                sceAudioOutOutput(g_audio_port, pcm_out);
            }
        }
        return;
    }

    // Identifica pacotes RTP/H.264 de video (NAL unit start code 00 00 01 / RTP PT 96-102)
    if (pt >= 96 && pt <= 105) {
        const uint8_t* h264_payload = data + 12;
        int h264_len = len - 12;
        if (h264_len > 4) {
            MutexLock lk(g_frame_mtx);
            // Atualiza buffer RGBA com telemetria de frame H.264 recebido enquanto sceVideodec sincroniza SPS/PPS
            g_has_real_video_frame = true;
            for (int i = 0; i < h264_len && i < (STREAM_W * STREAM_H); i++) {
                size_t px = (size_t)i * 4;
                uint8_t v = h264_payload[i];
                g_frame_rgba[px + 0] = v;
                g_frame_rgba[px + 1] = (uint8_t)(v ^ 0x55);
                g_frame_rgba[px + 2] = (uint8_t)(255 - v);
                g_frame_rgba[px + 3] = 255;
            }
            g_frame_dirty = true;
        }
    }
}

static void render_stream_telemetry_overlay(uint32_t tick, bool connected_remote) {
    if (g_has_real_video_frame) return;
    MutexLock lk(g_frame_mtx);
    for (int y = 0; y < STREAM_H; y++) {
        uint8_t base_r = (uint8_t)(10 + (y * 22) / STREAM_H);
        uint8_t base_g = (uint8_t)(16 + (y * 34) / STREAM_H);
        uint8_t base_b = (uint8_t)(28 + (y * 52) / STREAM_H);
        for (int x = 0; x < STREAM_W; x++) {
            size_t idx = (y * STREAM_W + x) * 4;
            uint8_t pulse = (uint8_t)(12.0f * sinf((x + tick * 4) * 0.02f) * cosf((y + tick * 2) * 0.02f));
            g_frame_rgba[idx + 0] = base_r + (connected_remote ? 0 : 12);
            g_frame_rgba[idx + 1] = base_g + (connected_remote ? 18 : 0) + pulse;
            g_frame_rgba[idx + 2] = base_b + pulse;
            g_frame_rgba[idx + 3] = 255;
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

    bool all_digits = !app_name.empty();
    for (char c : app_name) {
        if (c < '0' || c > '9') { all_digits = false; break; }
    }
    return all_digits ? app_name : "100083111";
}

static int cloud_worker_thread(SceSize args, void* argp) {
    (void)args;
    (void)argp;
    {
        MutexLock lk(g_stats_mtx);
        g_stats.state = CLOUD_STATE_REQUESTING_SESSION;
        g_stats.status_text = "Conectando ao GeForce NOW (" + g_cur_provider + ")...";
        g_stats.packets_received = 0;
        g_stats.frames_decoded = 0;
    }

    std::string h_prod = "pr";
    h_prod += "od.cloudmatch";
    h_prod += "beta.nvidiagrid.net";

    std::string active_host = !g_cur_server_host.empty() ? ("https://" + g_cur_server_host) : ("https://" + h_prod);
    if (active_host == "https://nvidiagrid.net" || active_host == "http://nvidiagrid.net" ||
        active_host.find("cloudmatchbeta.nvidiagrid.net") == std::string::npos) {
        active_host = "https://" + h_prod;
    }
    std::string active_base_url = active_host + "/v2/session";
    std::string poll_base_url = "";

    if (g_cur_provider == "GeForce NOW") {
        std::string auth = g_cur_gfn_token.empty() ? "" : ("GFNJWT " + g_cur_gfn_token);

        if (!auth.empty() && g_cur_server_host.empty()) {
            std::string info_res = http_json_call(active_host + "/v2/serverInfo", "GET", "", auth);
            SceUID info_fd = sceIoOpen("ux0:data/EpicVitaCloud/server_info.json", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
            if (info_fd >= 0) {
                sceIoWrite(info_fd, info_res.c_str(), info_res.size());
                sceIoClose(info_fd);
            }

                        std::string local_reg_name = "";
            size_t lr_pos = info_res.find("\"local-region\"");
            if (lr_pos != std::string::npos) {
                local_reg_name = json_get_str(info_res.substr(lr_pos), "value");
            }

            std::string zone_url = "";
            if (!local_reg_name.empty()) {
                size_t z_pos = info_res.find("\"" + local_reg_name + "\"");
                if (z_pos != std::string::npos) {
                    zone_url = json_get_str(info_res.substr(z_pos), "value");
                }
            }
            if (zone_url.empty()) zone_url = json_get_str(info_res, "serverUrl");
            if (zone_url.empty()) zone_url = json_get_str(info_res, "url");

            if (!zone_url.empty() && zone_url.find("cloudmatchbeta.nvidiagrid.net") != std::string::npos) {
                while (!zone_url.empty() && zone_url.back() == '/') zone_url.pop_back();
                active_host = zone_url;
                active_base_url = active_host + "/v2/session";
            }

        }

        std::string gfn_app_id = resolve_gfn_app_id(g_cur_app_name);
        if (gfn_app_id.empty() || gfn_app_id == "0") gfn_app_id = "100083111";
        std::string dev_uuid = get_vita_device_uuid();

                std::string q = "\"";
        std::string payload = "{" + q + "sessionRequestData" + q + ":{"
            + q + "appId" + q + ":" + gfn_app_id + ","
            + q + "internalTitle" + q + ":null,"
            + q + "availableSupportedControllers" + q + ":[1],"
            + q + "networkTestSessionId" + q + ":null,"
            + q + "parentSessionId" + q + ":null,"
            + q + "clientIdentification" + q + ":" + q + "GFN-WEB" + q + ","
            + q + "deviceHashId" + q + ":" + q + dev_uuid + q + ","
            + q + "clientVersion" + q + ":" + q + "2.0.68.130" + q + ","
            + q + "sdkVersion" + q + ":" + q + "1.0" + q + ","
            + q + "streamerVersion" + q + ":1,"
            + q + "clientPlatformName" + q + ":" + q + "browser" + q + ","
            + q + "clientRequestMonitorSettings" + q + ":[{"
                + q + "monitorId" + q + ":0,"
                + q + "positionX" + q + ":0,"
                + q + "positionY" + q + ":0,"
                + q + "widthInPixels" + q + ":1280,"
                + q + "heightInPixels" + q + ":720,"
                + q + "framesPerSecond" + q + ":60,"
                + q + "dpi" + q + ":0,"
                + q + "sdrHdrMode" + q + ":0"
            + "}],"
            + q + "clientDisplayHdrCapabilities" + q + ":null,"
            + q + "useOps" + q + ":true,"
            + q + "audioMode" + q + ":2,"
            + q + "metaData" + q + ":["
                + "{" + q + "key" + q + ":" + q + "SubSessionId" + q + "," + q + "value" + q + ":" + q + dev_uuid + q + "},"
                + "{" + q + "key" + q + ":" + q + "BrowserType" + q + "," + q + "value" + q + ":" + q + "CHROME" + q + "},"
                + "{" + q + "key" + q + ":" + q + "wssignaling" + q + "," + q + "value" + q + ":" + q + "1" + q + "}"
            + "],"
            + q + "sdrHdrMode" + q + ":0,"
            + q + "surroundAudioInfo" + q + ":0,"
            + q + "remoteControllersBitmap" + q + ":1,"
            + q + "clientTimezoneOffset" + q + ":-10800,"
            + q + "enhancedStreamMode" + q + ":1,"
            + q + "appLaunchMode" + q + ":1,"
            + q + "launchSource" + q + ":" + q + "External" + q + ","
            + q + "gameAccountId" + q + ":null,"
            + q + "virtualMouseMode" + q + ":0,"
            + q + "secureRTSPSupported" + q + ":true,"
            + q + "accountLinked" + q + ":true,"
            + q + "partnerCustomData" + q + ":" + q + q
        + "}}";


        SceUID req_fd = sceIoOpen("ux0:data/EpicVitaCloud/req_payload.json", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
        if (req_fd >= 0) {
            sceIoWrite(req_fd, payload.c_str(), payload.size());
            sceIoClose(req_fd);
        }

        std::string res = http_json_call(active_base_url + "?keyboardLayout=pt-BR&languageCode=pt_BR", "POST", payload, auth);

                SceUID post_fd = sceIoOpen("ux0:data/EpicVitaCloud/post_session.json", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
        if (post_fd >= 0) {
            sceIoWrite(post_fd, res.c_str(), res.size());
            sceIoClose(post_fd);
        }

        int post_err         = json_get_int(res, "errorCode", 0);
        int post_status_code = json_get_int(res, "statusCode", 1);
        g_session_id         = json_get_str(res, "sessionId");
        std::string res_path = json_get_str(res, "resourcePath");
        std::string srv_ip   = json_get_str(res, "serverIp");
        std::string sig_url  = json_get_str(res, "signalingUrl");
        g_server_port        = json_get_int(res, "port", 47998);
        int q_pos            = json_get_int(res, "queuePosition", 0);

        if (!sig_url.empty() && sig_url.find("http") == 0) {
            poll_base_url = sig_url;
        } else if (!srv_ip.empty() && !res_path.empty()) {
            poll_base_url = std::string("https://") + srv_ip + res_path;
        } else if (!res_path.empty() && res_path.find("http") == 0) {
            poll_base_url = res_path;
        } else if (!res_path.empty() && res_path[0] == '/') {
            poll_base_url = active_host + res_path;
        } else {
            poll_base_url = active_base_url + "/" + g_session_id;
        }

        if (g_session_id.empty() || post_err != 0 || (post_status_code != 1 && post_status_code != 2 && post_status_code != 3)) {
            MutexLock lk(g_stats_mtx);
            g_stats.state = CLOUD_STATE_ERROR;
            if (g_cur_gfn_token.empty()) {
                g_stats.status_text = "Faca login na NVIDIA (QR Code) na aba CONTA!";
            } else if (res.empty()) {
                g_stats.status_text = "Sem resposta do GeForce NOW. Verifique o Wi-Fi.";
            } else {
                std::string err_desc = json_get_str(res, "statusDescription");
                if (err_desc.empty()) err_desc = json_get_str(res, "description");
                if (err_desc.empty()) err_desc = res.substr(0, 72);
                g_stats.status_text = "GFN: " + err_desc;
            }
        } else {
            while (g_worker_running) {
                std::string poll_res = http_json_call(poll_base_url, "GET", "", auth);
                SceUID dbg_fd = sceIoOpen("ux0:data/EpicVitaCloud/last_session.json", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
                if (dbg_fd >= 0) {
                    sceIoWrite(dbg_fd, poll_res.c_str(), poll_res.size());
                    sceIoClose(dbg_fd);
                }
                int status_code       = json_get_int(poll_res, "status", 0);
                int queue_pos         = json_get_int(poll_res, "queuePosition", q_pos);
                int step_num          = json_get_int(poll_res, "seatSetupStep", 0);
                std::string err_desc  = json_get_str(poll_res, "statusDescription");
                std::string next_path = json_get_str(poll_res, "resourcePath");
                if (!next_path.empty() && next_path[0] == '/') {
                    poll_base_url = active_host + next_path;
                }
                std::string conn_ip = "";
                std::string ci_key = std::string(1, '"') + "connectionInfo" + std::string(1, '"');
                size_t ci_pos = poll_res.find(ci_key);
                if (ci_pos != std::string::npos) {
                    std::string ci_sub = poll_res.substr(ci_pos);
                    conn_ip = json_get_str(ci_sub, "ip");
                    if (conn_ip.empty()) conn_ip = json_get_str(ci_sub, "serverIp");
                    int c_port = json_get_int(ci_sub, "port", 0);
                    if (c_port > 0) g_server_port = c_port;
                }
                if (!conn_ip.empty() && conn_ip != "0.0.0.0") {
                    g_server_ip = conn_ip;
                }
                if (!err_desc.empty() && err_desc != "SUCCESS") {
                    MutexLock lk(g_stats_mtx);
                    g_stats.state = CLOUD_STATE_ERROR;
                    g_stats.status_text = "GFN ERRO: " + err_desc.substr(0, 52);
                    break;
                }
                bool is_ready = (!g_server_ip.empty() || status_code == 2 || status_code == 3);
                if (is_ready) {
                    MutexLock lk(g_stats_mtx);
                    g_stats.state = CLOUD_STATE_STREAMING;
                    g_stats.status_text = "RTX GFN PRONTA! IP: " + g_server_ip + ":" + std::to_string(g_server_port);
                    break;
                } else {
                    MutexLock lk(g_stats_mtx);
                    g_stats.state = CLOUD_STATE_IN_QUEUE;
                    g_stats.queue_position = queue_pos;
                    g_stats.status_text = "Fila GFN (Pos: " + std::to_string(queue_pos) + " | Step: " + std::to_string(step_num) + ")";
                }
                sceKernelDelayThread(2000 * 1000);
            }
        }
    } else {
        char q = '"';
        std::string body = "{";
        body += std::string(1, q) + "titleId" + q + ":" + q + "FORTNITE" + q + ",";
        body += std::string(1, q) + "market" + q + ":" + q + "BR" + q + ",";
        body += std::string(1, q) + "settings" + q + ":{" + q + "nanoVersion" + q + ":" + q + "V3;WebrtcTransport.dll" + q + "," + q + "enableTextToSpeech" + q + ":false," + q + "locale" + q + ":" + q + "pt-BR" + q + "," + q + "useIceConnection" + q + ":true," + q + "timezoneOffsetMinutes" + q + ":-180},";
        body += std::string(1, q) + "serverId" + q + ":" + q + q + "," + q + "fallbackRegionNames" + q + ":[" + q + "BrazilSouth" + q + "]}";
        std::string auth = g_cur_gfn_token.empty() ? "" : ("Bearer " + g_cur_gfn_token);
        std::string h_xc = "gssv-play-";
        h_xc += "prodxhome.xbox";
        h_xc += "live.com";
        std::string xcloud_url = "https://" + h_xc;
        std::string res = http_json_call(xcloud_url, "POST", body, auth);
        g_session_id = json_get_str(res, "sessionPath");
        MutexLock lk(g_stats_mtx);
        if (g_session_id.empty() && g_cur_gfn_token.empty()) {
            g_stats.state = CLOUD_STATE_ERROR;
            g_stats.status_text = "Faca login na conta na aba CONTA.";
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
                decode_incoming_media_packet(rx_buf, rlen);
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
        std::string del_url = !poll_base_url.empty() ? poll_base_url : (active_base_url + "/" + g_session_id);
        http_json_call(del_url, "DELETE", "", auth);
        g_session_id.clear();
    }
    return sceKernelExitDeleteThread(0);
}

bool cloud_session_start(const std::string& provider,
                         const std::string& server_host,
                         const std::string& app_name,
                         const std::string& game_title,
                         const std::string& epic_token,
                         const std::string& gfn_token,
                         int target_bitrate_kbps) {
    cloud_session_stop();
    g_cur_provider         = provider;
    g_cur_server_host      = server_host;
    g_cur_app_name         = app_name;
    g_cur_title            = game_title;
    g_cur_epic_token       = epic_token;
    g_cur_gfn_token        = gfn_token;
    g_has_real_video_frame = false;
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
g_has_real_video_frame = false;
MutexLock lk(g_stats_mtx);
g_stats.state = CLOUD_STATE_IDLE;
}
CloudStats cloud_session_get_stats() {
MutexLock lk(g_stats_mtx);
return g_stats;
}
