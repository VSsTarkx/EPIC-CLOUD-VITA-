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
    int server_idx;
};

static AppConfig g_cfg = {
    "", "", "", "", 10000, 0, true, 1
};

static const char* SERVER_LABELS[4] = {
    "AUTO (DETECTAR REGIAO)",
    "ABYA (AMERICA DO SUL / BR)",
    "NVIDIA SOUTH AMERICA",
    "NVIDIA FLORIDA (EUA)"
};

static std::string get_selected_server_host() {
    int idx = g_cfg.server_idx % 4;
    if (idx < 0) idx = 0;
    if (idx == 0) return "";
    std::string suffix = ".cloudmatch";
    suffix += "beta.nvidiagrid.net";
    if (idx == 1) return "abya" + suffix;
    if (idx == 2) return "sa-south-1" + suffix;
    return "us-florida" + suffix;
}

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
static std::atomic<bool> g_catalog_syncing(false);

// QR Code real via qrcodegen
static int g_qr_size = 0;
static std::vector<uint8_t> g_qr_matrix;
static std::string g_qr_label = "GFN-LOGIN";
static std::string g_qr_url_hint = "ESCANEIE COM A CAMERA DO CELULAR";

// Login Direto GeForce NOW
static GfnDeviceLogin g_gfn_login = {false, "", "", "", ""};
static std::atomic<bool> g_gfn_pair_running(false);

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

static std::string sanitize_display_user(const char* raw_user) {
    if (!raw_user || raw_user[0] == '\0') return "CONECTADO";
    std::string u(raw_user);
    size_t at = u.find('@');
    if (at != std::string::npos) {
        u = u.substr(0, at);
    }
    if (u.empty()) return "CONECTADO";
    return "CONECTADO (" + u + ")";
}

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
    static const uint8_t G_LPAR[7]  = {0x02,0x04,0x08,0x08,0x08,0x04,0x02};
    static const uint8_t G_RPAR[7]  = {0x08,0x04,0x02,0x02,0x02,0x04,0x08};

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
        case '(': return G_LPAR;  case ')': return G_RPAR;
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
int n = sceIoRead(fd, &g_cfg, sizeof(g_cfg));
sceIoClose(fd);
if (n < (int)sizeof(g_cfg)) {
g_cfg.server_idx = 1;
}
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
{"100083111", "FORTNITE",            "Battle Royale", "GeForce NOW", {26, 82, 168, 255},  {11, 35, 82, 255},  true},
{"100754211", "FALL GUYS",           "Party / Online","GeForce NOW", {214, 51, 132, 255}, {98, 20, 62, 255},  true},
{"100645411", "ROCKET LEAGUE",       "Esportes",      "GeForce NOW", {230, 110, 20, 255}, {110, 42, 10, 255}, false},
{"100931411", "GENSHIN IMPACT",      "Action RPG",    "GeForce NOW", {52, 152, 219, 255}, {24, 74, 118, 255}, false},
{"100182111", "CONTROL ULTIMATE",    "Acao / Sci-Fi", "GeForce NOW", {192, 57, 43, 255},  {88, 24, 18, 255},  false},
{"100349711", "DEATH STRANDING",     "Aventura",      "GeForce NOW", {39, 174, 96, 255},  {18, 82, 46, 255},  false},
{"100051611", "SHADOW TOMB RAIDER",  "Aventura",      "GeForce NOW", {142, 68, 173, 255}, {65, 28, 84, 255},  false},
{"100167411", "CYBERPUNK 2077",      "RPG / Mundo",   "GeForce NOW", {241, 196, 15, 255}, {115, 92, 10, 255}, false},
{"100018111", "THE WITCHER 3",       "RPG Fantasia",  "GeForce NOW", {127, 140, 141, 255},{52, 60, 64, 255},  false},
{"100811111", "DYING LIGHT 2",       "Zumbis / Acao", "GeForce NOW", {211, 84, 0, 255},   {96, 38, 0, 255},   false},
{"FortniteCloud", "FORTNITE (XCLOUD)", "Sem Fila Free", "Xbox Cloud", {16, 124, 16, 255},  {10, 64, 10, 255},  true}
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
static int extract_json_int_after(const std::string& json, size_t start_pos, const std::string& key) {
std::string pat = """ + key + """;
size_t pos = json.find(pat, start_pos);
if (pos == std::string::npos) return 0;
size_t colon = json.find(':', pos + pat.size());
if (colon == std::string::npos) return 0;
size_t v = colon + 1;
while (v < json.size() && (json[v] == ' ' || json[v] == '"')) v++;
return atoi(json.c_str() + v);
}
static std::string extract_json_str_after(const std::string& json, size_t start_pos, const std::string& key) {
std::string pat = """ + key + """;
size_t pos = json.find(pat, start_pos);
if (pos == std::string::npos) return "";
size_t colon = json.find(':', pos + pat.size());
if (colon == std::string::npos) return "";
size_t q1 = json.find('"', colon + 1);
if (q1 == std::string::npos) return "";
size_t q2 = json.find('"', q1 + 1);
if (q2 == std::string::npos) return "";
return json.substr(q1 + 1, q2 - q1 - 1);
}
static int gfn_catalog_sync_thread(SceSize args, void* argp) {
(void)args;
(void)argp;
g_status_msg = "Atualizando catalogo oficial GeForce NOW...";
std::string cat_url = std::string("https://") + "static.nvidiagrid.net/supported-public-game-list/locales/gfnpc-pt-BR.json";
std::string json = vita_https_request(cat_url, "GET", "", "", "");
if (json.size() > 1000) {
std::vector loaded;
loaded.push_back({"FortniteCloud", "FORTNITE (XCLOUD)", "Sem Fila Free", "Xbox Cloud", {16, 124, 16, 255}, {10, 64, 10, 255}, true});
const Color4 palette[5][2] = {
{{26, 82, 168, 255},  {11, 35, 82, 255}},
{{214, 51, 132, 255}, {98, 20, 62, 255}},
{{39, 174, 96, 255},  {18, 82, 46, 255}},
{{142, 68, 173, 255}, {65, 28, 84, 255}},
{{211, 84, 0, 255},   {96, 38, 0, 255}}
};
size_t pos = 0;
int count = 0;
while ((pos = json.find(""id":", pos)) != std::string::npos && count < 120) {
int gid = extract_json_int_after(json, pos, "id");
std::string title = extract_json_str_after(json, pos, "title");
std::string store = extract_json_str_after(json, pos, "store");
if (gid > 0 && !title.empty() && (store == "Epic" || title.find("Fortnite") != std::string::npos || title.find("Rocket") != std::string::npos || title.find("Fall Guys") != std::string::npos || title.find("Genshin") != std::string::npos)) {
std::string up_title = title;
std::transform(up_title.begin(), up_title.end(), up_title.begin(), ::toupper);
int p_idx = count % 5;
loaded.push_back({
std::to_string(gid),
up_title,
store.empty() ? "GeForce NOW" : ("Loja: " + store),
"GeForce NOW",
palette[p_idx][0],
palette[p_idx][1],
(up_title == "FORTNITE")
});
count++;
}
pos += 5;
}
if (loaded.size() > 2) {
std::lock_guardstd::mutex lk(g_net_mtx);
g_all_games = loaded;
load_favorites();
rebuild_filtered_catalog();
g_status_msg = "Catalogo GFN atualizado (" + std::to_string(loaded.size()) + " jogos Epic/Cloud)!";
} else {
g_status_msg = "Catalogo padrao mantido (" + std::to_string(g_all_games.size()) + " jogos).";
}
} else {
g_status_msg = "Usando catalogo local (" + std::to_string(g_all_games.size()) + " jogos).";
}
g_catalog_syncing = false;
return sceKernelExitDeleteThread(0);
}
static void trigger_gfn_catalog_sync() {
if (g_catalog_syncing) return;
g_catalog_syncing = true;
SceUID thid = sceKernelCreateThread("GfnCatSync", gfn_catalog_sync_thread, 0x10000100, 0x20000, 0, 0, nullptr);
if (thid >= 0) {
sceKernelStartThread(thid, 0, nullptr);
} else {
g_catalog_syncing = false;
}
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
    std::string lib_host = "library-";
    lib_host += "service.live.use1a.on.epic";
    lib_host += "https://games.com";
    std::string res = vita_https_request(
        "https://" + lib_host,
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
    std::string tok_host = "account-public-";
    tok_host += "service-prod03.ol.epic";
    tok_host += "https://games.com";

    std::string res = vita_https_request(
        "https://" + tok_host,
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
        g_status_msg = "Conta Epic conectada: " + sanitize_display_user(g_cfg.epic_user) + "! Sincronizando...";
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

static int gfn_device_pair_thread(SceSize args, void* argp) {
    (void)args;
    (void)argp;
    g_status_msg = "Solicitando codigo de login na NVIDIA...";

    if (!cloud_gfn_start_device_login(g_gfn_login)) {
        g_status_msg = g_gfn_login.status_text;
        g_gfn_pair_running = false;
        return sceKernelExitDeleteThread(0);
    }

    generate_real_qr_matrix(
        g_gfn_login.verification_url,
        g_gfn_login.user_code,
        "ESCANEIE OU DIGITE O CODIGO NO CELULAR"
    );
    g_status_msg = g_gfn_login.status_text;

    while (g_gfn_pair_running && g_gfn_login.active) {
        sceKernelDelayThread(5000 * 1000);
        if (!g_gfn_pair_running) break;

        std::string access_token;
        std::string user_name;
        if (cloud_gfn_poll_device_login(g_gfn_login, access_token, user_name)) {
            snprintf(g_cfg.gfn_token, sizeof(g_cfg.gfn_token), "%s", access_token.c_str());
            snprintf(g_cfg.gfn_user, sizeof(g_cfg.gfn_user), "%s", user_name.c_str());
            save_config();
            g_status_msg = "NVIDIA conectada (" + sanitize_display_user(g_cfg.gfn_user) + ")! Pode abrir os jogos!";
            break;
        } else {
            g_status_msg = g_gfn_login.status_text;
        }
    }

    g_gfn_pair_running = false;
    return sceKernelExitDeleteThread(0);
}

static void trigger_gfn_pairing_async() {
    if (g_gfn_pair_running) {
        g_status_msg = "Aguardando autorizacao no celular (" + g_gfn_login.user_code + ")...";
        return;
    }
    g_gfn_pair_running = true;
    SceUID thid = sceKernelCreateThread("GfnDevicePair", gfn_device_pair_thread, 0x10000100, 0x18000, 0, 0, nullptr);
    if (thid >= 0) {
        sceKernelStartThread(thid, 0, nullptr);
    } else {
        g_gfn_pair_running = false;
        g_status_msg = "Erro ao iniciar thread de login NVIDIA.";
    }
}

static void start_direct_cloud_session(const GameItem& game) {
    g_streaming = true;
    cloud_session_start(
        game.provider,
        get_selected_server_host(),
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
        snprintf(g_cfg.gfn_user, sizeof(g_cfg.gfn_user), "%s", g_vkb_buffer.empty() ? "" : "CONECTADO");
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
const char* tab_names[3] = {"CATALOGO", "CONTA GFN", "QUALIDADE"};
for (int i = 0; i < 3; i++) {
float tx = 310.0f + i * 145.0f;
bool active = ((int)g_tab == i);
gl_fill_rect(tx, 12, 134, 34, active ? Color4{46, 204, 113, 255} : Color4{28, 39, 58, 255});
gl_draw_text(tx + 14, 22, 1.6f, active ? Color4{10, 15, 20, 255} : Color4{200, 215, 235, 255}, tab_names[i]);
}
gl_draw_text(765, 22, 1.4f, {140, 165, 195, 255}, "MODO DIRETO CLOUD");
if (g_tab == TAB_CATALOG) {
std::lock_guardstd::mutex lk(g_net_mtx);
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
gl_draw_text(668, 294, 1.5f, {46, 204, 113, 255}, "SERVIDOR: " + std::string(SERVER_LABELS[g_cfg.server_idx % 4]));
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
gl_draw_text(44, 92, 2.0f, {46, 204, 113, 255}, "LOGIN DIRETO GEFORCE NOW & EPIC");
const char* opts[5] = {
"1. CONECTAR GEFORCE NOW DIRETO (QR CODE NVIDIA)",
"2. INSERIR TOKEN MANUAL GFN / XCLOUD",
"3. GERAR QR CODE EPIC GAMES (BIBLIOTECA)",
"4. INSERIR AUTH CODE EPIC GAMES",
"5. DESCONECTAR CONTAS"
};
for (int i = 0; i < 5; i++) {
float oy = 140.0f + i * 52.0f;
bool sel = (g_account_idx == i);
gl_fill_rect(44, oy, 530, 42, sel ? Color4{46, 204, 113, 255} : Color4{27, 38, 58, 255});
gl_draw_text(58, oy + 14, 1.6f, sel ? Color4{10, 15, 20, 255} : Color4{235, 242, 252, 255}, std::string("[X] ") + opts[i]);
}
std::string gfn_st  = strlen(g_cfg.gfn_token) > 0 ? sanitize_display_user(g_cfg.gfn_user)  : "NAO CONECTADA";
std::string epic_st = strlen(g_cfg.epic_user) > 0 ? sanitize_display_user(g_cfg.epic_user) : "NAO CONECTADA";
gl_draw_text(44, 418, 1.6f, {46, 204, 113, 255},  "GEFORCE NOW: " + gfn_st);
gl_draw_text(44, 444, 1.6f, {160, 190, 220, 255}, "EPIC GAMES:  " + epic_st);
if (g_gfn_login.active) {
gl_draw_text(44, 470, 1.5f, {255, 215, 0, 255}, "CODIGO DE ATIVACAO NVIDIA: " + g_gfn_login.user_code);
}
gl_fill_rect(612, 72, 324, 422, {18, 26, 41, 255});
gl_draw_rect_outline(612, 72, 324, 422, 1, {45, 62, 85, 255});
gl_draw_text(644, 92, 1.8f, {255, 255, 255, 255}, "ESCANEIE COM O CELULAR");
draw_qr_code(654, 128, 240.0f);
gl_draw_text(640, 388, 1.4f, {46, 204, 113, 255}, g_qr_url_hint);
gl_draw_text(640, 414, 1.6f, {170, 190, 215, 255}, "CODIGO: " + g_qr_label);
if (g_gfn_login.active && !g_gfn_login.user_code.empty()) {
gl_draw_text(640, 444, 2.1f, {46, 204, 113, 255}, "PIN: " + g_gfn_login.user_code);
gl_draw_text(640, 470, 1.3f, {200, 220, 240, 255}, "AUTORIZE NO NAVEGADOR DO CELULAR...");
}
} else if (g_tab == TAB_SETTINGS) {
gl_fill_rect(24, 72, 912, 422, {18, 26, 41, 255});
gl_draw_rect_outline(24, 72, 912, 422, 1, {45, 62, 85, 255});
gl_draw_text(48, 92, 2.1f, {46, 204, 113, 255}, "SERVIDOR CLOUD & AJUSTES PS VITA");
const char* rmodes[3] = {"TELA CHEIA (960X544)", "PROPORCIONAL (16:9)", "NITIDEZ MAXIMA"};
char opt0[96], opt1[96], opt2[96], opt3[96];
snprintf(opt0, sizeof(opt0), "SERVIDOR GFN:       <  %s  >", SERVER_LABELS[g_cfg.server_idx % 4]);
snprintf(opt1, sizeof(opt1), "BITRATE DE VIDEO:   <  %d KBPS  >", g_cfg.bitrate_kbps);
snprintf(opt2, sizeof(opt2), "MODO DE TELA:       <  %s  >", rmodes[g_cfg.render_mode % 3]);
snprintf(opt3, sizeof(opt3), "TOUCH TRASEIRO L2/R2:  %s", g_cfg.touch_rear_triggers ? "ATIVADO" : "DESATIVADO");
const char* s_opts[5] = {opt0, opt1, opt2, opt3, "SALVAR CONFIGURACOES"};
for (int i = 0; i < 5; i++) {
float sy = 140.0f + i * 54.0f;
bool sel = (g_settings_idx == i);
gl_fill_rect(48, sy, 864, 44, sel ? Color4{46, 204, 113, 255} : Color4{27, 38, 58, 255});
gl_draw_text(68, sy + 14, 1.7f, sel ? Color4{10, 15, 20, 255} : Color4{235, 242, 252, 255}, s_opts[i]);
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
trigger_gfn_catalog_sync();
std::string h_gfn = "play.";
h_gfn += "geforcenow.com";
generate_real_qr_matrix(
"https://" + h_gfn,
"GFN-LOGIN",
"APERTE [X] NA OPCAO 1 PARA GERAR QR"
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
std::lock_guardstd::mutex lk(g_net_mtx);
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
trigger_gfn_pairing_async();
} else if (g_account_idx == 1) {
open_virtual_keyboard(3, "TOKEN DE SESSAO GFN / XCLOUD", g_cfg.gfn_token);
} else if (g_account_idx == 2) {
std::string epic_auth_url = "www.epic";
epic_auth_url += "games.com";
generate_real_qr_matrix(
"https://" + epic_auth_url,
"EPIC-LOGIN",
"ESCANEIE PARA GERAR O AUTH CODE"
);
g_status_msg = "QR Code Epic gerado! Aponte a camera do celular.";
} else if (g_account_idx == 3) {
open_virtual_keyboard(2, "DIGITE O AUTHORIZATION CODE EPIC", "");
} else if (g_account_idx == 4) {
memset(g_cfg.epic_user, 0, sizeof(g_cfg.epic_user));
memset(g_cfg.epic_token, 0, sizeof(g_cfg.epic_token));
memset(g_cfg.gfn_user, 0, sizeof(g_cfg.gfn_user));
memset(g_cfg.gfn_token, 0, sizeof(g_cfg.gfn_token));
g_gfn_login.active = false;
g_gfn_pair_running = false;
save_config();
g_status_msg = "Contas desconectadas.";
}
}
} else if (g_tab == TAB_SETTINGS) {
if (pressed & SCE_CTRL_DOWN) g_settings_idx = (g_settings_idx + 1) % 5;
if (pressed & SCE_CTRL_UP) g_settings_idx = (g_settings_idx + 4) % 5;
if (g_settings_idx == 0) {
if (pressed & SCE_CTRL_RIGHT) g_cfg.server_idx = (g_cfg.server_idx + 1) % 4;
if (pressed & SCE_CTRL_LEFT)  g_cfg.server_idx = (g_cfg.server_idx + 3) % 4;
} else if (g_settings_idx == 1) {
if ((pressed & SCE_CTRL_RIGHT) && g_cfg.bitrate_kbps < 15000) g_cfg.bitrate_kbps += 1000;
if ((pressed & SCE_CTRL_LEFT) && g_cfg.bitrate_kbps > 3000) g_cfg.bitrate_kbps -= 1000;
} else if (g_settings_idx == 2) {
if (pressed & SCE_CTRL_RIGHT) g_cfg.render_mode = (g_cfg.render_mode + 1) % 3;
if (pressed & SCE_CTRL_LEFT) g_cfg.render_mode = (g_cfg.render_mode + 2) % 3;
} else if (g_settings_idx == 3 && (pressed & SCE_CTRL_CROSS)) {
g_cfg.touch_rear_triggers = !g_cfg.touch_rear_triggers;
} else if (g_settings_idx == 4 && (pressed & SCE_CTRL_CROSS)) {
save_config();
g_status_msg = "Configuracoes e servidor salvos!";
}
}
}
glClearColor(0.04f, 0.06f, 0.09f, 1.0f);
glClear(GL_COLOR_BUFFER_BIT);
render_ui();
vglSwapBuffers(GL_FALSE);
}
g_gfn_pair_running = false;
cloud_engine_shutdown();
sceKernelExitProcess(0);
return 0;
}
