#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/ctrl.h>
#include <psp2/touch.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <psp2/sysmodule.h>
#include <psp2/net/net.h>
#include <psp2/net/netctl.h>
#include <psp2/net/http.h>
#include <psp2/libssl.h>
#include <psp2/apputil.h>
#include <vitaGL.h>

#include "cloud_engine.hpp"
#include "qrcodegen.hpp"

#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <cmath>
#include <cctype>
#include <vector>
#include <string>
#include <algorithm>
#include <atomic>
#include <mutex>

#define SCREEN_W 960
#define SCREEN_H 544

struct Color4 {
    uint8_t r, g, b, a;
};

enum AppTab {
    TAB_CATALOG = 0,
    TAB_ACCOUNT = 1,
    TAB_SETTINGS = 2
};

struct GameItem {
    std::string app_name;
    std::string title;
    std::string genre;
    std::string provider;
    Color4 c1;
    Color4 c2;
    bool favorite;
};

struct AppConfig {
    char epic_user[64];
    char epic_token[512];
    char gfn_user[64];
    char gfn_token[2048];
    int bitrate_kbps;
    int render_mode;
    bool touch_rear_triggers;
};

static AppConfig g_cfg = {
    "", "", "", "", 10000, 0, true
};

static AppTab g_tab = TAB_CATALOG;
static std::vector<GameItem> g_all_games;
static std::vector<int> g_filtered_indices;
static std::string g_search_query;
static bool g_only_favorites = false;
static int g_selected_idx = 0;
static int g_account_idx = 0;
static int g_settings_idx = 0;

static bool g_streaming = false;
static std::string g_status_msg = "Pronto. Selecione um jogo e aperte [X] para iniciar na nuvem!";
static std::mutex g_net_mtx;

// QR Code real via qrcodegen
static int g_qr_size = 0;
static std::vector<uint8_t> g_qr_matrix;
static std::string g_qr_label = "EPIC-LOGIN";
static std::string g_qr_url_hint = "ESCANEIE COM A CAMERA DO CELULAR";

// Pareamento GeForce NOW / Wi-Fi Local
static GfnDeviceLogin g_gfn_login = {false, "", "", "", ""};
static std::atomic<bool> g_local_pair_running(false);

// Teclado Virtual Nativo
static bool g_vkb_active = false;
static int g_vkb_target = 0;
static std::string g_vkb_title;
static std::string g_vkb_buffer;
static int g_vkb_row = 0;
static int g_vkb_col = 0;
static bool g_vkb_shift = false;

static const char* VKB_ROWS_LOWER[4] = {
    "1234567890-=",
    "qwertyuiop[]",
    "asdfghjkl;'/",
    "zxcvbnm,._~?"
};

static const char* VKB_ROWS_UPPER[4] = {
    "!@#$%^&*()_+",
    "QWERTYUIOP{}",
    "ASDFGHJKL:\">",
    "ZXCVBNM<?~?="
};

static const uint8_t* get_glyph_5x7(char c) {
    c = (char)toupper((unsigned char)c);
    static const uint8_t G_SPACE[7] = {0,0,0,0,0,0,0};
    static const uint8_t G_A[7] = {0x0E,0x11,0x11,0x1F,0x11,0x11,0x11};
    static const uint8_t G_B[7] = {0x1E,0x11,0x11,0x1E,0x11,0x11,0x1E};
    static const uint8_t G_C[7] = {0x0E,0x11,0x10,0x10,0x10,0x11,0x0E};
    static const uint8_t G_D[7] = {0x1C,0x12,0x11,0x11,0x11,0x12,0x1C};
    static const uint8_t G_E[7] = {0x1F,0x10,0x10,0x1E,0x10,0x10,0x1F};
    static const uint8_t G_F[7] = {0x1F,0x10,0x10,0x1E,0x10,0x10,0x10};
    static const uint8_t G_G[7] = {0x0E,0x11,0x10,0x17,0x11,0x11,0x0F};
    static const uint8_t G_H[7] = {0x11,0x11,0x11,0x1F,0x11,0x11,0x11};
    static const uint8_t G_I[7] = {0x0E,0x04,0x04,0x04,0x04,0x04,0x0E};
    static const uint8_t G_J[7] = {0x07,0x02,0x02,0x02,0x02,0x12,0x0C};
    static const uint8_t G_K[7] = {0x11,0x12,0x14,0x18,0x14,0x12,0x11};
    static const uint8_t G_L[7] = {0x10,0x10,0x10,0x10,0x10,0x10,0x1F};
    static const uint8_t G_M[7] = {0x11,0x1B,0x15,0x15,0x11,0x11,0x11};
    static const uint8_t G_N[7] = {0x11,0x11,0x19,0x15,0x13,0x11,0x11};
    static const uint8_t G_O[7] = {0x0E,0x11,0x11,0x11,0x11,0x11,0x0E};
    static const uint8_t G_P[7] = {0x1E,0x11,0x11,0x1E,0x10,0x10,0x10};
    static const uint8_t G_Q[7] = {0x0E,0x11,0x11,0x11,0x15,0x12,0x0D};
    static const uint8_t G_R[7] = {0x1E,0x11,0x11,0x1E,0x14,0x12,0x11};
    static const uint8_t G_S[7] = {0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E};
    static const uint8_t G_T[7] = {0x1F,0x04,0x04,0x04,0x04,0x04,0x04};
    static const uint8_t G_U[7] = {0x11,0x11,0x11,0x11,0x11,0x11,0x0E};
    static const uint8_t G_V[7] = {0x11,0x11,0x11,0x11,0x11,0x0A,0x04};
    static const uint8_t G_W[7] = {0x11,0x11,0x11,0x15,0x15,0x15,0x0A};
    static const uint8_t G_X[7] = {0x11,0x11,0x0A,0x04,0x0A,0x11,0x11};
    static const uint8_t G_Y[7] = {0x11,0x11,0x0A,0x04,0x04,0x04,0x04};
    static const uint8_t G_Z[7] = {0x1F,0x01,0x02,0x04,0x08,0x10,0x1F};
    static const uint8_t G_0[7] = {0x0E,0x11,0x13,0x15,0x19,0x11,0x0E};
    static const uint8_t G_1[7] = {0x04,0x0C,0x04,0x04,0x04,0x04,0x0E};
    static const uint8_t G_2[7] = {0x0E,0x11,0x01,0x02,0x04,0x08,0x1F};
    static const uint8_t G_3[7] = {0x1F,0x02,0x04,0x02,0x01,0x11,0x0E};
    static const uint8_t G_4[7] = {0x02,0x06,0x0A,0x12,0x1F,0x02,0x02};
    static const uint8_t G_5[7] = {0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E};
    static const uint8_t G_6[7] = {0x06,0x08,0x10,0x1E,0x11,0x11,0x0E};
    static const uint8_t G_7[7] = {0x1F,0x01,0x02,0x04,0x08,0x08,0x08};
    static const uint8_t G_8[7] = {0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E};
    static const uint8_t G_9[7] = {0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C};
    static const uint8_t G_COLON[7] = {0x00,0x04,0x04,0x00,0x04,0x04,0x00};
    static const uint8_t G_DOT[7]   = {0x00,0x00,0x00,0x00,0x00,0x0C,0x0C};
    static const uint8_t G_COMMA[7] = {0x00,0x00,0x00,0x00,0x04,0x04,0x08};
    static const uint8_t G_DASH[7]  = {0x00,0x00,0x00,0x1F,0x00,0x00,0x00};
    static const uint8_t G_SLASH[7] = {0x01,0x02,0x02,0x04,0x08,0x08,0x10};
    static const uint8_t G_LBRK[7]  = {0x0E,0x08,0x08,0x08,0x08,0x08,0x0E};
    static const uint8_t G_RBRK[7]  = {0x0E,0x02,0x02,0x02,0x02,0x02,0x0E};
    static const uint8_t G_EXCL[7]  = {0x04,0x04,0x04,0x04,0x04,0x00,0x04};
    static const uint8_t G_QUES[7]  = {0x0E,0x11,0x01,0x02,0x04,0x00,0x04};
    static const uint8_t G_STAR[7]  = {0x00,0x15,0x0E,0x1F,0x0E,0x15,0x00};
    static const uint8_t G_PLUS[7]  = {0x00,0x04,0x04,0x1F,0x04,0x04,0x00};
    static const uint8_t G_EQ[7]    = {0x00,0x00,0x1F,0x00,0x1F,0x00,0x00};
    static const uint8_t G_UNDER[7] = {0x00,0x00,0x00,0x00,0x00,0x00,0x1F};
    static const uint8_t G_AT[7]    = {0x0E,0x11,0x17,0x15,0x17,0x10,0x0E};

    switch (c) {
        case 'A': return G_A; case 'B': return G_B; case 'C': return G_C; case 'D': return G_D;
        case 'E': return G_E; case 'F': return G_F; case 'G': return G_G; case 'H': return G_H;
        case 'I': return G_I; case 'J': return G_J; case 'K': return G_K; case 'L': return G_L;
        case 'M': return G_M; case 'N': return G_N; case 'O': return G_O; case 'P': return G_P;
        case 'Q': return G_Q; case 'R': return G_R; case 'S': return G_S; case 'T': return G_T;
        case 'U': return G_U; case 'V': return G_V; case 'W': return G_W; case 'X': return G_X;
        case 'Y': return G_Y; case 'Z': return G_Z;
        case '0': return G_0; case '1': return G_1; case '2': return G_2; case '3': return G_3;
        case '4': return G_4; case '5': return G_5; case '6': return G_6; case '7': return G_7;
        case '8': return G_8; case '9': return G_9;
        case ':': return G_COLON; case '.': return G_DOT; case ',': return G_COMMA;
        case '-': return G_DASH;  case '/': return G_SLASH; case '[': return G_LBRK;
        case ']': return G_RBRK;  case '!': return G_EXCL;  case '?': return G_QUES;
        case '*': return G_STAR;  case '+': return G_PLUS;  case '=': return G_EQ;
        case '_': return G_UNDER; case '@': return G_AT;
        default:  return G_SPACE;
    }
}

static void gl_fill_rect(float x, float y, float w, float h, Color4 col) {
    glColor4ub(col.r, col.g, col.b, col.a);
    glBegin(GL_QUADS);
    glVertex2f(x, y);
    glVertex2f(x + w, y);
    glVertex2f(x + w, y + h);
    glVertex2f(x, y + h);
    glEnd();
}

static void gl_draw_rect_outline(float x, float y, float w, float h, float t, Color4 col) {
    gl_fill_rect(x, y, w, t, col);
    gl_fill_rect(x, y + h - t, w, t, col);
    gl_fill_rect(x, y, t, h, col);
    gl_fill_rect(x + w - t, y, t, h, col);
}

static void gl_draw_text(float x, float y, float scale, Color4 col, const std::string& text) {
    glColor4ub(col.r, col.g, col.b, col.a);
    glBegin(GL_QUADS);
    float cx = x;
    for (size_t i = 0; i < text.size(); i++) {
        char ch = text[i];
        if (ch == '\n') {
            cx = x;
            y += 9.0f * scale;
            continue;
        }
        const uint8_t* glyph = get_glyph_5x7(ch);
        for (int row = 0; row < 7; row++) {
            uint8_t bits = glyph[row];
            for (int bit = 0; bit < 5; bit++) {
                if (bits & (1 << (4 - bit))) {
                    float px = cx + bit * scale;
                    float py = y + row * scale;
                    glVertex2f(px, py);
                    glVertex2f(px + scale, py);
                    glVertex2f(px + scale, py + scale);
                    glVertex2f(px, py + scale);
                }
            }
        }
        cx += 6.0f * scale;
    }
    glEnd();
}

static void ensure_data_dir() {
    sceIoMkdir("ux0:data", 0777);
    sceIoMkdir("ux0:data/EpicVitaCloud", 0777);
}

static void save_config() {
    ensure_data_dir();
    SceUID fd = sceIoOpen("ux0:data/EpicVitaCloud/config.bin", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
    if (fd >= 0) {
        sceIoWrite(fd, &g_cfg, sizeof(g_cfg));
        sceIoClose(fd);
    }
}

static void load_config() {
    SceUID fd = sceIoOpen("ux0:data/EpicVitaCloud/config.bin", SCE_O_RDONLY, 0);
    if (fd >= 0) {
        sceIoRead(fd, &g_cfg, sizeof(g_cfg));
        sceIoClose(fd);
    }
}

static void save_favorites() {
    ensure_data_dir();
    SceUID fd = sceIoOpen("ux0:data/EpicVitaCloud/favorites.txt", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
    if (fd >= 0) {
        for (const auto& g : g_all_games) {
            if (g.favorite) {
std::string line = g.app_name + "\n";
sceIoWrite(fd, line.c_str(), line.size());
}
}
sceIoClose(fd);
}
}
static void load_favorites() {
SceUID fd = sceIoOpen("ux0:data/EpicVitaCloud/favorites.txt", SCE_O_RDONLY, 0);
if (fd < 0) return;
char buf[4096];
int n = sceIoRead(fd, buf, sizeof(buf) - 1);
sceIoClose(fd);
if (n <= 0) return;
buf[n] = '\0';
std::string data(buf);
for (auto& g : g_all_games) {
if (data.find(g.app_name + "\n") != std::string::npos) {
g.favorite = true;
}
}
}
static void rebuild_filtered_catalog() {
g_filtered_indices.clear();
std::string q_low = g_search_query;
std::transform(q_low.begin(), q_low.end(), q_low.begin(), ::tolower);
for (int i = 0; i < (int)g_all_games.size(); i++) {
const auto& g = g_all_games[i];
if (g_only_favorites && !g.favorite) continue;
if (!q_low.empty()) {
std::string t_low = g.title;
std::transform(t_low.begin(), t_low.end(), t_low.begin(), ::tolower);
if (t_low.find(q_low) == std::string::npos) continue;
}
g_filtered_indices.push_back(i);
}
if (g_selected_idx >= (int)g_filtered_indices.size()) {
g_selected_idx = g_filtered_indices.empty() ? 0 : (int)g_filtered_indices.size() - 1;
}
}
static void init_default_epic_cloud_catalog() {
g_all_games = {
{"Fortnite",        "FORTNITE",            "Battle Royale", "GeForce NOW", {26, 82, 168, 255},  {11, 35, 82, 255},  true},
{"FallGuys",        "FALL GUYS",           "Party / Online","GeForce NOW", {214, 51, 132, 255}, {98, 20, 62, 255},  true},
{"RocketLeague",    "ROCKET LEAGUE",       "Esportes",      "GeForce NOW", {230, 110, 20, 255}, {110, 42, 10, 255}, false},
{"GenshinImpact",   "GENSHIN IMPACT",      "Action RPG",    "GeForce NOW", {52, 152, 219, 255}, {24, 74, 118, 255}, false},
{"AlanWake2",       "ALAN WAKE 2",         "Survival",      "GeForce NOW", {44, 62, 80, 255},   {18, 26, 36, 255},  false},
{"Control",         "CONTROL ULTIMATE",    "Acao / Sci-Fi", "GeForce NOW", {192, 57, 43, 255},  {88, 24, 18, 255},  false},
{"DeathStranding",  "DEATH STRANDING",     "Aventura",      "GeForce NOW", {39, 174, 96, 255},  {18, 82, 46, 255},  false},
{"TombRaider",      "SHADOW TOMB RAIDER",  "Aventura",      "GeForce NOW", {142, 68, 173, 255}, {65, 28, 84, 255},  false},
{"Cyberpunk2077",   "CYBERPUNK 2077",      "RPG / Mundo",   "GeForce NOW", {241, 196, 15, 255}, {115, 92, 10, 255}, false},
{"Witcher3",        "THE WITCHER 3",       "RPG Fantasia",  "GeForce NOW", {127, 140, 141, 255},{52, 60, 64, 255},  false},
{"DyingLight2",     "DYING LIGHT 2",       "Zumbis / Acao", "GeForce NOW", {211, 84, 0, 255},   {96, 38, 0, 255},   false},
{"FortniteCloud",   "FORTNITE (XCLOUD)",   "Sem Fila Free", "Xbox Cloud",  {16, 124, 16, 255},  {10, 64, 10, 255},  true}
};
load_favorites();
rebuild_filtered_catalog();
}
static std::string vita_https_request(const std::string& url,
const std::string& method,
const std::string& auth_header,
const std::string& content_type,
const std::string& body) {
std::string response;
int tpl = sceHttpCreateTemplate("EpicVitaCloud/2.0", SCE_HTTP_VERSION_1_1, SCE_TRUE);
if (tpl < 0) return "";
sceHttpSetResolveTimeOut(tpl, 5 * 1000 * 1000);
sceHttpSetConnectTimeOut(tpl, 5 * 1000 * 1000);
sceHttpSetSendTimeOut(tpl, 5 * 1000 * 1000);
sceHttpSetRecvTimeOut(tpl, 5 * 1000 * 1000);
sceHttpsDisableOption(SCE_HTTPS_FLAG_SERVER_VERIFY);
int conn = sceHttpCreateConnectionWithURL(tpl, url.c_str(), SCE_TRUE);
if (conn < 0) {
sceHttpDeleteTemplate(tpl);
return "";
}
int m = (method == "POST") ? SCE_HTTP_METHOD_POST : SCE_HTTP_METHOD_GET;
int req = sceHttpCreateRequestWithURL(conn, m, url.c_str(), body.size());
if (req >= 0) {
if (!auth_header.empty()) {
sceHttpAddRequestHeader(req, "Authorization", auth_header.c_str(), SCE_HTTP_HEADER_OVERWRITE);
}
if (!content_type.empty()) {
sceHttpAddRequestHeader(req, "Content-Type", content_type.c_str(), SCE_HTTP_HEADER_OVERWRITE);
}
if (sceHttpSendRequest(req, body.empty() ? nullptr : body.c_str(), body.size()) >= 0) {
char buf[2048];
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
static std::string extract_json_value(const std::string& json, const std::string& key) {
std::string pat = """ + key + """;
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
static void generate_real_qr_matrix(const std::string& text, const std::string& label, const std::string& hint) {
qrcodegen::QrCode qr = qrcodegen::QrCode::encodeText(text.c_str(), qrcodegen::QrCode::Ecc::LOW);
int sz = qr.getSize();
g_qr_size = sz;
g_qr_label = label;
g_qr_url_hint = hint;
g_qr_matrix.assign(sz * sz, 0);
for (int y = 0; y < sz; y++) {
for (int x = 0; x < sz; x++) {
g_qr_matrix[y * sz + x] = qr.getModule(x, y) ? 1 : 0;
}
}
}
static void sync_epic_library_direct() {
    if (strlen(g_cfg.epic_token) == 0) return;
    std::string auth = std::string("bearer ") + g_cfg.epic_token;
    std::string res = vita_https_request(
        "https://epicgames.com",
        "GET",
        auth,
        "",
        ""
    );
    if (res.find("records") != std::string::npos) {
        g_status_msg = "Biblioteca Epic Games sincronizada com sucesso!";
    }
}

static int epic_auth_worker(SceSize args, void* argp) {
    (void)args;
    std::string code = *(std::string*)argp;
    delete (std::string*)argp;

    std::string body = "grant_type=authorization_code&code=" + code;
    std::string res = vita_https_request(
        "https://epicgames.com",
        "POST",
        "basic MzRhMDJjZjhmNDQxNGUyOWIxNTkyMTg3NmRhMzZmOWE6ZGFhZmJjY2M3Mzc3NDUwMzlkZmZlNTNkOTRmYzc2Y2Y=",
        "application/x-www-form-urlencoded",
        body
    );

    std::string token = extract_json_value(res, "access_token");
    std::string user  = extract_json_value(res, "displayName");

    if (!token.empty()) {
        snprintf(g_cfg.epic_token, sizeof(g_cfg.epic_token), "%s", token.c_str());
        snprintf(g_cfg.epic_user, sizeof(g_cfg.epic_user), "%s", user.empty() ? "Epic Player" : user.c_str());
        save_config();
        g_status_msg = "Conta Epic conectada: " + std::string(g_cfg.epic_user) + "! Sincronizando...";
        sync_epic_library_direct();
    } else {
        g_status_msg = "Codigo Epic invalido ou expirado. Gere um novo QR Code!";
    }
    return sceKernelExitDeleteThread(0);
}

static void start_epic_auth_async(const std::string& auth_code) {
    g_status_msg = "Autenticando na Epic Games...";
    std::string* code_ptr = new std::string(auth_code);
    SceUID thid = sceKernelCreateThread("EpicAuthWorker", epic_auth_worker, 0x10000100, 0x10000, 0, 0, nullptr);
    if (thid >= 0) {
        sceKernelStartThread(thid, sizeof(code_ptr), &code_ptr);
    } else {
        delete code_ptr;
    }
}

static std::string url_decode(const std::string& str) {
    std::string ret;
    for (size_t i = 0; i < str.size(); i++) {
        if (str[i] == '+') ret += ' ';
        else if (str[i] == '%' && i + 2 < str.size()) {
            int val = 0;
            sscanf(str.substr(i + 1, 2).c_str(), "%x", &val);
            ret += (char)val;
            i += 2;
        } else {
            ret += str[i];
        }
    }
    return ret;
}

static std::string get_form_field(const std::string& body, const std::string& key) {
    std::string pat = key + "=";
    size_t pos = body.find(pat);
    if (pos == std::string::npos) return "";
    size_t start = pos + pat.size();
    size_t end = body.find('&', start);
    std::string raw = (end == std::string::npos) ? body.substr(start) : body.substr(start, end - start);
    return url_decode(raw);
}

static void send_http_response(int cli, const std::string& html_body) {
    char hdr[256];
    snprintf(hdr, sizeof(hdr),
             "HTTP/1.1 200 OK\r\n"
             "Content-Type: text/html; charset=utf-8\r\n"
             "Content-Length: %zu\r\n"
             "Connection: close\r\n\r\n",
             html_body.size());
    std::string full = std::string(hdr) + html_body;
    size_t sent = 0;
    while (sent < full.size()) {
        int r = sceNetSend(cli, full.data() + sent, full.size() - sent, 0);
        if (r <= 0) break;
        sent += (size_t)r;
    }
}

static int local_pair_http_thread(SceSize args, void* argp) {
    (void)args;
    (void)argp;
    int srv = sceNetSocket("VitaPairWeb", SCE_NET_AF_INET, SCE_NET_SOCK_STREAM, 0);
    if (srv < 0) return sceKernelExitDeleteThread(0);

    int yes = 1;
    sceNetSetsockopt(srv, SCE_NET_SOL_SOCKET, SCE_NET_SO_REUSEADDR, &yes, sizeof(yes));

    SceNetSockaddrIn addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_len = sizeof(addr);
    addr.sin_family = SCE_NET_AF_INET;
    addr.sin_port = sceNetHtons(8080);
    addr.sin_addr.s_addr = SCE_NET_INADDR_ANY;

    if (sceNetBind(srv, (SceNetSockaddr*)&addr, sizeof(addr)) < 0 || sceNetListen(srv, 4) < 0) {
        sceNetSocketClose(srv);
        return sceKernelExitDeleteThread(0);
    }

    const std::string L(1, 60);
    const std::string R(1, 62);

    while (g_local_pair_running) {
        SceNetSockaddrIn cli_addr;
        unsigned int cli_len = sizeof(cli_addr);
        int cli = sceNetAccept(srv, (SceNetSockaddr*)&cli_addr, &cli_len);
        if (cli < 0) {
            sceKernelDelayThread(50000);
            continue;
        }

        std::string req;
        char buf[2048];
        size_t header_end = std::string::npos;
        int content_length = 0;

        while (true) {
            int n = sceNetRecv(cli, buf, sizeof(buf), 0);
            if (n <= 0) break;
            req.append(buf, n);

            if (header_end == std::string::npos) {
                header_end = req.find("\r\n\r\n");
                if (header_end != std::string::npos) {
                    std::string hdrs = req.substr(0, header_end);
                    std::string low = hdrs;
                    std::transform(low.begin(), low.end(), low.begin(), ::tolower);
                    size_t cl_pos = low.find("content-length:");
                    if (cl_pos != std::string::npos) {
                        content_length = atoi(low.c_str() + cl_pos + 15);
                    }
                }
            }

            if (header_end != std::string::npos) {
                size_t body_have = req.size() - (header_end + 4);
                if ((int)body_have >= content_length) break;
            }
            if (req.size() > 16384) break;
        }

        if (!req.empty()) {
            if (req.find("POST /save") == 0) {
                std::string body = (header_end != std::string::npos) ? req.substr(header_end + 4) : "";
                std::string gfn_tok = get_form_field(body, "gfn_token");
                std::string epic_cd = get_form_field(body, "epic_code");

                if (!gfn_tok.empty()) {
                    snprintf(g_cfg.gfn_token, sizeof(g_cfg.gfn_token), "%s", gfn_tok.c_str());
                    snprintf(g_cfg.gfn_user, sizeof(g_cfg.gfn_user), "GeForce NOW (ABYA)");
                    save_config();
                    g_status_msg = "GeForce NOW conectado via celular! Pronto para jogar!";
                }
                if (!epic_cd.empty()) {
                    start_epic_auth_async(epic_cd);
                }

                if (!gfn_tok.empty() || !epic_cd.empty()) {
                    g_gfn_login.active = false;
                    g_local_pair_running = false;
                    std::string ok_html =
                        L + "html" + R + L + "head" + R + L + "meta name='viewport' content='width=device-width,initial-scale=1'" + R + L + "/head" + R +
                        L + "body style='background:#0b1018;color:#2ecc71;font-family:sans-serif;text-align:center;padding:40px;'" + R +
                        L + "h2" + R + "PS Vita Conectado!" + L + "/h2" + R +
                        L + "p style='color:#fff;'" + R + "Token salvo no PS Vita com sucesso! Ja pode voltar ao console e abrir o jogo." + L + "/p" + R +
                        L + "/body" + R + L + "/html" + R;
                    send_http_response(cli, ok_html);
                } else {
                    std::string empty_html =
                        L + "html" + R + L + "head" + R + L + "meta name='viewport' content='width=device-width,initial-scale=1'" + R + L + "/head" + R +
                        L + "body style='background:#0b1018;color:#f39c12;font-family:sans-serif;text-align:center;padding:40px;'" + R +
                        L + "h2" + R + "Nenhum campo preenchido!" + L + "/h2" + R +
                        L + "p style='color:#fff;'" + R + "Volte e cole o Token da ABYA ou o Auth Code da Epic antes de enviar." + L + "/p" + R +
                        L + "a href='/' style='display:inline-block;margin-top:16px;padding:12px 24px;background:#2ecc71;color:#000;text-decoration:none;border-radius:8px;font-weight:bold;'" + R + "VOLTAR" + L + "/a" + R +
                        L + "/body" + R + L + "/html" + R;
                    send_http_response(cli, empty_html);
                }
            } else {
                std::string page =
                    L + "html" + R + L + "head" + R + L + "meta name='viewport' content='width=device-width,initial-scale=1'" + R + L + "/head" + R +
                    L + "body style='background:#0b1018;color:#fff;font-family:sans-serif;padding:18px;max-width:480px;margin:auto;'" + R +
                    L + "h2 style='color:#2ecc71;margin-bottom:6px;'" + R + "Conectar Epic + GeForce NOW" + L + "/h2" + R +
                    L + "p style='color:#b8c7d9;font-size:13px;'" + R + "1. Faca login nos botoes abaixo e copie o token ou codigo:" + L + "/p" + R +
                    L + "div style='display:flex;gap:8px;margin-bottom:16px;'" + R +
                    L + "a href='https://epicgames.com' target='_blank' style='flex:1;background:#3498db;color:#fff;text-align:center;padding:12px;border-radius:8px;text-decoration:none;font-weight:bold;font-size:13px;'" + R + "1. Login Epic" + L + "/a" + R +
                    L + "a href='https://geforcenow.com' target='_blank' style='flex:1;background:#27ae60;color:#fff;text-align:center;padding:12px;border-radius:8px;text-decoration:none;font-weight:bold;font-size:13px;'" + R + "2. Login ABYA" + L + "/a" + R +
                    L + "/div" + R +
                    L + "form method='POST' action='/save'" + R +
                    L + "label style='color:#2ecc71;font-weight:bold;font-size:14px;'" + R + "Token GeForce NOW / ABYA:" + L + "/label" + R +
L + "textarea name='gfn_token' rows='4' style='width:100%;margin-top:6px;padding:10px;border-radius:6px;border:none;font-size:14px;' placeholder='Cole aqui o token da ABYA...'" + R + L + "/textarea" + R + L + "br" + R + L + "br" + R +
L + "label style='color:#3498db;font-weight:bold;font-size:14px;'" + R + "Auth Code Epic Games (Opcional - 32 digitos):" + L + "/label" + R +
L + "input type='text' name='epic_code' style='width:100%;margin-top:6px;padding:10px;border-radius:6px;border:none;font-size:14px;' placeholder='Cole aqui o authorizationCode...'/" + R + L + "br" + R + L + "br" + R +
L + "button type='submit' style='width:100%;padding:15px;background:#2ecc71;color:#000;font-weight:bold;font-size:16px;border:none;border-radius:8px;'" + R + "CONECTAR TUDO NO PS VITA" + L + "/button" + R +
L + "/form" + R + L + "/body" + R + L + "/html" + R;
send_http_response(cli, page);
}
}
sceNetSocketClose(cli);
}
sceNetSocketClose(srv);
return sceKernelExitDeleteThread(0);
}
static void trigger_gfn_pairing_async() {
SceNetCtlInfo info;
memset(&info, 0, sizeof(info));
if (sceNetCtlInetGetInfo(SCE_NETCTL_INFO_GET_IP_ADDRESS, &info) >= 0) {
std::string local_url = std::string("http://") + info.ip_address + ":8080";
g_gfn_login.active = true;
g_gfn_login.verification_url = local_url;
g_gfn_login.user_code = info.ip_address;
generate_real_qr_matrix(local_url, "WIFI-PAIR", local_url);
g_status_msg = "Escaneie o QR Code no celular (mesmo Wi-Fi do Vita)!";
if (!g_local_pair_running) {
g_local_pair_running = true;
SceUID thid = sceKernelCreateThread("LocalPairWeb", local_pair_http_thread, 0x10000100, 0x10000, 0, 0, nullptr);
if (thid >= 0) {
sceKernelStartThread(thid, 0, nullptr);
}
}
} else {
g_status_msg = "Conecte o PS Vita ao Wi-Fi primeiro!";
}
}
static void start_direct_cloud_session(const GameItem& game) {
g_streaming = true;
cloud_session_start(
game.provider,
game.app_name,
game.title,
g_cfg.epic_token,
g_cfg.gfn_token,
g_cfg.bitrate_kbps
);
}
static void open_virtual_keyboard(int target, const std::string& title, const std::string& initial) {
g_vkb_active = true;
g_vkb_target = target;
g_vkb_title = title;
g_vkb_buffer = initial;
g_vkb_row = 0;
g_vkb_col = 0;
}
static void commit_virtual_keyboard() {
if (g_vkb_target == 1) {
g_search_query = g_vkb_buffer;
rebuild_filtered_catalog();
g_status_msg = g_search_query.empty() ? "Filtro de busca limpo." : ("Buscando por: " + g_search_query);
} else if (g_vkb_target == 2) {
if (!g_vkb_buffer.empty()) {
start_epic_auth_async(g_vkb_buffer);
}
} else if (g_vkb_target == 3) {
snprintf(g_cfg.gfn_token, sizeof(g_cfg.gfn_token), "%s", g_vkb_buffer.c_str());
snprintf(g_cfg.gfn_user, sizeof(g_cfg.gfn_user), "%s", g_vkb_buffer.empty() ? "" : "Cloud Token Ativo");
save_config();
g_status_msg = "Token Cloud salvo! Agora voce pode abrir os jogos direto!";
}
g_vkb_active = false;
}
static void handle_virtual_keyboard_input(unsigned int pressed) {
if (pressed & SCE_CTRL_UP)    g_vkb_row = (g_vkb_row + 3) % 4;
if (pressed & SCE_CTRL_DOWN)  g_vkb_row = (g_vkb_row + 1) % 4;
if (pressed & SCE_CTRL_LEFT)  g_vkb_col = (g_vkb_col + 11) % 12;
if (pressed & SCE_CTRL_RIGHT) g_vkb_col = (g_vkb_col + 1) % 12;
if (pressed & SCE_CTRL_LTRIGGER) {
g_vkb_shift = !g_vkb_shift;
}
if (pressed & SCE_CTRL_RTRIGGER) {
g_vkb_buffer.push_back(' ');
}
if (pressed & SCE_CTRL_SQUARE) {
if (!g_vkb_buffer.empty()) g_vkb_buffer.pop_back();
}
if (pressed & SCE_CTRL_CROSS) {
const char* row_str = g_vkb_shift ? VKB_ROWS_UPPER[g_vkb_row] : VKB_ROWS_LOWER[g_vkb_row];
g_vkb_buffer.push_back(row_str[g_vkb_col]);
}
if (pressed & SCE_CTRL_START) {
commit_virtual_keyboard();
}
if (pressed & SCE_CTRL_CIRCLE) {
g_vkb_active = false;
g_status_msg = "Entrada cancelada.";
}
}
static void draw_virtual_keyboard() {
gl_fill_rect(0, 0, SCREEN_W, SCREEN_H, {5, 8, 14, 230});
gl_fill_rect(120, 70, 720, 400, {18, 25, 38, 255});
gl_draw_rect_outline(120, 70, 720, 400, 2, {46, 204, 113, 255});
gl_draw_text(145, 90, 2.0f, {46, 204, 113, 255}, g_vkb_title);
gl_fill_rect(145, 125, 670, 42, {10, 14, 22, 255});
gl_draw_rect_outline(145, 125, 670, 42, 1, {90, 115, 145, 255});
std::string disp = g_vkb_buffer.size() > 48 ? g_vkb_buffer.substr(g_vkb_buffer.size() - 48) : g_vkb_buffer;
gl_draw_text(158, 139, 2.0f, {255, 255, 255, 255}, disp + "_");
for (int r = 0; r < 4; r++) {
const char* row_str = g_vkb_shift ? VKB_ROWS_UPPER[r] : VKB_ROWS_LOWER[r];
for (int c = 0; c < 12; c++) {
float kx = 148.0f + c * 55.5f;
float ky = 188.0f + r * 52.0f;
bool sel = (r == g_vkb_row && c == g_vkb_col);
gl_fill_rect(kx, ky, 50, 44, sel ? Color4{46, 204, 113, 255} : Color4{30, 41, 59, 255});
char ch_buf[2] = {row_str[c], '\0'};
gl_draw_text(kx + 18, ky + 13, 2.3f, sel ? Color4{10, 15, 20, 255} : Color4{240, 245, 255, 255}, ch_buf);
}
}
gl_draw_text(145, 412, 1.5f, {160, 185, 210, 255}, "[X] INSERIR   [QUADRADO] APAGAR   [L1] MAIUSCULA   [R1] ESPACO");
gl_draw_text(145, 436, 1.6f, {46, 204, 113, 255}, "[START] CONFIRMAR E SALVAR      [O] CANCELAR");
}
static void draw_game_cover_card(const GameItem& game, float x, float y, float w, float h, bool selected) {
gl_fill_rect(x, y, w, h, game.c2);
gl_fill_rect(x, y, w, h * 0.62f, game.c1);
gl_fill_rect(x + 12, y + 12, 42, 42, {255, 255, 255, 40});
std::string initials;
initials.push_back(game.title[0]);
if (game.title.size() > 1) initials.push_back(game.title[1]);
gl_draw_text(x + 19, y + 24, 2.2f, {255, 255, 255, 245}, initials);
bool is_gfn = (game.provider == "GeForce NOW");
gl_fill_rect(x + w - 108, y + 12, 96, 20, is_gfn ? Color4{46, 204, 113, 230} : Color4{16, 124, 16, 230});
gl_draw_text(x + w - 102, y + 17, 1.3f, {10, 15, 20, 255}, is_gfn ? "GEFORCE NOW" : "XBOX CLOUD");
if (game.favorite) {
gl_draw_text(x + w - 26, y + 40, 2.0f, {255, 215, 0, 255}, "*");
}
gl_fill_rect(x, y + h - 54, w, 54, {8, 12, 20, 225});
std::string short_title = game.title.size() > 18 ? game.title.substr(0, 18) : game.title;
gl_draw_text(x + 12, y + h - 44, 1.8f, {255, 255, 255, 255}, short_title);
gl_draw_text(x + 12, y + h - 22, 1.4f, {155, 180, 205, 255}, game.genre);
if (selected) {
gl_draw_rect_outline(x - 3, y - 3, w + 6, h + 6, 3, {46, 204, 113, 255});
} else {
gl_draw_rect_outline(x, y, w, h, 1, {55, 72, 95, 255});
}
}
static void draw_qr_code(float x, float y, float total_size) {
if (g_qr_size <= 0) return;
int quiet = 4;
int full = g_qr_size + quiet * 2;
float mod = total_size / (float)full;
gl_fill_rect(x, y, total_size, total_size, {255, 255, 255, 255});
for (int r = 0; r < g_qr_size; r++) {
for (int c = 0; c < g_qr_size; c++) {
if (g_qr_matrix[r * g_qr_size + c]) {
gl_fill_rect(x + (c + quiet) * mod, y + (r + quiet) * mod, mod + 0.5f, mod + 0.5f, {10, 14, 20, 255});
}
}
}
}
static void render_ui() {
if (g_streaming) {
cloud_session_render_video();
CloudStats st = cloud_session_get_stats();
gl_fill_rect(0, 0, SCREEN_W, 44, {8, 12, 20, 200});
gl_draw_text(20, 14, 1.7f, {46, 204, 113, 255}, st.status_text);
gl_draw_text(660, 14, 1.5f, {200, 220, 240, 255}, "[START+SELECT+L1] SAIR");
gl_fill_rect(0, SCREEN_H - 36, SCREEN_W, 36, {8, 12, 20, 200});
char hud[128];
snprintf(hud, sizeof(hud), "PACOTES RTP: %u  |  FRAMES H264: %u  |  BITRATE: %d KBPS  |  60 FPS",
st.packets_received, st.frames_decoded, st.bitrate_kbps);
gl_draw_text(20, SCREEN_H - 24, 1.4f, {160, 185, 210, 255}, hud);
return;
}
gl_fill_rect(0, 0, SCREEN_W, SCREEN_H, {11, 16, 26, 255});
gl_fill_rect(0, 0, SCREEN_W, 56, {17, 25, 40, 255});
gl_draw_text(24, 18, 2.3f, {46, 204, 113, 255}, "EPIC VITA CLOUD");
const char* tab_names[3] = {"CATALOGO", "CONTA EPIC", "QUALIDADE"};
for (int i = 0; i < 3; i++) {
float tx = 310.0f + i * 145.0f;
bool active = ((int)g_tab == i);
gl_fill_rect(tx, 12, 134, 34, active ? Color4{46, 204, 113, 255} : Color4{28, 39, 58, 255});
gl_draw_text(tx + 14, 22, 1.6f, active ? Color4{10, 15, 20, 255} : Color4{200, 215, 235, 255}, tab_names[i]);
}
gl_draw_text(765, 22, 1.4f, {140, 165, 195, 255}, "MODO DIRETO CLOUD");
if (g_tab == TAB_CATALOG) {
gl_fill_rect(24, 70, 610, 34, {20, 29, 46, 255});
std::string filter_label = "BUSCA [QUADRADO]: " + (g_search_query.empty() ? std::string("TODOS OS JOGOS") : g_search_query);
gl_draw_text(36, 80, 1.5f, {210, 225, 240, 255}, filter_label);
gl_draw_text(440, 80, 1.5f, g_only_favorites ? Color4{255, 215, 0, 255} : Color4{140, 165, 195, 255},
g_only_favorites ? "[SELECT] FAVORITOS: ON" : "[SELECT] FAVORITOS: OFF");
int total = (int)g_filtered_indices.size();
if (total == 0) {
gl_draw_text(160, 240, 2.0f, {180, 195, 215, 255}, "NENHUM JOGO ENCONTRADO PARA ESTE FILTRO.");
} else {
int page = g_selected_idx / 6;
int start = page * 6;
for (int i = 0; i < 6 && (start + i) < total; i++) {
int idx = start + i;
const GameItem& g = g_all_games[g_filtered_indices[idx]];
int col = i % 3;
int row = i / 3;
float cx = 24.0f + col * 206.0f;
float cy = 118.0f + row * 192.0f;
draw_game_cover_card(g, cx, cy, 194.0f, 178.0f, idx == g_selected_idx);
}
const GameItem& sel = g_all_games[g_filtered_indices[g_selected_idx]];
gl_fill_rect(652, 70, 284, 426, {18, 26, 41, 255});
gl_draw_rect_outline(652, 70, 284, 426, 1, {45, 62, 85, 255});
draw_game_cover_card(sel, 668, 86, 252, 165, false);
gl_draw_text(668, 268, 2.0f, {255, 255, 255, 255}, sel.title);
gl_draw_text(668, 294, 1.5f, {46, 204, 113, 255}, "SERVIDOR: " + sel.provider);
gl_draw_text(668, 316, 1.5f, {160, 185, 210, 255}, "GENERO: " + sel.genre);
gl_draw_text(668, 338, 1.5f, {160, 185, 210, 255}, "RESOLUCAO: 720P 60FPS");
gl_fill_rect(668, 376, 252, 46, {46, 204, 113, 255});
gl_draw_text(692, 392, 1.9f, {10, 15, 20, 255}, "[X] JOGAR NA NUVEM");
gl_fill_rect(668, 434, 252, 40, {30, 42, 62, 255});
gl_draw_text(688, 447, 1.5f, {255, 215, 0, 255}, sel.favorite ? "[TRIANGULO] REMOVER FAV" : "[TRIANGULO] FAVORITAR");
}
} else if (g_tab == TAB_ACCOUNT) {
gl_fill_rect(24, 72, 570, 422, {18, 26, 41, 255});
gl_draw_rect_outline(24, 72, 570, 422, 1, {45, 62, 85, 255});
gl_draw_text(44, 92, 2.0f, {46, 204, 113, 255}, "VINCULAR CONTA EPIC & GEFORCE NOW");
const char* opts[5] = {
"1. GERAR QR CODE EPIC GAMES (SINCRONIZAR JOGOS)",
"2. INSERIR AUTH CODE EPIC GAMES",
"3. PAREAR GEFORCE NOW (ABRIR PAGINA NO CELULAR)",
"4. INSERIR TOKEN MANUAL GFN / XCLOUD",
"5. DESCONECTAR CONTAS"
};
for (int i = 0; i < 5; i++) {
float oy = 140.0f + i * 52.0f;
bool sel = (g_account_idx == i);
gl_fill_rect(44, oy, 530, 42, sel ? Color4{46, 204, 113, 255} : Color4{27, 38, 58, 255});
gl_draw_text(58, oy + 14, 1.6f, sel ? Color4{10, 15, 20, 255} : Color4{235, 242, 252, 255}, std::string("[X] ") + opts[i]);
}
std::string epic_st = strlen(g_cfg.epic_user) > 0 ? std::string(g_cfg.epic_user) : "NAO CONECTADA";
std::string gfn_st  = strlen(g_cfg.gfn_token) > 0 ? std::string(g_cfg.gfn_user)  : "NAO CONECTADA";
gl_draw_text(44, 418, 1.6f, {160, 190, 220, 255}, "EPIC GAMES: " + epic_st);
gl_draw_text(44, 444, 1.6f, {46, 204, 113, 255},  "CLOUD GFN:  " + gfn_st);
if (g_gfn_login.active) {
gl_draw_text(44, 470, 1.5f, {255, 215, 0, 255}, "ESCANEIE O QR OU ACESSE: " + g_gfn_login.verification_url);
}
gl_fill_rect(612, 72, 324, 422, {18, 26, 41, 255});
gl_draw_rect_outline(612, 72, 324, 422, 1, {45, 62, 85, 255});
gl_draw_text(644, 92, 1.8f, {255, 255, 255, 255}, "ESCANEIE COM O CELULAR");
draw_qr_code(654, 128, 240.0f);
gl_draw_text(640, 388, 1.5f, {46, 204, 113, 255}, g_qr_url_hint);
gl_draw_text(640, 414, 1.5f, {170, 190, 215, 255}, "SESSAO: " + g_qr_label);
if (g_gfn_login.active && !g_gfn_login.user_code.empty()) {
gl_draw_text(640, 446, 1.9f, {46, 204, 113, 255}, "IP VITA: " + g_gfn_login.user_code);
gl_draw_text(640, 470, 1.3f, {200, 220, 240, 255}, "ENVIE PELO CELULAR NO MESMO WI-FI...");
}
} else if (g_tab == TAB_SETTINGS) {
gl_fill_rect(24, 72, 912, 422, {18, 26, 41, 255});
gl_draw_rect_outline(24, 72, 912, 422, 1, {45, 62, 85, 255});
gl_draw_text(48, 96, 2.1f, {46, 204, 113, 255}, "AJUSTES DE STREAMING & CONTROLES PS VITA");
const char* rmodes[3] = {"TELA CHEIA (960X544)", "PROPORCIONAL (16:9)", "NITIDEZ MAXIMA"};
char opt0[96], opt1[96], opt2[96];
snprintf(opt0, sizeof(opt0), "BITRATE DE VIDEO:   <  %d KBPS  >", g_cfg.bitrate_kbps);
snprintf(opt1, sizeof(opt1), "MODO DE TELA:       <  %s  >", rmodes[g_cfg.render_mode % 3]);
snprintf(opt2, sizeof(opt2), "TOUCH TRASEIRO L2/R2:  %s", g_cfg.touch_rear_triggers ? "ATIVADO" : "DESATIVADO");
const char* s_opts[4] = {opt0, opt1, opt2, "SALVAR CONFIGURACOES"};
for (int i = 0; i < 4; i++) {
float sy = 152.0f + i * 62.0f;
bool sel = (g_settings_idx == i);
gl_fill_rect(48, sy, 864, 48, sel ? Color4{46, 204, 113, 255} : Color4{27, 38, 58, 255});
gl_draw_text(68, sy + 16, 1.8f, sel ? Color4{10, 15, 20, 255} : Color4{235, 242, 252, 255}, s_opts[i]);
}
}
gl_fill_rect(0, SCREEN_H - 36, SCREEN_W, 36, {15, 22, 35, 255});
gl_draw_text(24, SCREEN_H - 23, 1.5f, {46, 204, 113, 255}, g_status_msg);
gl_draw_text(750, SCREEN_H - 23, 1.4f, {130, 150, 175, 255}, "[L1 / R1] MUDAR ABA");
if (g_vkb_active) {
draw_virtual_keyboard();
}
}
int main() {
sceSysmoduleLoadModule(SCE_SYSMODULE_NET);
sceSysmoduleLoadModule(SCE_SYSMODULE_HTTP);
sceSysmoduleLoadModule(SCE_SYSMODULE_SSL);
SceAppUtilInitParam app_init;
SceAppUtilBootParam app_boot;
memset(&app_init, 0, sizeof(app_init));
memset(&app_boot, 0, sizeof(app_boot));
sceAppUtilInit(&app_init, &app_boot);
SceNetInitParam net_init;
static char net_mem[1024 * 1024];
net_init.memory = net_mem;
net_init.size = sizeof(net_mem);
net_init.flags = 0;
sceNetInit(&net_init);
sceNetCtlInit();
sceHttpInit(1024 * 1024);
sceSslInit(1024 * 1024);
vglInit(0x1000000);
vglWaitVblankStart(GL_TRUE);
glViewport(0, 0, SCREEN_W, SCREEN_H);
glMatrixMode(GL_PROJECTION);
glLoadIdentity();
glOrtho(0.0, SCREEN_W, SCREEN_H, 0.0, -1.0, 1.0);
glMatrixMode(GL_MODELVIEW);
glLoadIdentity();
glEnable(GL_BLEND);
glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
cloud_engine_init();
sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG);
sceTouchSetSamplingState(SCE_TOUCH_PORT_BACK, SCE_TOUCH_SAMPLING_STATE_START);
load_config();
init_default_epic_cloud_catalog();
generate_real_qr_matrix(
"epicgames.com",
"EPIC-LOGIN",
"ESCANEIE PARA GERAR O AUTH CODE"
);
SceCtrlData pad, old_pad;
memset(&old_pad, 0, sizeof(old_pad));
while (true) {
sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DEFAULT);
sceCtrlPeekBufferPositive(0, &pad, 1);
unsigned int pressed = pad.buttons & ~old_pad.buttons;
old_pad = pad;
if (g_vkb_active) {
handle_virtual_keyboard_input(pressed);
} else if (g_streaming) {
cloud_session_update(pad, g_cfg.touch_rear_triggers);
if ((pad.buttons & SCE_CTRL_START) && (pad.buttons & SCE_CTRL_SELECT) && (pad.buttons & SCE_CTRL_LTRIGGER)) {
cloud_session_stop();
g_streaming = false;
g_status_msg = "Sessao Cloud encerrada.";
}
} else {
if (pressed & SCE_CTRL_LTRIGGER) {
g_tab = (AppTab)((g_tab + 2) % 3);
} else if (pressed & SCE_CTRL_RTRIGGER) {
g_tab = (AppTab)((g_tab + 1) % 3);
}
if (g_tab == TAB_CATALOG) {
int total = (int)g_filtered_indices.size();
if (total > 0) {
if ((pressed & SCE_CTRL_RIGHT) && g_selected_idx + 1 < total) g_selected_idx++;
if ((pressed & SCE_CTRL_LEFT) && g_selected_idx - 1 >= 0) g_selected_idx--;
if ((pressed & SCE_CTRL_DOWN) && g_selected_idx + 3 < total) g_selected_idx += 3;
if ((pressed & SCE_CTRL_UP) && g_selected_idx - 3 >= 0) g_selected_idx -= 3;
if (pressed & SCE_CTRL_TRIANGLE) {
GameItem& sel = g_all_games[g_filtered_indices[g_selected_idx]];
sel.favorite = !sel.favorite;
save_favorites();
g_status_msg = sel.favorite ? (sel.title + " adicionado aos Favoritos!") : (sel.title + " removido dos Favoritos.");
if (g_only_favorites) rebuild_filtered_catalog();
}
if (pressed & SCE_CTRL_CROSS) {
const GameItem& sel = g_all_games[g_filtered_indices[g_selected_idx]];
start_direct_cloud_session(sel);
}
}
if (pressed & SCE_CTRL_SQUARE) {
open_virtual_keyboard(1, "PESQUISAR JOGO PELO NOME", g_search_query);
}
if (pressed & SCE_CTRL_SELECT) {
g_only_favorites = !g_only_favorites;
rebuild_filtered_catalog();
g_status_msg = g_only_favorites ? "Exibindo apenas Favoritos." : "Exibindo todos os jogos.";
}
} else if (g_tab == TAB_ACCOUNT) {
if (pressed & SCE_CTRL_DOWN) g_account_idx = (g_account_idx + 1) % 5;
if (pressed & SCE_CTRL_UP) g_account_idx = (g_account_idx + 4) % 5;
if (pressed & SCE_CTRL_CROSS) {
if (g_account_idx == 0) {
generate_real_qr_matrix(
"epicgames.com",
"EPIC-LOGIN",
"ESCANEIE PARA GERAR O AUTH CODE"
);
g_status_msg = "QR Code Epic real gerado! Aponte a camera do celular.";
} else if (g_account_idx == 1) {
open_virtual_keyboard(2, "DIGITE O AUTHORIZATION CODE EPIC", "");
} else if (g_account_idx == 2) {
trigger_gfn_pairing_async();
} else if (g_account_idx == 3) {
open_virtual_keyboard(3, "TOKEN DE SESSAO GFN / XCLOUD", g_cfg.gfn_token);
} else if (g_account_idx == 4) {
memset(g_cfg.epic_user, 0, sizeof(g_cfg.epic_user));
memset(g_cfg.epic_token, 0, sizeof(g_cfg.epic_token));
memset(g_cfg.gfn_user, 0, sizeof(g_cfg.gfn_user));
memset(g_cfg.gfn_token, 0, sizeof(g_cfg.gfn_token));
g_gfn_login.active = false;
g_local_pair_running = false;
save_config();
g_status_msg = "Contas desconectadas.";
}
}
} else if (g_tab == TAB_SETTINGS) {
if (pressed & SCE_CTRL_DOWN) g_settings_idx = (g_settings_idx + 1) % 4;
if (pressed & SCE_CTRL_UP) g_settings_idx = (g_settings_idx + 3) % 4;
if (g_settings_idx == 0) {
if ((pressed & SCE_CTRL_RIGHT) && g_cfg.bitrate_kbps < 15000) g_cfg.bitrate_kbps += 1000;
if ((pressed & SCE_CTRL_LEFT) && g_cfg.bitrate_kbps > 3000) g_cfg.bitrate_kbps -= 1000;
} else if (g_settings_idx == 1) {
if (pressed & SCE_CTRL_RIGHT) g_cfg.render_mode = (g_cfg.render_mode + 1) % 3;
if (pressed & SCE_CTRL_LEFT) g_cfg.render_mode = (g_cfg.render_mode + 2) % 3;
} else if (g_settings_idx == 2 && (pressed & SCE_CTRL_CROSS)) {
g_cfg.touch_rear_triggers = !g_cfg.touch_rear_triggers;
} else if (g_settings_idx == 3 && (pressed & SCE_CTRL_CROSS)) {
save_config();
g_status_msg = "Configuracoes salvas com sucesso!";
}
}
}
glClearColor(0.04f, 0.06f, 0.09f, 1.0f);
glClear(GL_COLOR_BUFFER_BIT);
render_ui();
vglSwapBuffers(GL_FALSE);
}
g_local_pair_running = false;
cloud_engine_shutdown();
sceKernelExitProcess(0);
return 0;
}
