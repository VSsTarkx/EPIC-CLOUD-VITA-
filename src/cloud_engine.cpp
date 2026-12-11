#include "cloud_engine.hpp"
#include "media_decoder.hpp"
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/ctrl.h>
#include <psp2/net/net.h>
#include <psp2/net/netctl.h>
#include <psp2/net/http.h>
#include <psp2/sysmodule.h>
#include <psp2/audioout.h>
#include <psp2/rtc.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <curl/curl.h>
#include <opus/opus.h>
#include <vitaGL.h>
#include <string>
#include <vector>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <cmath>
#include <algorithm>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <unistd.h>
#include <fcntl.h>

static constexpr int STREAM_W = 1280;
static constexpr int STREAM_H = 720;

static SceUID g_stats_mtx = -1;
static SceUID g_frame_mtx = -1;
static SceUID g_worker_thid = -1;
static volatile bool g_running = false;
static volatile bool g_session_active = false;
static volatile bool g_stop_session_req = false;

static CloudStats g_stats;
static std::string g_cur_app_name = "Fortnite";
static std::string g_cur_app_id = "100083111";

static std::vector<uint32_t> g_frame_rgba(STREAM_W * STREAM_H, 0xFF0A1410);
static GLuint g_video_tex = 0;
static bool g_tex_created = false;
static volatile bool g_frame_dirty = true;
static volatile bool g_has_real_video_frame = false;

static int g_audio_port = -1;
static OpusDecoder* g_opus_dec = nullptr;
static MediaDecoder g_media_decoder;

static int g_udp_sock = -1;
static struct sockaddr_in g_media_peer = {};
static bool g_has_media_peer = false;

static std::string g_login_code = "";
static std::string g_login_url = "https://nvidia.com";
static std::string g_access_token = "";
static std::string g_refresh_token = "";
static std::string g_id_token = "";
static std::string g_device_code = "";
static int g_poll_interval = 5;
static uint64_t g_last_poll_tick = 0;

struct MutexLock {
    SceUID m;
    MutexLock(SceUID id) : m(id) { if (m >= 0) sceKernelLockMutex(m, 1, nullptr); }
    ~MutexLock() { if (m >= 0) sceKernelUnlockMutex(m, 1); }
};

static std::string json_get_string(const std::string& json, const std::string& key) {
    std::string pattern = "\"" + key + "\"";
    size_t pos = json.find(pattern);
    if (pos == std::string::npos) return "";
    pos = json.find(':', pos + pattern.size());
    if (pos == std::string::npos) return "";
    pos++;
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t' || json[pos] == '\r' || json[pos] == '\n')) pos++;
    if (pos >= json.size() || json[pos] != '"') return "";
    pos++;
    std::string out;
    while (pos < json.size()) {
        if (json[pos] == '\\' && pos + 1 < json.size()) {
            char next = json[pos + 1];
            if (next == '"') out.push_back('"');
            else if (next == '\\') out.push_back('\\');
            else if (next == '/') out.push_back('/');
            else out.push_back(next);
            pos += 2;
        } else if (json[pos] == '"') {
            break;
        } else {
            out.push_back(json[pos]);
            pos++;
        }
    }
    return out;
}

static int json_get_int(const std::string& json, const std::string& key, int fallback = 0) {
    std::string pattern = "\"" + key + "\"";
    size_t pos = json.find(pattern);
    if (pos == std::string::npos) return fallback;
    pos = json.find(':', pos + pattern.size());
    if (pos == std::string::npos) return fallback;
    pos++;
    while (pos < json.size() && (json[pos] == ' ' || json[pos] == '\t' || json[pos] == '\r' || json[pos] == '\n')) pos++;
    if (pos >= json.size()) return fallback;
    return atoi(json.c_str() + pos);
}

static std::string get_vita_device_uuid() {
    static std::string cached_uuid;
    if (!cached_uuid.empty()) return cached_uuid;
    sceIoMkdir("ux0:data/EpicVitaCloud", 0777);
    SceUID fd = sceIoOpen("ux0:data/EpicVitaCloud/device_uuid.txt", SCE_O_RDONLY, 0777);
    if (fd >= 0) {
        char buf[64] = {};
        int r = sceIoRead(fd, buf, 36);
        sceIoClose(fd);
        if (r == 36) {
            cached_uuid = std::string(buf, 36);
            return cached_uuid;
        }
    }
    SceRtcTick tick;
    sceRtcGetCurrentTick(&tick);
    uint32_t s1 = (uint32_t)(tick.tick ^ 0xA511E9B3ULL);
    uint32_t s2 = (uint32_t)((tick.tick >> 16) ^ 0x63D83595ULL);
    uint32_t s3 = (uint32_t)((tick.tick >> 32) ^ 0x9E3779B9ULL);
    char uuid[64];
    snprintf(uuid, sizeof(uuid), "%08x-%04x-4%03x-a%03x-%08x%04x",
             s1, (s2 >> 16) & 0xFFFF, s2 & 0x0FFF, (s3 >> 16) & 0x0FFF, s3 ^ 0x13579BDF, s1 & 0xFFFF);
    cached_uuid = uuid;
    fd = sceIoOpen("ux0:data/EpicVitaCloud/device_uuid.txt", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
    if (fd >= 0) {
        sceIoWrite(fd, cached_uuid.c_str(), cached_uuid.size());
        sceIoClose(fd);
    }
    return cached_uuid;
}

static void save_tokens_to_disk() {
    sceIoMkdir("ux0:data/EpicVitaCloud", 0777);
    std::string q = "\"";
    std::string data = "{"
        + q + "access_token" + q + ":" + q + g_access_token + q + ","
        + q + "refresh_token" + q + ":" + q + g_refresh_token + q + ","
        + q + "id_token" + q + ":" + q + g_id_token + q
        + "}";
    SceUID fd = sceIoOpen("ux0:data/EpicVitaCloud/gfn_tokens.json", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
    if (fd >= 0) {
        sceIoWrite(fd, data.c_str(), data.size());
        sceIoClose(fd);
    }
}

static void load_tokens_from_disk() {
    SceUID fd = sceIoOpen("ux0:data/EpicVitaCloud/gfn_tokens.json", SCE_O_RDONLY, 0777);
    if (fd >= 0) {
        char buf[8192] = {};
        int r = sceIoRead(fd, buf, sizeof(buf) - 1);
        sceIoClose(fd);
        if (r > 0) {
            std::string s(buf, r);
            std::string at = json_get_string(s, "access_token");
            std::string rt = json_get_string(s, "refresh_token");
            std::string it = json_get_string(s, "id_token");
            if (!at.empty()) g_access_token = at;
            if (!rt.empty()) g_refresh_token = rt;
            if (!it.empty()) g_id_token = it;
        }
    }
}

static size_t curl_write_cb(void* contents, size_t size, size_t nmemb, void* userp) {
    size_t total = size * nmemb;
    static_cast<std::string*>(userp)->append(static_cast<char*>(contents), total);
    return total;
}

static std::string extract_host_from_url(const std::string& url) {
    size_t p = url.find("://");
    if (p == std::string::npos) return "";
    p += 3;
    size_t end = url.find('/', p);
    std::string host = (end == std::string::npos) ? url.substr(p) : url.substr(p, end - p);
    size_t colon = host.find(':');
    if (colon != std::string::npos) host = host.substr(0, colon);
    return host;
}

static std::string vita_resolve_host_ip(const std::string& host) {
    if (host.empty()) return "";
    int rid = sceNetResolverCreate("gfn_dns", nullptr, 0);
    if (rid < 0) return "";
    SceNetInAddr addr = {};
    int res = sceNetResolverStartNtoa(rid, host.c_str(), &addr, 5000000, 2, 0);
    sceNetResolverDestroy(rid);
    if (res < 0) return "";
    char ip_str[64] = {};
    sceNetInetNtop(SCE_NET_AF_INET, &addr, ip_str, sizeof(ip_str));
    return std::string(ip_str);
}

static std::string http_json_call(const std::string& url, const std::string& method, const std::string& body,
                                  const std::string& auth_header, const std::string& content_type = "application/json") {
    CURL* curl = curl_easy_init();
    if (!curl) return "";
    std::string response;
    struct curl_slist* headers = nullptr;
    headers = curl_slist_append(headers, "Accept: application/json, text/plain, */*");
    if (!content_type.empty()) {
        std::string ct = (content_type == "application/json")
            ? "Content-Type: application/json; charset=UTF-8"
            : ("Content-Type: " + content_type);
        headers = curl_slist_append(headers, ct.c_str());
    }

    std::string login_domain = "login.";
    login_domain += "nvidia.com";
    bool is_login = (url.find(login_domain) != std::string::npos);

    headers = curl_slist_append(headers, "Origin: https://geforcenow.com");
    headers = curl_slist_append(headers, "Referer: https://geforcenow.com");
    std::string h_did = "x-device-id: " + get_vita_device_uuid();
    headers = curl_slist_append(headers, h_did.c_str());

    if (is_login) {
        // Cabeçalhos exatos do Steam Deck (auth.rs) que geram o QR Code
        headers = curl_slist_append(headers, "nv-client-id: q61ddeJrVt7O90Nl-P-N7I36yctih4Ml6FyXLrb6j-U");
        headers = curl_slist_append(headers, "nv-client-streamer: WEBRTC");
        headers = curl_slist_append(headers, "nv-client-type: BROWSER");
        headers = curl_slist_append(headers, "nv-client-platform-name: browser");
        headers = curl_slist_append(headers, "nv-browser-type: CHROME");
        headers = curl_slist_append(headers, "nv-device-os: STEAMOS");
        headers = curl_slist_append(headers, "nv-device-type: CONSOLE");
        headers = curl_slist_append(headers, "nv-device-model: STEAMDECK");
        headers = curl_slist_append(headers, "nv-device-make: VALVE");
        curl_easy_setopt(curl, CURLOPT_USERAGENT, "Mozilla/5.0 (X11; Linux x86_64; Steam Deck) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/128.0.0.0 Safari/537.36");
    } else {
        // Cabeçalhos exatos de sessão CloudMatch (headers.rs)
        headers = curl_slist_append(headers, "nv-browser-type: CHROME");
        headers = curl_slist_append(headers, "nv-client-streamer: WEBRTC");
        headers = curl_slist_append(headers, "nv-client-type: BROWSER");
        headers = curl_slist_append(headers, "nv-client-version: 2.0.89.154");
        headers = curl_slist_append(headers, "nv-device-make: UNKNOWN");
        headers = curl_slist_append(headers, "nv-device-model: UNKNOWN");
headers = curl_slist_append(headers, "nv-device-os: WINDOWS");
headers = curl_slist_append(headers, "nv-device-type: DESKTOP");
std::string h_cid = "nv-client-id: " + get_vita_device_uuid();
headers = curl_slist_append(headers, h_cid.c_str());
curl_easy_setopt(curl, CURLOPT_USERAGENT, "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36 (KHTML, like Gecko) Chrome/152.0.0.0 Safari/537.36");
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
curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
curl_easy_setopt(curl, CURLOPT_TIMEOUT, 15L);
curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_cb);
curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
if (method == "POST") {
curl_easy_setopt(curl, CURLOPT_POST, 1L);
curl_easy_setopt(curl, CURLOPT_POSTREDIR, CURL_REDIR_POST_ALL);
curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, (long)body.size());
curl_easy_setopt(curl, CURLOPT_COPYPOSTFIELDS, body.c_str());
} else if (method == "DELETE") {
curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, "DELETE");
}
curl_easy_perform(curl);
curl_slist_free_all(headers);
if (dns_list) curl_slist_free_all(dns_list);
curl_easy_cleanup(curl);
return response;
}
static std::string resolve_gfn_app_id(const std::string& title) {
if (title.find("Fortnite") != std::string::npos) return "100083111";
if (title.find("Rocket League") != std::string::npos) return "100081611";
if (title.find("Genshin") != std::string::npos) return "100668411";
if (title.find("Apex") != std::string::npos) return "100450111";
if (title.find("Counter-Strike") != std::string::npos || title.find("CS2") != std::string::npos) return "100001111";
if (title.find("Cyberpunk") != std::string::npos) return "100602411";
if (title.find("Witcher") != std::string::npos) return "100028111";
if (title.find("Fall Guys") != std::string::npos) return "100689611";
if (title.find("Alan Wake") != std::string::npos) return "102348211";
if (title.find("Control") != std::string::npos) return "100353411";
return "100083111";
}
static void init_audio_pipeline() {
int err = 0;
g_opus_dec = opus_decoder_create(48000, 2, &err);
g_audio_port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_MAIN, 960, 48000, SCE_AUDIO_OUT_MODE_STEREO);
}
static void shutdown_audio_pipeline() {
if (g_audio_port >= 0) {
sceAudioOutReleasePort(g_audio_port);
g_audio_port = -1;
}
if (g_opus_dec) {
opus_decoder_destroy(g_opus_dec);
g_opus_dec = nullptr;
}
}
static void init_udp_socket() {
g_udp_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
if (g_udp_sock >= 0) {
int flags = fcntl(g_udp_sock, F_GETFL, 0);
fcntl(g_udp_sock, F_SETFL, flags | O_NONBLOCK);
}
}
static void close_udp_socket() {
if (g_udp_sock >= 0) {
close(g_udp_sock);
g_udp_sock = -1;
}
g_has_media_peer = false;
}
static void decode_incoming_media_packet(const uint8_t* data, int len) {
    if (len <= 4) return;
    if (data[0] == 'V' && data[1] == 'I' && data[2] == 'D') {
        MutexLock lk(g_frame_mtx);
        if (g_media_decoder.decodeVideoPacket(data + 4, (size_t)(len - 4), g_frame_rgba.data())) {
            g_frame_dirty = true;
            g_has_real_video_frame = true;
            MutexLock slk(g_stats_mtx);
            g_stats.frames_decoded++;
        }
    } else if (data[0] == 'A' && data[1] == 'U' && data[2] == 'D') {
        g_media_decoder.decodeAndPlayAudio(data + 4, (size_t)(len - 4));
    }

}
static std::string g_selected_server = "";
static std::string g_selected_provider = "GFN";
static std::string g_game_title = "Fortnite";
static void log_webrtc_debug(const std::string& msg) {
    sceIoMkdir("ux0:data/EpicVitaCloud", 0777);
    SceUID fd = sceIoOpen("ux0:data/EpicVitaCloud/webrtc_debug.log",
                          SCE_O_WRONLY | SCE_O_CREAT | SCE_O_APPEND, 0777);
    if (fd >= 0) {
        std::string line = msg + "\n";
        sceIoWrite(fd, line.c_str(), line.size());
        sceIoClose(fd);
    }
}

static std::string build_vita_sdp_answer(const std::string& offer_sdp) {
    // Extrai o ice-ufrag e ice-pwd básicos ou monta resposta compatível com H264 + Opus
    std::string ufrag = "vita" + get_vita_device_uuid().substr(0, 8);
    std::string pwd   = get_vita_device_uuid().substr(0, 24);
    (void)offer_sdp;

    std::string sdp =
        "v=0\r\n"
        "o=- 4611731400430051336 2 IN IP4 127.0.0.1\r\n"
        "s=-\r\n"
        "t=0 0\r\n"
        "a=group:BUNDLE 0 1 2\r\n"
        "a=msid-semantic: WMS\r\n"
        "m=video 9 UDP/TLS/RTP/SAVPF 96\r\n"
        "c=IN IP4 0.0.0.0\r\n"
        "a=rtcp:9 IN IP4 0.0.0.0\r\n"
        "a=ice-ufrag:" + ufrag + "\r\n"
        "a=ice-pwd:" + pwd + "\r\n"
        "a=setup:active\r\n"
        "a=mid:0\r\n"
        "a=recvonly\r\n"
        "a=rtcp-mux\r\n"
        "a=rtpmap:96 H264/90000\r\n"
        "a=fmtp:96 level-asymmetry-allowed=1;packetization-mode=1;profile-level-id=42e01f\r\n"
        "m=audio 9 UDP/TLS/RTP/SAVPF 111\r\n"
        "c=IN IP4 0.0.0.0\r\n"
        "a=rtcp:9 IN IP4 0.0.0.0\r\n"
        "a=ice-ufrag:" + ufrag + "\r\n"
        "a=ice-pwd:" + pwd + "\r\n"
        "a=setup:active\r\n"
        "a=mid:1\r\n"
        "a=recvonly\r\n"
        "a=rtcp-mux\r\n"
        "a=rtpmap:111 opus/48000/2\r\n"
        "m=application 9 UDP/DTLS/SCTP webrtc-datachannel\r\n"
        "c=IN IP4 0.0.0.0\r\n"
        "a=ice-ufrag:" + ufrag + "\r\n"
        "a=ice-pwd:" + pwd + "\r\n"
        "a=setup:active\r\n"
        "a=mid:2\r\n"
        "a=sctp-port:5000\r\n";
    return sdp;
}

static void run_webrtc_signaling_loop(const std::string& ws_url,
                                      const std::string& session_id,
                                      const std::string& auth_header) {
    CURL* curl = curl_easy_init();
    if (!curl) return;

    struct curl_slist* headers = nullptr;
    headers = curl_slist_append(headers, "Origin: https://geforcenow.com");
    std::string h_did = "x-device-id: " + get_vita_device_uuid();
    headers = curl_slist_append(headers, h_did.c_str());
    if (!auth_header.empty()) {
        std::string au = "Authorization: " + auth_header;
        headers = curl_slist_append(headers, au.c_str());
    }

    curl_easy_setopt(curl, CURLOPT_URL, ws_url.c_str());
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
    curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
    curl_easy_setopt(curl, CURLOPT_CONNECT_ONLY, 2L); // Modo WebSocket libcurl

    CURLcode res = curl_easy_perform(curl);
    log_webrtc_debug("WS Connect (" + ws_url + ") code=" + std::to_string((int)res));

    if (res == CURLE_OK) {
        {
            MutexLock lk(g_stats_mtx);
            g_stats.status_text = "Signaling conectado! Negociando SDP...";
        }

        // Envia mensagem inicial de registro de sessão NVST
        std::string q = "\"";
        std::string hello = "{" + q + "type" + q + ":" + q + "peer_info" + q + ","
                          + q + "sessionId" + q + ":" + q + session_id + q + "}";
        size_t sent = 0;
        curl_ws_send(curl, hello.c_str(), hello.size(), &sent, 0, CURLWS_TEXT);

        char ws_buf[16384];
        while (g_running && g_session_active && !g_stop_session_req) {
            size_t rlen = 0;
            const struct curl_ws_frame* meta = nullptr;
            CURLcode rcode = curl_ws_recv(curl, ws_buf, sizeof(ws_buf) - 1, &rlen, &meta);
            if (rcode == CURLE_OK && rlen > 0) {
                ws_buf[rlen] = '\0';
                std::string msg(ws_buf, rlen);
                log_webrtc_debug("RECV: " + msg);

                if (msg.find("\"offer\"") != std::string::npos || msg.find("v=0") != std::string::npos) {
                    std::string answer_sdp = build_vita_sdp_answer(msg);
                    // Escapa quebras de linha para JSON
                    std::string escaped_sdp;
                    for (char c : answer_sdp) {
                        if (c == '\r') escaped_sdp += "\\r";
                        else if (c == '\n') escaped_sdp += "\\n";
                        else if (c == '"') escaped_sdp += "\\\"";
                        else escaped_sdp.push_back(c);
                    }
                    std::string ans_json = "{" + q + "type" + q + ":" + q + "answer" + q + ","
                                         + q + "sdp" + q + ":" + q + escaped_sdp + q + "}";
                    curl_ws_send(curl, ans_json.c_str(), ans_json.size(), &sent, 0, CURLWS_TEXT);
                    log_webrtc_debug("SENT ANSWER");

                    MutexLock lk(g_stats_mtx);
                    g_stats.state = CLOUD_STATE_STREAMING;
                    g_stats.status_text = "SDP enviado! Aguardando midia...";
                }
            }
            sceKernelDelayThread(10 * 1000);
        }
    }

    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
}

static int cloud_worker_thread(SceSize args, void* argp) {
    (void)args;
    (void)argp;

    {
        MutexLock lk(g_stats_mtx);
        g_stats.state = CLOUD_STATE_REQUESTING_SESSION;
        g_stats.status_text = "Conectando ao GeForce NOW / ABYA...";
        g_stats.packets_received = 0;
        g_stats.frames_decoded = 0;
    }

    std::string host_prod = std::string("https://") + "prod.cloudmatchbeta.nvidiagrid.net";
    std::string host_abya = std::string("https://") + "sa-south-1.cloudmatchbeta.nvidiagrid.net";
    std::string host_mia  = std::string("https://") + "np-mia-04.cloudmatchbeta.nvidiagrid.net";

    std::string active_host = host_prod;
    if (g_selected_server == "ABYA (South America)" || g_stats.server_region == "ABYA (South America)") {
        active_host = host_abya;
    } else if (g_selected_server == "US Florida (Miami)" || g_stats.server_region == "US Florida (Miami)") {
        active_host = host_mia;
    } else if (g_selected_server.find("http") == 0) {
        active_host = g_selected_server;
    }

    // Usa id_token prioritariamente para o GFNJWT
    std::string active_tok = g_id_token.empty() ? g_access_token : g_id_token;
    std::string auth = active_tok.empty() ? "" : ("GFNJWT " + active_tok);

    std::string server_info = http_json_call(active_host + "/v2/serverInfo", "GET", "", auth);
    if (server_info.empty() && active_host != host_prod) {
        active_host = host_prod;
        server_info = http_json_call(active_host + "/v2/serverInfo", "GET", "", auth);
    }

    std::string discovered_url = json_get_string(server_info, "url");
    if (!discovered_url.empty() && discovered_url.find("http") == 0) {
        active_host = discovered_url;
        while (!active_host.empty() && active_host.back() == '/') active_host.pop_back();
    }

    std::string gfn_app_id = resolve_gfn_app_id(g_cur_app_name);
    if (gfn_app_id.empty() || gfn_app_id == "0") gfn_app_id = "100083111";
    std::string dev_uuid = get_vita_device_uuid();

    // Payload exato compatível com OpenNOW Vita (nv-client-version: 2.0.89.154)
         std::string q = "\"";
    std::string payload = "{" + q + "sessionRequestData" + q + ":{"
        + q + "appId" + q + ":" + gfn_app_id + ","
        + q + "externalAppId" + q + ":null,"
        + q + "internalTitle" + q + ":null,"
        + q + "availableSupportedControllers" + q + ":[],"
        + q + "networkTestSessionId" + q + ":null,"
        + q + "parentSessionId" + q + ":null,"
        + q + "clientIdentification" + q + ":" + q + "GFN-WEB" + q + ","
        + q + "deviceHashId" + q + ":" + q + dev_uuid + q + ","
        + q + "clientVersion" + q + ":" + q + "2.0.89.154" + q + ","
        + q + "sdkVersion" + q + ":" + q + "1.0" + q + ","
        + q + "streamerVersion" + q + ":" + q + "1" + q + ","
        + q + "clientPlatformName" + q + ":" + q + "browser" + q + ","
        + q + "preferredController" + q + ":0,"
        + q + "requestedAudioFormat" + q + ":0,"
        + q + "enablePersistingInGameSettings" + q + ":false,"
        + q + "userAge" + q + ":0,"
        + q + "transport" + q + ":null,"
        + q + "rigId" + q + ":null,"
        + q + "networkSlicing" + q + ":null,"
        + q + "useOps" + q + ":true,"
        + q + "audioMode" + q + ":2,"
        + q + "sdrHdrMode" + q + ":0,"
        + q + "clientDisplayHdrCapabilities" + q + ":null,"
        + q + "clientRequestMonitorSettings" + q + ":[{"
            + q + "monitorId" + q + ":0,"
            + q + "positionX" + q + ":0,"
            + q + "positionY" + q + ":0,"
            + q + "widthInPixels" + q + ":1280,"
            + q + "heightInPixels" + q + ":720,"
            + q + "framesPerSecond" + q + ":60,"
            + q + "dpi" + q + ":0,"
            + q + "sdrHdrMode" + q + ":0,"
            + q + "clientDisplayHdrCapabilities" + q + ":null,"
            + q + "useOps" + q + ":true,"
            + q + "audioMode" + q + ":2"
        + "}],"
        + q + "metaData" + q + ":[{" + q + "key" + q + ":" + q + "SubSessionId" + q + "," + q + "value" + q + ":" + q + dev_uuid + q + "},{" + q + "key" + q + ":" + q + "BrowserType" + q + "," + q + "value" + q + ":" + q + "CHROME" + q + "},{" + q + "key" + q + ":" + q + "wssignaling" + q + "," + q + "value" + q + ":" + q + "1" + q + "}],"
        + q + "surroundAudioInfo" + q + ":0,"
        + q + "remoteControllersBitmap" + q + ":1,"
        + q + "clientTimezoneOffset" + q + ":-10800,"
        + q + "enhancedStreamMode" + q + ":1,"
        + q + "appLaunchMode" + q + ":1,"
        + q + "launchSource" + q + ":" + q + "External" + q + ","
        + q + "gameAccountId" + q + ":null,"
        + q + "requestedStreamingFeatures" + q + ":{"
            + q + "reflex" + q + ":false,"
            + q + "bitDepth" + q + ":0,"
            + q + "cloudGsync" + q + ":false,"
            + q + "enabledL4S" + q + ":false,"
            + q + "mouseMovementFlags" + q + ":0,"
            + q + "trueHdr" + q + ":false,"
            + q + "supportedHidDevices" + q + ":0,"
            + q + "profile" + q + ":0,"
            + q + "fallbackToSDR" + q + ":false,"
            + q + "hudStreamingMode" + q + ":0"
        + "},"
        + q + "virtualMouseMode" + q + ":0,"
        + q + "secureRTSPSupported" + q + ":false,"
        + q + "accountLinked" + q + ":true,"
        + q + "partnerCustomData" + q + ":" + q + q
    + "}}";

    sceIoMkdir("ux0:data/EpicVitaCloud", 0777);
    SceUID req_fd = sceIoOpen("ux0:data/EpicVitaCloud/req_payload.json", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
    if (req_fd >= 0) {
        sceIoWrite(req_fd, payload.c_str(), payload.size());
        sceIoClose(req_fd);
    }

    std::string post_url = active_host + "/v2/session?keyboardLayout=us&languageCode=pt_BR";
    std::string res = http_json_call(post_url, "POST", payload, auth);

    SceUID post_fd = sceIoOpen("ux0:data/EpicVitaCloud/post_session.json", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
    if (post_fd >= 0) {
        sceIoWrite(post_fd, res.c_str(), res.size());
        sceIoClose(post_fd);
    }

       int post_err = json_get_int(res, "errorCode", 0);
    std::string post_desc = json_get_string(res, "statusDescription");
    std::string session_id = json_get_string(res, "sessionId");

      // Só aborta se NÃO veio sessionId ou se veio erro fatal sem sessão criada
    if (session_id.empty()) {
        MutexLock lk(g_stats_mtx);
        g_stats.state = CLOUD_STATE_ERROR;
        if (!post_desc.empty()) {
            g_stats.status_text = "GFN: " + post_desc;
        } else if (res.empty()) {
            g_stats.status_text = "Erro de rede / sem resposta do servidor";
        } else {
            g_stats.status_text = "Erro ao criar sessao (" + std::to_string(post_err) + ")";
        }
        g_session_active = false;
        return 0;
    }

    // Usa o serverId exato retornado pelo POST (ex: NP-MIA-04 -> np-mia-04.cloudmatchbeta.nvidiagrid.net)
    std::string srv_id = json_get_string(res, "serverId");
    if (!srv_id.empty()) {
        std::string lower_srv = srv_id;
        for (char& c : lower_srv) c = (char)tolower((unsigned char)c);
        active_host = std::string("https://") + lower_srv + ".cloudmatchbeta.nvidiagrid.net";
    }

        // Polling da fila até a sessão ficar pronta (status == 2)
    std::string signaling_url;
    bool ws_tried = false;
    while (g_running && g_session_active && !g_stop_session_req) {
        std::string poll_res = http_json_call(active_host + "/v2/session/" + session_id, "GET", "", auth);
        int st = json_get_int(poll_res, "status", 0);

        int qpos = json_get_int(poll_res, "queuePosition", 0);
        int eta = json_get_int(poll_res, "seatSetupEta", 0);
        std::string sig = json_get_string(poll_res, "signalingUrl");
        if (!sig.empty()) signaling_url = sig;

        SceUID pfd = sceIoOpen("ux0:data/EpicVitaCloud/poll_session.json",
                               SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
        if (pfd >= 0) {
            sceIoWrite(pfd, poll_res.c_str(), poll_res.size());
            sceIoClose(pfd);
        }

               std::string media_ip = "";
        size_t ci_pos = poll_res.find("\"connectionInfo\"");
        if (ci_pos != std::string::npos) {
            media_ip = json_get_string(poll_res.substr(ci_pos), "ip");
        }

        if (!ws_tried && (!signaling_url.empty() || !media_ip.empty())) {
            ws_tried = true;
            std::string target_ws = !signaling_url.empty()
                ? signaling_url
                : ("wss://" + media_ip + ":443/nvst/");
            run_webrtc_signaling_loop(target_ws, session_id, auth);
        }

        if (st == 2) {
            MutexLock lk(g_stats_mtx);
            g_stats.state = CLOUD_STATE_STREAMING;
            g_stats.status_text = "Sessao pronta! Aguardando fluxo WebRTC...";
            break;
        } else if (st == 3 || st == 6) {
            MutexLock lk(g_stats_mtx);
            g_stats.state = CLOUD_STATE_ERROR;
            g_stats.status_text = "Sessao encerrada pelo servidor (" + std::to_string(st) + ")";
            g_session_active = false;
            return 0;
        } else {
            MutexLock lk(g_stats_mtx);
            g_stats.state = CLOUD_STATE_IN_QUEUE;
            g_stats.queue_position = qpos;
            g_stats.estimated_wait_sec = eta;
            g_stats.status_text = (qpos > 0) ? ("Na fila: posicao " + std::to_string(qpos)) : "Preparando rig RTX...";
        }
        sceKernelDelayThread(2000 * 1000);
    }

    init_udp_socket();
    uint8_t rx_buf[2048];
    while (g_running && g_session_active && !g_stop_session_req) {
        if (g_udp_sock >= 0) {
            struct sockaddr_in src = {};
            socklen_t slen = sizeof(src);
            int n = recvfrom(g_udp_sock, rx_buf, sizeof(rx_buf), 0, (struct sockaddr*)&src, &slen);
            if (n > 0) {
                g_media_peer = src;
                g_has_media_peer = true;
                {
                    MutexLock lk(g_stats_mtx);
                    g_stats.packets_received++;
                }
                decode_incoming_media_packet(rx_buf, n);
            }
        }
        sceKernelDelayThread(1000);
    }

    http_json_call(active_host + "/v2/session/" + session_id, "DELETE", "", auth);
    close_udp_socket();
    g_session_active = false;
    return 0;
}

bool cloud_engine_init() {
    sceSysmoduleLoadModule(SCE_SYSMODULE_NET);
    sceSysmoduleLoadModule(SCE_SYSMODULE_HTTP);
    static uint8_t net_mem[1024 * 1024];
    SceNetInitParam param = {net_mem, sizeof(net_mem), 0};
    sceNetInit(&param);
    sceNetCtlInit();
    curl_global_init(CURL_GLOBAL_DEFAULT);

    g_stats_mtx = sceKernelCreateMutex("cloud_stats_mtx", 0, 0, nullptr);
    g_frame_mtx = sceKernelCreateMutex("cloud_frame_mtx", 0, 0, nullptr);
    g_running = true;

    init_audio_pipeline();
    g_media_decoder.init(STREAM_W, STREAM_H);
    load_tokens_from_disk();

    MutexLock lk(g_stats_mtx);
    g_stats.state = CLOUD_STATE_IDLE;
    g_stats.bitrate_kbps = 10000;
    g_stats.video_fps = 60;
    g_stats.latency_ms = 0;
    return true;
}

void cloud_engine_shutdown() {
    g_stop_session_req = true;
    g_running = false;
    if (g_worker_thid >= 0) {
        sceKernelWaitThreadEnd(g_worker_thid, nullptr, nullptr);
        sceKernelDeleteThread(g_worker_thid);
        g_worker_thid = -1;
    }
shutdown_audio_pipeline();
g_media_decoder.shutdown();
if (g_stats_mtx >= 0) sceKernelDeleteMutex(g_stats_mtx);
if (g_frame_mtx >= 0) sceKernelDeleteMutex(g_frame_mtx);
curl_global_cleanup();
}
bool cloud_gfn_start_device_login(GfnDeviceLogin& out_login) {
std::string client_id = "q61ddeJrVt7O90Nl-P-N7I36yctih4Ml6FyXLrb6j-U";
std::string idp_id = "PDiAhv2kJTFeQ7WOPqiQ2tRZ7lGhR2X11dXvM4TZSxg";
std::string dev_id = get_vita_device_uuid();
std::string h = "login.";
h += "nvidia.com";
std::string url = "https://" + h + "/device/authorize";
std::string body = "client_id=" + client_id
+ "&scope=openid%20consent%20email%20tk_client%20age"
+ "&device_id=" + dev_id
+ "&display_name=OpenNOW%20Vita"
+ "&idp_id=" + idp_id;
std::string res = http_json_call(url, "POST", body, "", "application/x-www-form-urlencoded");
sceIoMkdir("ux0:data/EpicVitaCloud", 0777);
SceUID fd = sceIoOpen("ux0:data/EpicVitaCloud/login_debug.json", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
if (fd >= 0) {
sceIoWrite(fd, res.c_str(), res.size());
sceIoClose(fd);
}
std::string dc = json_get_string(res, "device_code");
std::string uc = json_get_string(res, "user_code");
std::string vu = json_get_string(res, "verification_uri_complete");
if (vu.empty()) vu = json_get_string(res, "verification_uri");
int iv = json_get_int(res, "interval", 5);
out_login.device_code = dc;
out_login.user_code = uc.empty() ? "ERRO-REDE" : uc;
out_login.verification_url = vu.empty() ? (std::string("https://") + "nvidia.com") : vu;
out_login.active = !dc.empty();
out_login.status_text = dc.empty() ? "Falha ao obter codigo NVIDIA" : "Escaneie o QR Code ou digite o codigo";
g_device_code = dc;
g_login_code = out_login.user_code;
g_login_url = out_login.verification_url;
g_poll_interval = (iv > 0) ? iv : 5;
return out_login.active;
}
bool cloud_gfn_poll_device_login(GfnDeviceLogin& login, std::string& out_access_token, std::string& out_user_name) {
if (login.device_code.empty()) return false;
SceRtcTick now;
sceRtcGetCurrentTick(&now);
if ((now.tick - g_last_poll_tick) < (uint64_t)g_poll_interval * 1000000ULL) return false;
g_last_poll_tick = now.tick;
std::string client_id = "q61ddeJrVt7O90Nl-P-N7I36yctih4Ml6FyXLrb6j-U";
std::string h = "login.";
h += "nvidia.com";
std::string token_url = "https://" + h + "/token";
std::string body = "grant_type=urn:ietf:params:oauth:grant-type:device_code"
"&device_code=" + login.device_code +
"&client_id=" + client_id;
std::string res = http_json_call(token_url, "POST", body, "", "application/x-www-form-urlencoded");
std::string at = json_get_string(res, "access_token");
if (!at.empty()) {
g_access_token = at;
g_refresh_token = json_get_string(res, "refresh_token");
g_id_token = json_get_string(res, "id_token");
save_tokens_to_disk();
out_access_token = g_id_token.empty() ? at : g_id_token;
out_user_name = json_get_string(res, "preferred_username");
if (out_user_name.empty()) out_user_name = "Usuario GFN";
login.active = false;
login.status_text = "Conectado!";
return true;
}
return false;
}
bool cloud_session_start(const std::string& provider,
const std::string& server_host,
const std::string& app_name,
const std::string& game_title,
const std::string& epic_token,
const std::string& gfn_token,
int target_bitrate_kbps) {
(void)epic_token;
if (g_session_active) return false;
g_selected_provider = provider;
g_selected_server = server_host;
g_cur_app_name = app_name.empty() ? game_title : app_name;
g_game_title = game_title;
if (!gfn_token.empty()) {
if (g_id_token.empty()) g_id_token = gfn_token;
if (g_access_token.empty()) g_access_token = gfn_token;
save_tokens_to_disk();
}
{
MutexLock lk(g_stats_mtx);
g_stats.server_region = server_host;
g_stats.bitrate_kbps = (target_bitrate_kbps > 0) ? target_bitrate_kbps : 10000;
g_stats.video_fps = 60;
}
g_stop_session_req = false;
g_session_active = true;
g_worker_thid = sceKernelCreateThread("cloud_worker", cloud_worker_thread, 0x10000100, 0x40000, 0, 0, nullptr);
if (g_worker_thid >= 0) {
sceKernelStartThread(g_worker_thid, 0, nullptr);
return true;
}
g_session_active = false;
return false;
}
void cloud_session_update(const SceCtrlData& pad, bool touch_rear_triggers) {
(void)touch_rear_triggers;
if (!g_has_media_peer || g_udp_sock < 0) return;
uint8_t pkt[12] = {'I', 'N', 'P', 1, 0, 0, 0, 0, 0, 0, 0, 0};
memcpy(pkt + 4, &pad.buttons, sizeof(uint32_t));
pkt[8] = pad.lx;
pkt[9] = pad.ly;
pkt[10] = pad.rx;
pkt[11] = pad.ry;
sendto(g_udp_sock, pkt, sizeof(pkt), 0, (struct sockaddr*)&g_media_peer, sizeof(g_media_peer));
}
void cloud_session_render_video() {
if (!g_tex_created) {
glGenTextures(1, &g_video_tex);
glBindTexture(GL_TEXTURE_2D, g_video_tex);
glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, STREAM_W, STREAM_H, 0, GL_RGBA, GL_UNSIGNED_BYTE, g_frame_rgba.data());
g_tex_created = true;
}
if (g_frame_dirty) {
MutexLock lk(g_frame_mtx);
glBindTexture(GL_TEXTURE_2D, g_video_tex);
glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, STREAM_W, STREAM_H, GL_RGBA, GL_UNSIGNED_BYTE, g_frame_rgba.data());
g_frame_dirty = false;
}
glEnable(GL_TEXTURE_2D);
glBindTexture(GL_TEXTURE_2D, g_video_tex);
glColor4f(1.0f, 1.0f, 1.0f, 1.0f);
glBegin(GL_QUADS);
glTexCoord2f(0.0f, 0.0f); glVertex2f(0.0f, 0.0f);
glTexCoord2f(1.0f, 0.0f); glVertex2f(960.0f, 0.0f);
glTexCoord2f(1.0f, 1.0f); glVertex2f(960.0f, 544.0f);
glTexCoord2f(0.0f, 1.0f); glVertex2f(0.0f, 544.0f);
glEnd();
glDisable(GL_TEXTURE_2D);
}
void cloud_session_stop() {
g_stop_session_req = true;
}
CloudStats cloud_session_get_stats() {
MutexLock lk(g_stats_mtx);
return g_stats;
}
