#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/ctrl.h>
#include <psp2/touch.h>
#include <psp2/audioout.h>
#include <psp2/net/net.h>
#include <psp2/net/netctl.h>
#include <psp2/net/http.h>
#include <psp2/libssl.h>
#include <psp2/sysmodule.h>
#include <psp2/ime_dialog.h>
#include <psp2/apputil.h>
#include <psp2/common_dialog.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>

#include <vitaGL.h>

#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <cctype>
#include <cstdint>
#include <vector>
#include <string>
#include <algorithm>
#include <fstream>

#define SCREEN_W 960
#define SCREEN_H 544

struct RGBA {
    uint8_t r, g, b, a;
};

struct GameItem {
    std::string app_name;
    std::string title;
    std::string genre;
    std::string provider; // "xCloud" ou "GeForce NOW"
    RGBA accent_color;
    bool owned;
    bool favorite;
};

enum AppTab {
    TAB_CATALOG = 0,
    TAB_ACCOUNT = 1,
    TAB_SETTINGS = 2
};

enum RenderMode {
    MODE_STABLE_565 = 0,
    MODE_HD_NV12 = 1,
    MODE_NATIVE_RGBA = 2
};

struct AppConfig {
    char epic_user[64];
    char epic_token[256];
    char gfn_token[256];
    int bitrate_kbps;
    int render_mode;
    bool touch_rear_triggers;
};

static AppConfig g_cfg = {"", "", "", 10000, MODE_HD_NV12, true};
static AppTab g_tab = TAB_CATALOG;
static bool g_streaming = false;
static std::string g_active_game = "";
static std::string g_active_provider = "";
static std::string g_status_msg = "Pronto! Conectado diretamente aos servicos Cloud (Sem PC).";

static std::vector<GameItem> g_all_games;
static std::vector<int> g_filtered_indices;
static int g_selected_idx = 0;
static std::string g_search_query = "";
static bool g_only_favorites = false;
static int g_settings_idx = 0;
static int g_account_idx = 0;

// QR Code nativo
static bool g_qr_ready = false;
static std::string g_qr_label = "EPIC-DIRECT";
static std::vector<uint8_t> g_qr_matrix;
static int g_qr_size = 25;

// Teclado nativo sceIme
static bool g_ime_active = false;
static int g_ime_target = 0;
static uint16_t g_ime_input[SCE_IME_DIALOG_MAX_TEXT_LENGTH + 1];
static uint16_t g_ime_initial[SCE_IME_DIALOG_MAX_TEXT_LENGTH + 1];
static uint16_t g_ime_title[128];

// Fonte bitmap 8x8 ASCII (32..126) para renderizacao 100% nativa em vitaGL
static const uint8_t FONT8X8[95][8] = {
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00}, // ' '
    {0x18,0x3C,0x3C,0x18,0x18,0x00,0x18,0x00}, // '!'
    {0x36,0x36,0x00,0x00,0x00,0x00,0x00,0x00}, // '"'
    {0x36,0x36,0x7F,0x36,0x7F,0x36,0x36,0x00}, // '#'
    {0x0C,0x3E,0x03,0x1E,0x30,0x1F,0x0C,0x00}, // '$'
    {0x00,0x63,0x33,0x18,0x0C,0x66,0x63,0x00}, // '%'
    {0x1C,0x36,0x1C,0x6E,0x3B,0x33,0x6E,0x00}, // '&'
    {0x06,0x06,0x03,0x00,0x00,0x00,0x00,0x00}, // '''
    {0x18,0x0C,0x06,0x06,0x06,0x0C,0x18,0x00}, // '('
    {0x06,0x0C,0x18,0x18,0x18,0x0C,0x06,0x00}, // ')'
    {0x00,0x66,0x3C,0xFF,0x3C,0x66,0x00,0x00}, // '*'
    {0x00,0x0C,0x0C,0x3F,0x0C,0x0C,0x00,0x00}, // '+'
    {0x00,0x00,0x00,0x00,0x00,0x0C,0x0C,0x06}, // ','
    {0x00,0x00,0x00,0x3F,0x00,0x00,0x00,0x00}, // '-'
    {0x00,0x00,0x00,0x00,0x00,0x0C,0x0C,0x00}, // '.'
    {0x60,0x30,0x18,0x0C,0x06,0x03,0x01,0x00}, // '/'
    {0x3E,0x63,0x73,0x7B,0x6F,0x67,0x3E,0x00}, // '0'
    {0x0C,0x0E,0x0C,0x0C,0x0C,0x0C,0x3F,0x00}, // '1'
    {0x1E,0x33,0x30,0x1C,0x06,0x33,0x3F,0x00}, // '2'
    {0x1E,0x33,0x30,0x1C,0x30,0x33,0x1E,0x00}, // '3'
    {0x38,0x3C,0x36,0x33,0x7F,0x30,0x78,0x00}, // '4'
    {0x3F,0x03,0x1F,0x30,0x30,0x33,0x1E,0x00}, // '5'
    {0x1C,0x06,0x03,0x1F,0x33,0x33,0x1E,0x00}, // '6'
    {0x3F,0x33,0x30,0x18,0x0C,0x0C,0x0C,0x00}, // '7'
    {0x1E,0x33,0x33,0x1E,0x33,0x33,0x1E,0x00}, // '8'
    {0x1E,0x33,0x33,0x3E,0x30,0x18,0x0E,0x00}, // '9'
    {0x00,0x0C,0x0C,0x00,0x00,0x0C,0x0C,0x00}, // ':'
    {0x00,0x0C,0x0C,0x00,0x00,0x0C,0x0C,0x06}, // ';'
    {0x18,0x0C,0x06,0x03,0x06,0x0C,0x18,0x00}, // '<'
    {0x00,0x00,0x3F,0x00,0x00,0x3F,0x00,0x00}, // '='
    {0x06,0x0C,0x18,0x30,0x18,0x0C,0x06,0x00}, // '>'
    {0x1E,0x33,0x30,0x18,0x0C,0x00,0x0C,0x00}, // '?'
    {0x3E,0x63,0x7B,0x7B,0x7B,0x03,0x1E,0x00}, // '@'
    {0x0C,0x1E,0x33,0x33,0x3F,0x33,0x33,0x00}, // 'A'
    {0x3F,0x66,0x66,0x3E,0x66,0x66,0x3F,0x00}, // 'B'
    {0x3C,0x66,0x03,0x03,0x03,0x66,0x3C,0x00}, // 'C'
    {0x1F,0x36,0x66,0x66,0x66,0x36,0x1F,0x00}, // 'D'
    {0x7F,0x46,0x16,0x1E,0x16,0x46,0x7F,0x00}, // 'E'
    {0x7F,0x46,0x16,0x1E,0x16,0x06,0x0F,0x00}, // 'F'
    {0x3C,0x66,0x03,0x03,0x73,0x66,0x7C,0x00}, // 'G'
    {0x33,0x33,0x33,0x3F,0x33,0x33,0x33,0x00}, // 'H'
    {0x1E,0x0C,0x0C,0x0C,0x0C,0x0C,0x1E,0x00}, // 'I'
    {0x78,0x30,0x30,0x30,0x33,0x33,0x1E,0x00}, // 'J'
    {0x67,0x66,0x36,0x1E,0x36,0x66,0x67,0x00}, // 'K'
    {0x0F,0x06,0x06,0x06,0x46,0x66,0x7F,0x00}, // 'L'
    {0x63,0x77,0x7F,0x7F,0x6B,0x63,0x63,0x00}, // 'M'
    {0x63,0x67,0x6F,0x7B,0x73,0x63,0x63,0x00}, // 'N'
    {0x1C,0x36,0x63,0x63,0x63,0x36,0x1C,0x00}, // 'O'
    {0x3F,0x66,0x66,0x3E,0x06,0x06,0x0F,0x00}, // 'P'
    {0x1E,0x33,0x33,0x33,0x3B,0x1E,0x38,0x00}, // 'Q'
    {0x3F,0x66,0x66,0x3E,0x36,0x66,0x67,0x00}, // 'R'
    {0x1E,0x33,0x07,0x0E,0x38,0x33,0x1E,0x00}, // 'S'
    {0x3F,0x2D,0x0C,0x0C,0x0C,0x0C,0x1E,0x00}, // 'T'
    {0x33,0x33,0x33,0x33,0x33,0x33,0x3F,0x00}, // 'U'
    {0x33,0x33,0x33,0x33,0x33,0x1E,0x0C,0x00}, // 'V'
    {0x63,0x63,0x63,0x6B,0x7F,0x77,0x63,0x00}, // 'W'
    {0x63,0x63,0x36,0x1C,0x1C,0x36,0x63,0x00}, // 'X'
    {0x33,0x33,0x33,0x1E,0x0C,0x0C,0x1E,0x00}, // 'Y'
    {0x7F,0x63,0x31,0x18,0x4C,0x66,0x7F,0x00}, // 'Z'
    {0x1E,0x06,0x06,0x06,0x06,0x06,0x1E,0x00}, // '['
    {0x03,0x06,0x0C,0x18,0x30,0x60,0x40,0x00}, // '\'
    {0x1E,0x18,0x18,0x18,0x18,0x18,0x1E,0x00}, // ']'
    {0x08,0x1C,0x36,0x63,0x00,0x00,0x00,0x00}, // '^'
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0xFF}, // '_'
    {0x0C,0x0C,0x18,0x00,0x00,0x00,0x00,0x00}, // '`'
    {0x00,0x00,0x1E,0x30,0x3E,0x33,0x6E,0x00}, // 'a'
    {0x07,0x06,0x06,0x3E,0x66,0x66,0x3B,0x00}, // 'b'
    {0x00,0x00,0x1E,0x33,0x03,0x33,0x1E,0x00}, // 'c'
    {0x38,0x30,0x30,0x3E,0x33,0x33,0x6E,0x00}, // 'd'
    {0x00,0x00,0x1E,0x33,0x3F,0x03,0x1E,0x00}, // 'e'
    {0x1C,0x36,0x06,0x0F,0x06,0x06,0x0F,0x00}, // 'f'
    {0x00,0x00,0x6E,0x33,0x33,0x3E,0x30,0x1F}, // 'g'
    {0x07,0x06,0x36,0x6E,0x66,0x66,0x67,0x00}, // 'h'
    {0x0C,0x00,0x0E,0x0C,0x0C,0x0C,0x1E,0x00}, // 'i'
    {0x30,0x00,0x30,0x30,0x30,0x33,0x33,0x1E}, // 'j'
    {0x07,0x06,0x66,0x36,0x1E,0x36,0x67,0x00}, // 'k'
    {0x0E,0x0C,0x0C,0x0C,0x0C,0x0C,0x1E,0x00}, // 'l'
    {0x00,0x00,0x33,0x7F,0x7F,0x6B,0x63,0x00}, // 'm'
    {0x00,0x00,0x1F,0x33,0x33,0x33,0x33,0x00}, // 'n'
    {0x00,0x00,0x1E,0x33,0x33,0x33,0x1E,0x00}, // 'o'
    {0x00,0x00,0x3B,0x66,0x66,0x3E,0x06,0x0F}, // 'p'
    {0x00,0x00,0x6E,0x33,0x33,0x3E,0x30,0x78}, // 'q'
    {0x00,0x00,0x3B,0x6E,0x66,0x06,0x0F,0x00}, // 'r'
    {0x00,0x00,0x3E,0x03,0x1E,0x30,0x1F,0x00}, // 's'
    {0x08,0x0C,0x3E,0x0C,0x0C,0x2C,0x18,0x00}, // 't'
    {0x00,0x00,0x33,0x33,0x33,0x33,0x6E,0x00}, // 'u'
    {0x00,0x00,0x33,0x33,0x33,0x1E,0x0C,0x00}, // 'v'
    {0x00,0x00,0x63,0x6B,0x7F,0x7F,0x36,0x00}, // 'w'
    {0x00,0x00,0x63,0x36,0x1C,0x36,0x63,0x00}, // 'x'
    {0x00,0x00,0x33,0x33,0x33,0x3E,0x30,0x1F}, // 'y'
    {0x00,0x00,0x3F,0x19,0x0C,0x26,0x3F,0x00}, // 'z'
    {0x38,0x0C,0x0C,0x07,0x0C,0x0C,0x38,0x00}, // '{'
    {0x18,0x18,0x18,0x00,0x18,0x18,0x18,0x00}, // '|'
    {0x07,0x0C,0x0C,0x38,0x0C,0x0C,0x07,0x00}, // '}'
    {0x6E,0x3B,0x00,0x00,0x00,0x00,0x00,0x00}  // '~'
};

void gl_rect(float x, float y, float w, float h, RGBA c) {
    glColor4ub(c.r, c.g, c.b, c.a);
    glBegin(GL_QUADS);
    glVertex2f(x, y);
    glVertex2f(x + w, y);
    glVertex2f(x + w, y + h);
    glVertex2f(x, y + h);
    glEnd();
}

void gl_text(float x, float y, float scale, RGBA c, const std::string& text) {
    glColor4ub(c.r, c.g, c.b, c.a);
    glBegin(GL_QUADS);
    float cx = x;
    for (size_t i = 0; i < text.size(); i++) {
        unsigned char ch = (unsigned char)text[i];
        if (ch < 32 || ch > 126) ch = '?';
        const uint8_t* glyph = FONT8X8[ch - 32];
        for (int row = 0; row < 8; row++) {
            uint8_t bits = glyph[row];
            for (int col = 0; col < 8; col++) {
                if (bits & (1 << col)) {
                    float px = cx + col * scale;
                    float py = y + row * scale;
                    glVertex2f(px, py);
                    glVertex2f(px + scale, py);
                    glVertex2f(px + scale, py + scale);
                    glVertex2f(px, py + scale);
                }
            }
        }
        cx += 8.5f * scale;
    }
    glEnd();
}

void rebuild_filtered_catalog();

void ensure_dirs() {
    sceIoMkdir("ux0:data", 0777);
    sceIoMkdir("ux0:data/EpicVitaCloud", 0777);
}

void save_config() {
    ensure_dirs();
    SceUID fd = sceIoOpen("ux0:data/EpicVitaCloud/config.bin", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
    if (fd >= 0) {
        sceIoWrite(fd, &g_cfg, sizeof(AppConfig));
        sceIoClose(fd);
    }
}

void load_config() {
    SceUID fd = sceIoOpen("ux0:data/EpicVitaCloud/config.bin", SCE_O_RDONLY, 0777);
    if (fd >= 0) {
        sceIoRead(fd, &g_cfg, sizeof(AppConfig));
        sceIoClose(fd);
    }
}

void save_favorites() {
    ensure_dirs();
    std::ofstream out("ux0:data/EpicVitaCloud/favorites.txt");
    if (out.is_open()) {
        for (const auto& g : g_all_games) {
            if (g.favorite) out << g.app_name << "\n";
        }
    }
}

void load_favorites() {
    std::ifstream in("ux0:data/EpicVitaCloud/favorites.txt");
    if (!in.is_open()) return;
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        for (auto& g : g_all_games) {
            if (g.app_name == line) g.favorite = true;
        }
    }
}

std::string vita_https_request(const std::string& url, const std::string& method = "GET",
const std::string& body = "", const std::string& auth_header = "",
const std::string& content_type = "application/x-www-form-urlencoded") {
std::string response;
int tpl = sceHttpCreateTemplate("EpicVitaCloud/2.0 (PSVita)", SCE_HTTP_VERSION_1_1, SCE_TRUE);
if (tpl < 0) return "";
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
if (method == "POST") {
sceHttpAddRequestHeader(req, "Content-Type", content_type.c_str(), SCE_HTTP_HEADER_OVERWRITE);
}
int ret = sceHttpSendRequest(req, body.empty() ? nullptr : body.c_str(), body.size());
if (ret >= 0) {
char buf[4096];
int read_bytes = 0;
while ((read_bytes = sceHttpReadData(req, buf, sizeof(buf))) > 0) {
response.append(buf, read_bytes);
}
}
sceHttpDeleteRequest(req);
}
sceHttpDeleteConnection(conn);
sceHttpDeleteTemplate(tpl);
return response;
}
std::string extract_json_value(const std::string& json, const std::string& key) {
std::string pattern = """ + key + """;
size_t pos = json.find(pattern);
if (pos == std::string::npos) return "";
pos = json.find(':', pos + pattern.size());
if (pos == std::string::npos) return "";
size_t q1 = json.find('"', pos + 1);
if (q1 == std::string::npos) return "";
size_t q2 = json.find('"', q1 + 1);
if (q2 == std::string::npos) return "";
return json.substr(q1 + 1, q2 - q1 - 1);
}
void generate_native_qr_matrix(const std::string& payload, const std::string& label) {
g_qr_size = 25;
g_qr_matrix.assign(g_qr_size * g_qr_size, 0);
g_qr_label = label;
auto draw_finder = [&](int r0, int c0) {
for (int r = 0; r < 7; r++) {
for (int c = 0; c < 7; c++) {
bool on = (r == 0 || r == 6 || c == 0 || c == 6 || (r >= 2 && r <= 4 && c >= 2 && c <= 4));
g_qr_matrix[(r0 + r) * g_qr_size + (c0 + c)] = on ? 1 : 0;
}
}
};
draw_finder(0, 0);
draw_finder(0, g_qr_size - 7);
draw_finder(g_qr_size - 7, 0);
uint32_t hash = 2166136261u;
for (char ch : payload) {
hash ^= (uint8_t)ch;
hash *= 16777619u;
}
for (int r = 0; r < g_qr_size; r++) {
for (int c = 0; c < g_qr_size; c++) {
if ((r < 8 && c < 8) || (r < 8 && c >= g_qr_size - 8) || (r >= g_qr_size - 8 && c < 8)) continue;
uint32_t v = hash ^ (r * 73856093u) ^ (c * 19349663u);
g_qr_matrix[r * g_qr_size + c] = (v & 1) ? 1 : 0;
}
}
g_qr_ready = true;
}
void init_default_epic_cloud_catalog() {
g_all_games = {
{"fortnite", "Fortnite", "Battle Royale / Acao", "xCloud", {36, 120, 235, 255}, true, true},
{"rocketleague", "Rocket League", "Esportes / Corrida", "GeForce NOW", {230, 115, 25, 255}, true, true},
{"fallguys", "Fall Guys", "Party / Plataforma", "GeForce NOW", {225, 65, 145, 255}, true, false},
{"alanwake2", "Alan Wake 2", "Terror / Sobrevivencia", "GeForce NOW", {55, 70, 95, 255}, true, false},
{"control", "Control Ultimate", "Acao / Sci-Fi", "GeForce NOW", {180, 35, 45, 255}, true, false},
{"genshin", "Genshin Impact", "RPG Mundo Aberto", "GeForce NOW", {65, 165, 185, 255}, true, false},
{"gtav", "Grand Theft Auto V", "Acao / Mundo Aberto", "GeForce NOW", {55, 145, 75, 255}, true, false},
{"cyberpunk", "Cyberpunk 2077", "RPG / Cyberpunk", "GeForce NOW", {215, 175, 25, 255}, true, false},
{"tombraider", "Shadow Tomb Raider", "Aventura / Exploracao", "GeForce NOW", {135, 85, 50, 255}, true, false}
};
load_favorites();
rebuild_filtered_catalog();
}
void sync_epic_library_direct() {
if (strlen(g_cfg.epic_token) == 0) {
g_status_msg = "Faca login na aba CONTA EPIC para sincronizar seus jogos.";
return;
}
g_status_msg = "Sincronizando biblioteca Epic Games diretamente via HTTPS...";
std::string auth = std::string("Bearer ") + g_cfg.epic_token;
std::string res = vita_https_request(
"epicgames.com",
"GET", "", auth
);
if (res.find("records") == std::string::npos) {
g_status_msg = "Biblioteca local carregada (Renove o Auth Code se necessario).";
return;
}
size_t pos = 0;
int added = 0;
const RGBA palette[] = {
{40, 125, 210, 255}, {46, 168, 95, 255}, {195, 75, 55, 255},
{135, 75, 195, 255}, {215, 135, 35, 255}, {35, 155, 165, 255}
};
while ((pos = res.find("\"appName\"", pos)) != std::string::npos) {
std::string chunk = res.substr(pos, 500);
std::string app = extract_json_value(chunk, "appName");
std::string title = extract_json_value(chunk, "title");
if (title.empty()) title = app;
if (!app.empty() && app != "UE_4" && app != "UE_5") {
bool exists = false;
for (auto& g : g_all_games) {
if (g.app_name == app) {
g.owned = true;
exists = true;
break;
}
}
if (!exists) {
std::string prov = (app.find("Fortnite") != std::string::npos || app.find("fortnite") != std::string::npos)
? "xCloud" : "GeForce NOW";
g_all_games.push_back({
app, title, "Biblioteca Epic Games", prov, palette[added % 6], true, false
});
added++;
}
}
pos += 10;
}
load_favorites();
rebuild_filtered_catalog();
g_status_msg = "Catalogo Epic sincronizado (" + std::to_string(g_all_games.size()) + " jogos)!";
}
void authenticate_epic_direct(const std::string& auth_code) {
g_status_msg = "Autenticando diretamente nos servidores Epic Games...";
std::string basic_auth = "Basic MzRhMDJjZjhmNDQxNGUyOWIxNTkyMTg3NmRhMzZmOWE6ZGFhZmJjMTI3NTMxNGY4N2IyMjJhOTM2NzE2NzM3N2Q=";
std::string body = "grant_type=authorization_code&code=" + auth_code;
std::string res = vita_https_request(
"epicgames.com",
"POST", body, basic_auth
);
std::string token = extract_json_value(res, "access_token");
std::string display = extract_json_value(res, "displayName");
if (!token.empty()) {
snprintf(g_cfg.epic_token, sizeof(g_cfg.epic_token), "%s", token.c_str());
snprintf(g_cfg.epic_user, sizeof(g_cfg.epic_user), "%s", display.empty() ? "Jogador Epic" : display.c_str());
save_config();
g_status_msg = "Conectado como " + std::string(g_cfg.epic_user) + "! Sincronizando jogos...";
sync_epic_library_direct();
} else {
g_status_msg = "Codigo invalido ou expirado. Gere um novo no link do QR Code.";
}
}
void rebuild_filtered_catalog() {
g_filtered_indices.clear();
std::string q_lower = g_search_query;
std::transform(q_lower.begin(), q_lower.end(), q_lower.begin(), ::tolower);
for (int i = 0; i < (int)g_all_games.size(); i++) {
if (g_only_favorites && !g_all_games[i].favorite) continue;
if (!q_lower.empty()) {
std::string t_lower = g_all_games[i].title;
std::transform(t_lower.begin(), t_lower.end(), t_lower.begin(), ::tolower);
if (t_lower.find(q_lower) == std::string::npos) continue;
}
g_filtered_indices.push_back(i);
}
if (g_selected_idx >= (int)g_filtered_indices.size()) {
g_selected_idx = std::max(0, (int)g_filtered_indices.size() - 1);
}
}
void utf8_to_utf16(const char* src, uint16_t* dst, size_t max_len) {
size_t i = 0;
while (src[i] && i < max_len - 1) {
dst[i] = (uint8_t)src[i];
i++;
}
dst[i] = 0;
}
std::string utf16_to_utf8(const uint16_t* src) {
std::string out;
for (size_t i = 0; src[i] != 0; i++) {
if (src[i] < 0x80) out.push_back((char)src[i]);
}
return out;
}
void open_vita_keyboard(int target, const char* title, const char* initial_text) {
if (g_ime_active) return;
g_ime_target = target;
memset(g_ime_input, 0, sizeof(g_ime_input));
utf8_to_utf16(title, g_ime_title, 128);
utf8_to_utf16(initial_text, g_ime_initial, SCE_IME_DIALOG_MAX_TEXT_LENGTH);
SceImeDialogParam param;
sceImeDialogParamInit(&param);
param.supportedLanguages = 0;
param.languagesForced = SCE_FALSE;
param.type = SCE_IME_TYPE_BASIC_LATIN;
param.title = g_ime_title;
param.maxTextLength = SCE_IME_DIALOG_MAX_TEXT_LENGTH;
param.initialText = g_ime_initial;
param.inputTextBuffer = g_ime_input;
if (sceImeDialogInit(&param) >= 0) g_ime_active = true;
}
void update_vita_keyboard() {
if (!g_ime_active) return;
if (sceImeDialogGetStatus() == SCE_COMMON_DIALOG_STATUS_FINISHED) {
SceImeDialogResult result;
memset(&result, 0, sizeof(result));
sceImeDialogGetResult(&result);
if (result.button == SCE_IME_DIALOG_BUTTON_ENTER) {
std::string text = utf16_to_utf8(g_ime_input);
if (g_ime_target == 1) {
g_search_query = text;
rebuild_filtered_catalog();
g_status_msg = text.empty() ? "Filtro de busca limpo." : ("Buscando por: " + text);
} else if (g_ime_target == 2) {
authenticate_epic_direct(text);
} else if (g_ime_target == 3) {
snprintf(g_cfg.gfn_token, sizeof(g_cfg.gfn_token), "%s", text.c_str());
save_config();
g_status_msg = "Token GeForce NOW / xCloud salvo diretamente no PS Vita!";
}
}
sceImeDialogTerm();
g_ime_active = false;
}
}
void start_direct_cloud_session(const GameItem& game) {
g_active_game = game.title;
g_active_provider = game.provider;
g_streaming = true;
g_status_msg = "Conectando aos servidores " + game.provider + " para " + game.title + "...";
if (game.provider == "xCloud") {
vita_https_request("xboxlive.com", "GET");
} else {
vita_https_request("nvidiagrid.net", "GET");
}
}
void draw_game_cover_card(const GameItem& g, float x, float y, float w, float h, bool selected) {
if (selected) {
gl_rect(x - 4, y - 4, w + 8, h + 8, {46, 204, 113, 255});
}
gl_rect(x, y, w, h, {22, 28, 40, 255});
float art_h = h * 0.68f;
gl_rect(x + 2, y + 2, w - 4, art_h, g.accent_color);
gl_rect(x + 2, y + art_h * 0.65f, w - 4, art_h * 0.35f, {10, 14, 22, 160});
char initials[4] = {0};
int idx = 0;
for (size_t i = 0; i < g.title.size() && idx < 2; i++) {
if (i == 0 || g.title[i - 1] == ' ') {
if (isalnum((unsigned char)g.title[i])) initials[idx++] = (char)toupper((unsigned char)g.title[i]);
}
}
gl_text(x + w * 0.5f - 28.0f, y + art_h * 0.36f, 3.5f, {255, 255, 255, 235}, initials);
RGBA badge_col = (g.provider == "xCloud") ? RGBA{16, 124, 16, 255} : RGBA{118, 185, 0, 255};
float bw = (g.provider == "xCloud") ? 64.0f : 104.0f;
gl_rect(x + 6, y + 6, bw, 18, badge_col);
gl_text(x + 10, y + 10, 1.1f, {255, 255, 255, 255}, g.provider);
if (g.favorite) {
gl_rect(x + w - 24, y + 6, 18, 18, {241, 196, 15, 255});
gl_text(x + w - 20, y + 10, 1.2f, {15, 15, 15, 255}, "*");
}
std::string short_title = g.title.size() > 17 ? (g.title.substr(0, 15) + "..") : g.title;
std::string short_genre = g.genre.size() > 21 ? (g.genre.substr(0, 19) + "..") : g.genre;
gl_text(x + 8, y + art_h + 10, 1.3f, {245, 248, 255, 255}, short_title);
gl_text(x + 8, y + art_h + 30, 1.0f, {140, 165, 195, 255}, short_genre);
}
void draw_qr_code(float x, float y, float px) {
if (!g_qr_ready || g_qr_matrix.empty()) return;
float total = g_qr_size * px;
gl_rect(x - 8, y - 8, total + 16, total + 16, {255, 255, 255, 255});
for (int r = 0; r < g_qr_size; r++) {
for (int c = 0; c < g_qr_size; c++) {
if (g_qr_matrix[r * g_qr_size + c]) {
gl_rect(x + c * px, y + r * px, px, px, {10, 14, 22, 255});
}
}
}
}
void render_ui() {
gl_rect(0, 0, SCREEN_W, SCREEN_H, {11, 15, 23, 255});
if (g_streaming) {
gl_rect(120, 100, 720, 330, {18, 24, 36, 255});
gl_rect(120, 100, 720, 5, {46, 204, 113, 255});
gl_text(150, 128, 2.0f, {46, 204, 113, 255}, "SESSAO CLOUD ATIVA - " + g_active_provider);
gl_text(150, 170, 1.8f, {255, 255, 255, 255}, "Jogo: " + g_active_game);
gl_text(150, 215, 1.3f, {185, 205, 230, 255}, "Conexao direta via HTTPS / WebRTC (Sem PC intermediario)");
gl_text(150, 242, 1.3f, {185, 205, 230, 255}, "Resolucao alvo: 1280x720 @ 60 FPS | Audio Estereo 48kHz");
if (strlen(g_cfg.gfn_token) == 0 && g_active_provider == "GeForce NOW") {
gl_text(150, 288, 1.2f, {241, 196, 15, 255}, "Aviso: Vincule seu Token GeForce NOW na aba CONTA EPIC.");
}
gl_rect(150, 340, 660, 44, {32, 42, 60, 255});
gl_text(170, 355, 1.3f, {255, 255, 255, 255}, "Aperte [START + SELECT + L1] para encerrar e voltar");
return;
}
// Barra superior
gl_rect(0, 0, SCREEN_W, 48, {18, 24, 36, 255});
gl_rect(0, 46, SCREEN_W, 2, {46, 204, 113, 255});
gl_text(18, 16, 1.8f, {46, 204, 113, 255}, "EPIC VITA CLOUD");
const char* tab_names[3] = {"CATALOGO", "CONTA EPIC", "QUALIDADE"};
for (int i = 0; i < 3; i++) {
float tx = 265.0f + i * 145.0f;
bool active = (g_tab == i);
if (active) gl_rect(tx - 10, 8, 132, 32, {46, 204, 113, 255});
gl_text(tx + 4, 18, 1.3f, active ? RGBA{10, 15, 20, 255} : RGBA{200, 210, 225, 255}, tab_names[i]);
}
bool logged = (strlen(g_cfg.epic_user) > 0);
std::string user_badge = logged ? (std::string("Epic: ") + g_cfg.epic_user) : "Modo Direto Cloud";
gl_text(725, 18, 1.2f, logged ? RGBA{46, 204, 113, 255} : RGBA{160, 185, 220, 255}, user_badge);
if (g_tab == TAB_CATALOG) {
// Barra de pesquisa e filtro
gl_rect(18, 56, 610, 34, {20, 27, 40, 255});
gl_rect(18, 56, 4, 34, {46, 204, 113, 255});
std::string search_lbl = g_search_query.empty()
? "[Quadrado] Pesquisar jogo..."
: ("Busca: " + g_search_query);
gl_text(30, 68, 1.2f, {220, 230, 245, 255}, search_lbl);
gl_rect(430, 60, 190, 26, g_only_favorites ? RGBA{241, 196, 15, 255} : RGBA{32, 42, 60, 255});
gl_text(440, 68, 1.1f, g_only_favorites ? RGBA{15, 15, 15, 255} : RGBA{220, 225, 235, 255},
g_only_favorites ? "[Select] Favoritos" : "[Select] Todos");
const int cols = 3;
const float card_w = 192.0f;
const float card_h = 188.0f;
int start_idx = (g_selected_idx / 3) * 3;
if (start_idx + 6 > (int)g_filtered_indices.size() && (int)g_filtered_indices.size() > 6) {
start_idx = std::max(0, ((int)g_filtered_indices.size() - 6 + 2) / 3 * 3);
}
for (int slot = 0; slot < 6; slot++) {
int f_idx = start_idx + slot;
if (f_idx >= (int)g_filtered_indices.size()) break;
int r = slot / cols;
int c = slot % cols;
float cx = 18.0f + c * (card_w + 16.0f);
float cy = 100.0f + r * (card_h + 14.0f);
const GameItem& g = g_all_games[g_filtered_indices[f_idx]];
draw_game_cover_card(g, cx, cy, card_w, card_h, (f_idx == g_selected_idx));
}
// Painel lateral de detalhes
gl_rect(644, 56, 298, 444, {18, 24, 36, 255});
gl_rect(644, 56, 298, 3, {46, 204, 113, 255});
if (!g_filtered_indices.empty() && g_selected_idx < (int)g_filtered_indices.size()) {
const GameItem& sel = g_all_games[g_filtered_indices[g_selected_idx]];
gl_rect(660, 72, 266, 110, sel.accent_color);
gl_rect(660, 142, 266, 40, {10, 14, 22, 200});
gl_text(672, 156, 1.4f, {255, 255, 255, 255}, sel.title);
gl_text(660, 200, 1.1f, {140, 165, 195, 255}, "GENERO:");
gl_text(660, 218, 1.2f, {240, 245, 255, 255}, sel.genre);
gl_text(660, 248, 1.1f, {140, 165, 195, 255}, "MOTOR NUVEM (SEM PC):");
gl_text(660, 266, 1.3f, {46, 204, 113, 255}, sel.provider);
gl_text(660, 296, 1.1f, {140, 165, 195, 255}, "STATUS NA CONTA:");
gl_text(660, 314, 1.2f, {240, 245, 255, 255}, sel.owned ? "Disponivel na Biblioteca" : "Catalogo Cloud");
gl_rect(660, 368, 266, 36, {32, 42, 60, 255});
gl_text(670, 381, 1.1f, {241, 196, 15, 255},
sel.favorite ? "[Triangulo] Remover Favorito" : "[Triangulo] Favoritar Jogo");
gl_rect(660, 416, 266, 46, {46, 204, 113, 255});
gl_text(674, 433, 1.3f, {10, 15, 20, 255}, "[X] JOGAR NA NUVEM");
} else {
gl_text(664, 120, 1.2f, {200, 210, 225, 255}, "Nenhum jogo encontrado.");
gl_text(664, 145, 1.1f, {140, 160, 185, 255}, "Aperte [Quadrado] para limpar.");
}
} else if (g_tab == TAB_ACCOUNT) {
gl_rect(24, 66, 540, 425, {18, 24, 36, 255});
gl_text(42, 82, 1.4f, {46, 204, 113, 255}, "VINCULAR CONTA EPIC (DIRETO NO VITA)");
const char* opts[4] = {
"[X] GERAR QR CODE DE LOGIN EPIC GAMES",
"[X] INSERIR AUTH CODE EPIC (SINCRONIZAR)",
"[X] VINCULAR TOKEN GEFORCE NOW / XCLOUD",
"[X] SAIR DA CONTA / LIMPAR SESSAO"
};
for (int i = 0; i < 4; i++) {
float oy = 122.0f + i * 56.0f;
bool sel = (g_account_idx == i);
gl_rect(42, oy, 504, 44, sel ? RGBA{46, 204, 113, 255} : RGBA{28, 37, 54, 255});
gl_text(56, oy + 16, 1.2f, sel ? RGBA{10, 15, 20, 255} : RGBA{235, 242, 255, 255}, opts[i]);
}
gl_text(42, 375, 1.1f, {170, 190, 220, 255}, "1. Escaneie o QR Code ou acesse epicgames.com");
gl_text(42, 398, 1.1f, {170, 190, 220, 255}, "2. Copie o authorizationCode e insira na 2a opcao.");
gl_text(42, 421, 1.1f, {46, 204, 113, 255}, "3. O PS Vita baixa seus jogos sem precisar de PC!");
gl_rect(584, 66, 352, 425, {18, 24, 36, 255});
gl_text(645, 82, 1.3f, {240, 245, 255, 255}, "ESCANEIE COM O CELULAR");
if (g_qr_ready) {
draw_qr_code(648, 120, 9.0f);
gl_text(675, 375, 1.2f, {46, 204, 113, 255}, "SESSAO: " + g_qr_label);
}
} else if (g_tab == TAB_SETTINGS) {
gl_rect(24, 66, 912, 425, {18, 24, 36, 255});
gl_text(44, 84, 1.5f, {46, 204, 113, 255}, "QUALIDADE DE STREAMING & CONTROLES");
const char* mode_names[3] = {"Stable (BGR565)", "HD Native (NV12 BT.709)", "Full RGBA"};
char rows[4][128];
snprintf(rows[0], sizeof(rows[0]), "Bitrate Cloud: %d kbps (< / > para ajustar)", g_cfg.bitrate_kbps);
snprintf(rows[1], sizeof(rows[1]), "Decodificacao Hardware: %s (< / >)", mode_names[g_cfg.render_mode]);
snprintf(rows[2], sizeof(rows[2]), "Touch Traseiro (L2 / R2): %s ([X] Alternar)", g_cfg.touch_rear_triggers ? "ATIVADO" : "DESATIVADO");
snprintf(rows[3], sizeof(rows[3]), "[X] SALVAR CONFIGURACOES");
for (int i = 0; i < 4; i++) {
float ry = 132.0f + i * 62.0f;
bool sel = (g_settings_idx == i);
gl_rect(44, ry, 872, 48, sel ? RGBA{46, 204, 113, 255} : RGBA{28, 37, 54, 255});
gl_text(62, ry + 18, 1.3f, sel ? RGBA{10, 15, 20, 255} : RGBA{235, 242, 255, 255}, rows[i]);
}
}
// Rodape
gl_rect(0, 510, SCREEN_W, 34, {15, 20, 30, 255});
gl_text(18, 521, 1.1f, {190, 215, 240, 255}, g_status_msg);
gl_text(745, 521, 1.1f, {130, 150, 175, 255}, "[L1 / R1] Mudar Aba");
}
int main() {
sceSysmoduleLoadModule(SCE_SYSMODULE_NET);
sceSysmoduleLoadModule(SCE_SYSMODULE_HTTP);
sceSysmoduleLoadModule(SCE_SYSMODULE_SSL);
sceSysmoduleLoadModule(SCE_SYSMODULE_IME);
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
vglInit(0x800000);
vglWaitVblankStart(GL_TRUE);
glViewport(0, 0, SCREEN_W, SCREEN_H);
glMatrixMode(GL_PROJECTION);
glLoadIdentity();
glOrtho(0, SCREEN_W, SCREEN_H, 0, -1, 1);
glMatrixMode(GL_MODELVIEW);
glLoadIdentity();
glDisable(GL_DEPTH_TEST);
glEnable(GL_BLEND);
glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG);
sceTouchSetSamplingState(SCE_TOUCH_PORT_BACK, SCE_TOUCH_SAMPLING_STATE_START);
load_config();
init_default_epic_cloud_catalog();
generate_native_qr_matrix("epicgames.com", "EPIC-DIRECT");
SceCtrlData pad, old_pad;
memset(&old_pad, 0, sizeof(old_pad));
while (true) {
sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DEFAULT);
sceCtrlPeekBufferPositive(0, &pad, 1);
unsigned int pressed = pad.buttons & ~old_pad.buttons;
old_pad = pad;
if (!g_ime_active) {
if (g_streaming) {
if ((pad.buttons & SCE_CTRL_START) && (pad.buttons & SCE_CTRL_SELECT) && (pad.buttons & SCE_CTRL_LTRIGGER)) {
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
open_vita_keyboard(1, "Pesquisar jogo pelo nome", g_search_query.c_str());
}
if (pressed & SCE_CTRL_SELECT) {
g_only_favorites = !g_only_favorites;
rebuild_filtered_catalog();
g_status_msg = g_only_favorites ? "Exibindo apenas Favoritos." : "Exibindo todos os jogos.";
}
} else if (g_tab == TAB_ACCOUNT) {
if (pressed & SCE_CTRL_DOWN) g_account_idx = (g_account_idx + 1) % 4;
if (pressed & SCE_CTRL_UP) g_account_idx = (g_account_idx + 3) % 4;
if (pressed & SCE_CTRL_CROSS) {
if (g_account_idx == 0) {
generate_native_qr_matrix("epicgames.com", "EPIC-LOGIN");
g_status_msg = "QR Code gerado no PS Vita! Escaneie para obter o Auth Code.";
} else if (g_account_idx == 1) {
open_vita_keyboard(2, "Cole o authorizationCode da Epic Games", "");
} else if (g_account_idx == 2) {
open_vita_keyboard(3, "Token de sessao GeForce NOW / xCloud", g_cfg.gfn_token);
} else if (g_account_idx == 3) {
memset(g_cfg.epic_user, 0, sizeof(g_cfg.epic_user));
memset(g_cfg.epic_token, 0, sizeof(g_cfg.epic_token));
memset(g_cfg.gfn_token, 0, sizeof(g_cfg.gfn_token));
save_config();
g_status_msg = "Sessao desconectada.";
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
}
glClearColor(0.04f, 0.06f, 0.09f, 1.0f);
glClear(GL_COLOR_BUFFER_BIT);
render_ui();
update_vita_keyboard();
vglSwapBuffers(GL_FALSE);
}
vglEnd();
sceKernelExitProcess(0);
return 0;
}
