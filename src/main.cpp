#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/ctrl.h>
#include <psp2/touch.h>
#include <psp2/net/net.h>
#include <psp2/net/netctl.h>
#include <psp2/net/http.h>
#include <psp2/libssl.h>
#include <psp2/sysmodule.h>
#include <psp2/apputil.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>

#include <vitaGL.h>
#include "cloud_engine.hpp"

#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <cctype>
#include <vector>
#include <string>
#include <algorithm>
#include <fstream>
#include <atomic>

#define SCREEN_W 960
#define SCREEN_H 544

struct Color4 {
uint8_t r, g, b, a;
};

struct GameItem {
std::string app_name;
std::string title;
std::string genre;
std::string provider;
Color4 accent;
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
char epic_token[512];
char gfn_user[64];
char gfn_token[512];
int bitrate_kbps;
int render_mode;
bool touch_rear_triggers;
};

static AppConfig g_cfg = {"", "", "", "", 10000, MODE_HD_NV12, true};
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

// Pareamento GeForce NOW em thread assincrona (nunca trava a tela)
static GfnDeviceLogin g_gfn_login = {false, "", "", "", ""};
static std::atomic<bool> g_gfn_starting(false);
static int g_gfn_poll_timer = 0;

// QR Code ISO/IEC 18004 real (Versao 6 - 41x41, Byte Mode, ECC-L)
static bool g_qr_ready = false;
static std::string g_qr_label = "EPIC-LOGIN";
static std::string g_qr_url_hint = "";
static std::vector<uint8_t> g_qr_matrix;
static int g_qr_size = 41;

// Teclado Virtual Nativo em vitaGL (Zero travamento)
static bool g_vkb_active = false;
static int g_vkb_target = 0; // 1 = busca, 2 = epic auth code, 3 = gfn token
static std::string g_vkb_title = "";
static std::string g_vkb_buffer = "";
static int g_vkb_row = 0;
static int g_vkb_col = 0;
static bool g_vkb_shift = false;

static const char* VKB_ROWS_LOWER[4] = {
"1234567890-=",
"qwertyuiop[]",
"asdfghjkl;'.",
"zxcvbnm,/_:@"
};

static const char* VKB_ROWS_UPPER[4] = {
"!@#$`%^&*()_+",
"QWERTYUIOP{}",
"ASDFGHJKL:">",
"ZXCVBNM<?~?="
};

// Fonte bitmap 5x7 nativa para vitaGL
static const uint8_t FONT5X7[][5] = {
{0x00,0x00,0x00,0x00,0x00}, // ' ' (32)
{0x00,0x00,0x5F,0x00,0x00}, // '!'
{0x00,0x07,0x00,0x07,0x00}, // '"'
{0x14,0x7F,0x14,0x7F,0x14}, // '#'
{0x24,0x2A,0x7F,0x2A,0x12}, // '`$'
{0x23,0x13,0x08,0x64,0x62}, // '%'
{0x36,0x49,0x55,0x22,0x50}, // '&'
{0x00,0x05,0x03,0x00,0x00}, // '''
{0x00,0x1C,0x22,0x41,0x00}, // '('
{0x00,0x41,0x22,0x1C,0x00}, // ')'
{0x14,0x08,0x3E,0x08,0x14}, // '*'
{0x08,0x08,0x3E,0x08,0x08}, // '+'
{0x00,0x50,0x30,0x00,0x00}, // ','
{0x08,0x08,0x08,0x08,0x08}, // '-'
{0x00,0x60,0x60,0x00,0x00}, // '.'
{0x20,0x10,0x08,0x04,0x02}, // '/'
{0x3E,0x51,0x49,0x45,0x3E}, // '0'
{0x00,0x42,0x7F,0x40,0x00}, // '1'
{0x42,0x61,0x51,0x49,0x46}, // '2'
{0x21,0x41,0x45,0x4B,0x31}, // '3'
{0x18,0x14,0x12,0x7F,0x10}, // '4'
{0x27,0x45,0x45,0x45,0x39}, // '5'
{0x3C,0x4A,0x49,0x49,0x30}, // '6'
{0x01,0x71,0x09,0x05,0x03}, // '7'
{0x36,0x49,0x49,0x49,0x36}, // '8'
{0x06,0x49,0x49,0x29,0x1E}, // '9'
{0x00,0x36,0x36,0x00,0x00}, // ':'
{0x00,0x56,0x36,0x00,0x00}, // ';'
{0x08,0x14,0x22,0x41,0x00}, // '<'
{0x14,0x14,0x14,0x14,0x14}, // '='
{0x00,0x41,0x22,0x14,0x08}, // '>'
{0x02,0x01,0x51,0x09,0x06}, // '?'
{0x32,0x49,0x79,0x41,0x3E}, // '@'
{0x7E,0x11,0x11,0x11,0x7E}, // 'A'
{0x7F,0x49,0x49,0x49,0x36}, // 'B'
{0x3E,0x41,0x41,0x41,0x22}, // 'C'
{0x7F,0x41,0x41,0x22,0x1C}, // 'D'
{0x7F,0x49,0x49,0x49,0x41}, // 'E'
{0x7F,0x09,0x09,0x09,0x01}, // 'F'
{0x3E,0x41,0x49,0x49,0x7A}, // 'G'
{0x7F,0x08,0x08,0x08,0x7F}, // 'H'
{0x00,0x41,0x7F,0x41,0x00}, // 'I'
{0x20,0x40,0x41,0x3F,0x01}, // 'J'
{0x7F,0x08,0x14,0x22,0x41}, // 'K'
{0x7F,0x40,0x40,0x40,0x40}, // 'L'
{0x7F,0x02,0x0C,0x02,0x7F}, // 'M'
{0x7F,0x04,0x08,0x10,0x7F}, // 'N'
{0x3E,0x41,0x41,0x41,0x3E}, // 'O'
{0x7F,0x09,0x09,0x09,0x06}, // 'P'
{0x3E,0x41,0x51,0x21,0x5E}, // 'Q'
{0x7F,0x09,0x19,0x29,0x46}, // 'R'
{0x46,0x49,0x49,0x49,0x31}, // 'S'
{0x01,0x01,0x7F,0x01,0x01}, // 'T'
{0x3F,0x40,0x40,0x40,0x3F}, // 'U'
{0x1F,0x20,0x40,0x20,0x1F}, // 'V'
{0x3F,0x40,0x38,0x40,0x3F}, // 'W'
{0x63,0x14,0x08,0x14,0x63}, // 'X'
{0x07,0x08,0x70,0x08,0x07}, // 'Y'
{0x61,0x51,0x49,0x45,0x43}, // 'Z'
{0x00,0x7F,0x41,0x41,0x00}, // '['
{0x02,0x04,0x08,0x10,0x20}, // ''
{0x00,0x41,0x41,0x7F,0x00}, // ']'
{0x04,0x02,0x01,0x02,0x04}, // '^'
{0x40,0x40,0x40,0x40,0x40}, // '_'
};

void gl_fill_rect(float x, float y, float w, float h, Color4 c) {
glColor4ub(c.r, c.g, c.b, c.a);
glBegin(GL_QUADS);
glVertex2f(x, y);
glVertex2f(x + w, y);
glVertex2f(x + w, y + h);
glVertex2f(x, y + h);
glEnd();
}

void gl_draw_text(float x, float y, float scale, Color4 c, const std::string& text) {
glColor4ub(c.r, c.g, c.b, c.a);
float cur_x = x;
glBegin(GL_QUADS);
for (size_t i = 0; i < text.size(); i++) {
char ch = text[i];
if (ch >= 'a' && ch <= 'z') ch = ch - 'a' + 'A';
if (ch < 32 || ch > 95) ch = '?';
int idx = ch - 32;
for (int col = 0; col < 5; col++) {
uint8_t bits = FONT5X7[idx][col];
for (int row = 0; row < 7; row++) {
if (bits & (1 << row)) {
float px = cur_x + col * scale;
float py = y + row * scale;
glVertex2f(px, py);
glVertex2f(px + scale, py);
glVertex2f(px + scale, py + scale);
glVertex2f(px, py + scale);
}
}
}
cur_x += 6.0f * scale;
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

L
const uint8_t iso_gen15[15] = {
8, 183, 61, 91, 202, 37, 51, 58, 58, 237, 140, 124, 5, 99, 105
};
auto calc_rs = [&](const uint8_t* data, int len, uint8_t* rem) {
memset(rem, 0, 15);
for (int i = 0; i < len; i++) {
uint8_t factor = data[i] ^ rem[0];
memmove(rem, rem + 1, 14);
rem[14] = 0;
for (int j = 0; j < 15; j++) rem[j] ^= qr_gf_mul(iso_gen15[j], factor);
}
};
uint8_t ecc1[15], ecc2[15];
calc_rs(&dcw[0], 68, ecc1);
calc_rs(&dcw[68], 68, ecc2);
std::vector<uint8_t> all_cw;
for (int i = 0; i < 68; i++) {
all_cw.push_back(dcw[i]);
all_cw.push_back(dcw[68 + i]);
}
for (int i = 0; i < 15; i++) {
all_cw.push_back(ecc1[i]);
all_cw.push_back(ecc2[i]);
}
size_t i_bit = 0;
size_t total_bits = all_cw.size() * 8;
for (int right = sz - 1; right >= 1; right -= 2) {
if (right == 6) right = 5;
for (int vert = 0; vert < sz; vert++) {
for (int j = 0; j < 2; j++) {
int x = right - j;
bool upward = ((right + 1) & 2) == 0;
int y = upward ? (sz - 1 - vert) : vert;
if (!is_func[y * sz + x] && i_bit < total_bits) {
bool dark = ((all_cw[i_bit >> 3] >> (7 - (i_bit & 7))) & 1) != 0;
if (((x + y) % 2) == 0) dark = !dark;
g_qr_matrix[y * sz + x] = dark ? 1 : 0;
i_bit++;
}
}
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
{"control", "Control Ultimate", "Acao / Ficcao", "GeForce NOW", {180, 35, 45, 255}, true, false},
{"genshin", "Genshin Impact", "RPG Mundo Aberto", "GeForce NOW", {65, 165, 185, 255}, true, false},
{"gtav", "Grand Theft Auto V", "Acao / Mundo Aberto", "GeForce NOW", {55, 145, 75, 255}, true, false},
{"cyberpunk", "Cyberpunk 2077", "RPG / Cyberpunk", "GeForce NOW", {215, 185, 25, 255}, true, false},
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
const Color4 palette[] = {
{40, 125, 210, 255}, {46, 168, 95, 255}, {195, 75, 55, 255},
{135, 75, 195, 255}, {215, 135, 35, 255}, {35, 155, 165, 255}
};
while ((pos = res.find(R"("appName")", pos)) != std::string::npos) {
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
std::string clean_code;
for (char ch : auth_code) {
if (isalnum((unsigned char)ch)) clean_code.push_back(ch);
}
if (clean_code.empty()) {
g_status_msg = "Digite o codigo authorizationCode antes de confirmar.";
return;
}
g_status_msg = "Autenticando diretamente nos servidores Epic Games...";
std::string basic_auth = "Basic MzRhMDJjZjhmNDQxNGUyOWIxNTkyMTg3NmRhMzZmOWE6ZGFhZmJjMTI3NTMxNGY4N2IyMjJhOTM2NzE2NzM3N2Q=";
std::string body = "grant_type=authorization_code&code=" + clean_code;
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
g_status_msg = "Codigo invalido ou expirado. Escaneie o QR Code para gerar um novo.";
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
//
// =========================================================================
// THREAD DE PAREAMENTO GEFORCE NOW (NUNCA TRAVA A INTERFACE!)
// =========================================================================
static int gfn_pair_worker(SceSize args, void* argp) {
GfnDeviceLogin tmp;
bool ok = cloud_gfn_start_device_login(tmp);
g_gfn_login = tmp;
if (ok) {
g_status_msg = "Digite o codigo " + tmp.user_code + " em nvidia.com no celular!";
std::string link_url = "nvidia.com" + tmp.user_code;
generate_real_qr_matrix(link_url, "GFN-LINK", "ESCANEIE PARA ATIVAR O GFN");
} else {
g_status_msg = "Escaneie o QR Code ao lado para abrir nvidia.com no celular.";
}
g_gfn_starting = false;
return sceKernelExitDeleteThread(0);
}
void trigger_gfn_pairing_async() {
if (g_gfn_starting) return;
g_gfn_starting = true;
g_status_msg = "Conectando aos servidores NVIDIA GeForce NOW...";
generate_real_qr_matrix("nvidia.com", "GFN-LINK", "nvidia.com");
SceUID th = sceKernelCreateThread("GfnPairWorker", gfn_pair_worker, 0x10000100, 0x10000, 0, 0, nullptr);
if (th >= 0) sceKernelStartThread(th, 0, nullptr);
else g_gfn_starting = false;
}
void start_direct_cloud_session(const GameItem& game) {
g_active_game = game.title;
g_active_provider = game.provider;
g_streaming = true;
g_status_msg = "Iniciando sessao real na nuvem para " + game.title + "...";
cloud_session_start(
game.provider,
game.app_name,
game.title,
g_cfg.epic_token,
g_cfg.gfn_token,
g_cfg.bitrate_kbps
);
}
: ("BUSCA: " + g_search_query);
gl_draw_text(30, 67, 1.5f, {220, 230, 245, 255}, search_lbl);
gl_fill_rect(438, 60, 182, 26, g_only_favorites ? Color4{241, 196, 15, 255} : Color4{32, 42, 60, 255});
gl_draw_text(448, 67, 1.4f, g_only_favorites ? Color4{15, 15, 15, 255} : Color4{220, 225, 235, 255},
g_only_favorites ? "[SELECT] FAVORITOS" : "[SELECT] TODOS");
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
gl_fill_rect(644, 56, 298, 444, {18, 24, 36, 255});
gl_fill_rect(644, 56, 298, 3, {46, 204, 113, 255});
if (!g_filtered_indices.empty() && g_selected_idx < (int)g_filtered_indices.size()) {
const GameItem& sel = g_all_games[g_filtered_indices[g_selected_idx]];
gl_fill_rect(660, 72, 266, 110, sel.accent);
gl_fill_rect(660, 140, 266, 42, {10, 14, 22, 200});
std::string det_title = sel.title.size() > 19 ? (sel.title.substr(0, 17) + "..") : sel.title;
gl_draw_text(670, 154, 1.8f, {255, 255, 255, 255}, det_title);
gl_draw_text(660, 198, 1.4f, {140, 165, 195, 255}, "GENERO:");
gl_draw_text(660, 216, 1.5f, {240, 245, 255, 255}, sel.genre);
gl_draw_text(660, 248, 1.4f, {140, 165, 195, 255}, "MOTOR NUVEM (SEM PC):");
gl_draw_text(660, 266, 1.6f, {46, 204, 113, 255}, sel.provider);
gl_draw_text(660, 298, 1.4f, {140, 165, 195, 255}, "STATUS GEFORCE NOW:");
gl_draw_text(660, 316, 1.4f, logged_gfn ? Color4{46, 204, 113, 255} : Color4{241, 196, 15, 255},
logged_gfn ? "CONTA VINCULADA" : "VINCULAR EM CONTA EPIC");
gl_fill_rect(660, 368, 266, 36, {32, 42, 60, 255});
gl_draw_text(670, 380, 1.4f, {241, 196, 15, 255},
sel.favorite ? "[TRIANGULO] REMOVER FAV" : "[TRIANGULO] FAVORITAR");
gl_fill_rect(660, 416, 266, 46, {46, 204, 113, 255});
gl_draw_text(672, 433, 1.6f, {10, 15, 20, 255}, "[X] JOGAR NA NUVEM");
} else {
gl_draw_text(664, 120, 1.6f, {200, 210, 225, 255}, "NENHUM JOGO ENCONTRADO.");
gl_draw_text(664, 148, 1.4f, {140, 160, 185, 255}, "[QUADRADO] LIMPAR BUSCA.");
}
} else if (g_tab == TAB_ACCOUNT) {
gl_fill_rect(24, 66, 540, 425, {18, 24, 36, 255});
gl_draw_text(42, 82, 1.7f, {46, 204, 113, 255}, "VINCULAR CONTA EPIC & GEFORCE NOW");
const char* opts[5] = {
"[X] 1. GERAR QR CODE EPIC GAMES (SINCRONIZAR JOGOS)",
"[X] 2. INSERIR AUTH CODE EPIC GAMES",
"[X] 3. PAREAR GEFORCE NOW (CODIGO TV NO CELULAR)",
"[X] 4. INSERIR TOKEN MANUAL GFN / XCLOUD",
"[X] 5. DESCONECTAR CONTAS"
};
for (int i = 0; i < 5; i++) {
float oy = 116.0f + i * 48.0f;
bool sel = (g_account_idx == i);
gl_fill_rect(42, oy, 504, 38, sel ? Color4{46, 204, 113, 255} : Color4{28, 37, 54, 255});
gl_draw_text(54, oy + 13, 1.4f, sel ? Color4{10, 15, 20, 255} : Color4{235, 242, 255, 255}, opts[i]);
}
if (g_gfn_login.active) {
gl_fill_rect(42, 365, 504, 112, {24, 38, 52, 255});
gl_draw_text(54, 378, 1.5f, {241, 196, 15, 255}, "ACESSE NO CELULAR: nvidia.com");
gl_draw_text(54, 405, 2.6f, {46, 204, 113, 255}, "CODIGO: " + g_gfn_login.user_code);
gl_draw_text(54, 445, 1.3f, {200, 215, 235, 255}, "AGUARDANDO CONFIRMACAO AUTOMATICA NO VITA...");
} else {
gl_draw_text(42, 375, 1.3f, {170, 190, 220, 255}, "PASSO A: ESCANEIE O QR CODE AO LADO PARA ABRIR A EPIC.");
gl_draw_text(42, 398, 1.3f, {170, 190, 220, 255}, "PASSO B: COPIE O AUTHORIZATIONCODE E USE A OPCAO 2.");
gl_draw_text(42, 421, 1.3f, {46, 204, 113, 255}, "PASSO C: USE OPCAO 3 OU 4 PARA VINCULAR GEFORCE NOW.");
}
gl_fill_rect(584, 66, 352, 425, {18, 24, 36, 255});
gl_draw_text(632, 82, 1.6f, {240, 245, 255, 255}, "ESCANEIE COM O CELULAR");
if (g_qr_ready) {
draw_qr_code(657, 122, 5.0f);
gl_draw_text(612, 364, 1.3f, {46, 204, 113, 255}, g_qr_url_hint);
gl_draw_text(648, 390, 1.3f, {180, 200, 225, 255}, "SESSAO: " + g_qr_label);
}
} else if (g_tab == TAB_SETTINGS) {
gl_fill_rect(24, 66, 912, 425, {18, 24, 36, 255});
gl_draw_text(44, 84, 1.8f, {46, 204, 113, 255}, "QUALIDADE DE STREAMING & CONTROLES");
const char* mode_names[3] = {"STABLE (BGR565)", "HD NATIVE (NV12 BT.709)", "FULL RGBA"};
char rows[4][128];
snprintf(rows[0], sizeof(rows[0]), "BITRATE CLOUD: %d KBPS (< / > PARA AJUSTAR)", g_cfg.bitrate_kbps);
snprintf(rows[1], sizeof(rows[1]), "DECODIFICACAO HARDWARE: %s (< / >)", mode_names[g_cfg.render_mode]);
snprintf(rows[2], sizeof(rows[2]), "TOUCH TRASEIRO (L2 / R2): %s ([X] ALTERNAR)", g_cfg.touch_rear_triggers ? "ATIVADO" : "DESATIVADO");
snprintf(rows[3], sizeof(rows[3]), "[X] SALVAR CONFIGURACOES");
g_selected_idx -= 3;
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
cloud_engine_shutdown();
sceKernelExitProcess(0);
return 0;
}
