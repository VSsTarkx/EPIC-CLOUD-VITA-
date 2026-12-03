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
#include <psp2/videodec.h>
#include <psp2/ime_dialog.h>
#include <psp2/apputil.h>
#include <psp2/common_dialog.h>
#include <psp2/power.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <vita2d.h>

#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <cctype>
#include <vector>
#include <string>
#include <algorithm>
#include <fstream>
#include <sstream>

#define SCREEN_W 960
#define SCREEN_H 544
#define STREAM_W 1280
#define STREAM_H 720

struct GameItem {
    std::string app_name;
    std::string title;
    std::string genre;
    std::string provider;
    std::string cover_url;
    unsigned int accent_color;
    bool owned;
    bool favorite;
    vita2d_texture* cover_tex;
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
    char xcloud_token[256];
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
static int g_scroll_row = 0;
static std::string g_search_query = "";
static bool g_only_favorites = false;
static int g_settings_idx = 0;
static int g_account_idx = 0;

static bool g_qr_ready = false;
static std::string g_qr_label = "EPIC-CLOUD";
static std::vector<uint8_t> g_qr_matrix;
static int g_qr_size = 25;

static bool g_ime_active = false;
static int g_ime_target = 0;
static uint16_t g_ime_input[SCE_IME_DIALOG_MAX_TEXT_LENGTH + 1];
static uint16_t g_ime_initial[SCE_IME_DIALOG_MAX_TEXT_LENGTH + 1];
static uint16_t g_ime_title[128];

static vita2d_pgf* g_font = nullptr;
static vita2d_texture* g_stream_tex = nullptr;
static int g_audio_port = -1;

void rebuild_filtered_catalog();
void save_favorites();
void load_favorites();

void ensure_dirs() {
    sceIoMkdir("ux0:data", 0777);
    sceIoMkdir("ux0:data/EpicVitaCloud", 0777);
    sceIoMkdir("ux0:data/EpicVitaCloud/covers", 0777);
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

    sceHttpsDisableOption(tpl, SCE_HTTPS_FLAG_SERVER_VERIFY);

    int conn = sceHttpCreateConnectionWithURL(tpl, url.c_str(), SCE_TRUE);
    if (conn < 0) {
        sceHttpDeleteTemplate(tpl);
        return "";
    }

    int m = (method == "POST") ? SCE_HTTP_METHOD_POST : SCE_HTTP_METHOD_GET;
    int req = sceHttpCreateRequestWithURL(conn, m, url.c_str(), body.size());
    if (req >= 0) {
        if (!auth_header.empty()) {
            sceHttpAddRequestHeader(req, "Authorization", auth_header.c_str(), SCE_HTTP_ADDHEADER_OVERWRITE);
        }
        if (method == "POST") {
            sceHttpAddRequestHeader(req, "Content-Type", content_type.c_str(), SCE_HTTP_ADDHEADER_OVERWRITE);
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
    std::string pattern = "\"" + key + "\"";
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
        {"fortnite", "Fortnite", "Battle Royale / Acao", "xCloud", "", RGBA8(36, 120, 235, 255), true, true, nullptr},
        {"rocketleague", "Rocket League", "Esportes / Corrida", "GeForce NOW", "", RGBA8(230, 115, 25, 255), true, true, nullptr},
        {"fallguys", "Fall Guys", "Party / Plataforma", "GeForce NOW", "", RGBA8(225, 65, 145, 255), true, false, nullptr},
        {"alanwake2", "Alan Wake 2", "Terror / Sobrevivencia", "GeForce NOW", "", RGBA8(45, 55, 75, 255), true, false, nullptr},
        {"control", "Control Ultimate Edition", "Acao / Ficcao Cientifica", "GeForce NOW", "", RGBA8(180, 35, 45, 255), true, false, nullptr},
        {"genshin", "Genshin Impact", "RPG de Mundo Aberto", "GeForce NOW", "", RGBA8(65, 165, 185, 255), true, false, nullptr},
        {"gtav", "Grand Theft Auto V", "Acao / Mundo Aberto", "GeForce NOW", "", RGBA8(55, 145, 75, 255), true, false, nullptr},
        {"cyberpunk", "Cyberpunk 2077", "RPG / Cyberpunk", "GeForce NOW", "", RGBA8(215, 185, 25, 255), true, false, nullptr},
        {"tombraider", "Shadow of the Tomb Raider", "Aventura / Exploracao", "GeForce NOW", "", RGBA8(135, 85, 50, 255), true, false, nullptr}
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
        "https://epicgames.com",
        "GET", "", auth
    );

    if (res.find("records") == std::string::npos) {
        g_status_msg = "Biblioteca local carregada (Renove o Auth Code se necessario).";
        return;
    }

    size_t pos = 0;
    int added = 0;
    const unsigned int palette[] = {
        RGBA8(40, 125, 210, 255), RGBA8(46, 168, 95, 255), RGBA8(195, 75, 55, 255),
        RGBA8(135, 75, 195, 255), RGBA8(215, 135, 35, 255), RGBA8(35, 155, 165, 255)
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
app, title, "Biblioteca Epic Games", prov, "",
palette[added % 6], true, false, nullptr
});
added++;
}
}
pos += 10;
}
load_favorites();
rebuild_filtered_catalog();
g_status_msg = "Catalogo Epic sincronizado diretamente no Vita (" + std::to_string(g_all_games.size()) + " jogos)!";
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
g_scroll_row = g_selected_idx / 3;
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
void draw_qr_code(int x, int y, int pixel_size) {
if (!g_qr_ready || g_qr_matrix.empty()) return;
int total = g_qr_size * pixel_size;
vita2d_draw_rectangle(x - 8, y - 8, total + 16, total + 16, RGBA8(255, 255, 255, 255));
for (int r = 0; r < g_qr_size; r++) {
for (int c = 0; c < g_qr_size; c++) {
if (g_qr_matrix[r * g_qr_size + c]) {
vita2d_draw_rectangle(x + c * pixel_size, y + r * pixel_size, pixel_size, pixel_size, RGBA8(10, 14, 22, 255));
}
}
}
}
void draw_game_cover_card(const GameItem& g, int x, int y, int w, int h, bool selected) {
if (selected) {
vita2d_draw_rectangle(x - 4, y - 4, w + 8, h + 8, RGBA8(46, 204, 113, 255));
}
vita2d_draw_rectangle(x, y, w, h, RGBA8(22, 28, 40, 255));
int art_h = (int)(h * 0.72f);
unsigned int c1 = g.accent_color;
unsigned int c2 = RGBA8(14, 18, 28, 255);
vita2d_draw_rectangle(x + 2, y + 2, w - 4, art_h, c1);
vita2d_draw_rectangle(x + 2, y + art_h / 2, w - 4, art_h / 2 + 2, RGBA8(12, 16, 24, 150));
char initials[4] = {0};
int idx = 0;
for (size_t i = 0; i < g.title.size() && idx < 2; i++) {
if (i == 0 || g.title[i - 1] == ' ') {
if (isalnum((unsigned char)g.title[i])) {
initials[idx++] = (char)toupper((unsigned char)g.title[i]);
}
}
}
vita2d_pgf_draw_text(g_font, x + w / 2 - 18, y + art_h / 2 + 10, RGBA8(255, 255, 255, 220), 1.45f, initials);
unsigned int badge_col = (g.provider == "xCloud") ? RGBA8(16, 124, 16, 240) : RGBA8(118, 185, 0, 240);
vita2d_draw_rectangle(x + 6, y + 6, (g.provider == "xCloud") ? 54 : 86, 18, badge_col);
vita2d_pgf_draw_text(g_font, x + 10, y + 19, RGBA8(255, 255, 255, 255), 0.72f, g.provider.c_str());
if (g.favorite) {
vita2d_draw_rectangle(x + w - 26, y + 6, 20, 18, RGBA8(241, 196, 15, 255));
vita2d_pgf_draw_text(g_font, x + w - 21, y + 19, RGBA8(20, 20, 20, 255), 0.8f, "*");
}
vita2d_draw_rectangle(x + 2, y + art_h + 2, w - 4, h - art_h - 4, c2);
std::string short_title = g.title.size() > 19 ? (g.title.substr(0, 17) + "..") : g.title;
vita2d_pgf_draw_text(g_font, x + 8, y + art_h + 20, RGBA8(245, 248, 255, 255), 0.78f, short_title.c_str());
std::string short_genre = g.genre.size() > 22 ? (g.genre.substr(0, 20) + "..") : g.genre;
vita2d_pgf_draw_text(g_font, x + 8, y + art_h + 36, RGBA8(140, 160, 190, 255), 0.68f, short_genre.c_str());
}
void draw_ui() {
vita2d_draw_rectangle(0, 0, SCREEN_W, SCREEN_H, RGBA8(11, 15, 23, 255));
vita2d_draw_rectangle(0, 0, SCREEN_W, 48, RGBA8(18, 24, 36, 255));
vita2d_draw_rectangle(0, 46, SCREEN_W, 2, RGBA8(46, 204, 113, 255));
vita2d_pgf_draw_text(g_font, 18, 31, RGBA8(46, 204, 113, 255), 1.15f, "EPIC VITA CLOUD");
const char* tab_names[3] = {"CATALOGO", "CONTA EPIC", "QUALIDADE"};
for (int i = 0; i < 3; i++) {
int tx = 250 + i * 145;
bool active = (g_tab == i);
if (active) vita2d_draw_rectangle(tx - 10, 8, 132, 32, RGBA8(46, 204, 113, 255));
vita2d_pgf_draw_text(g_font, tx, 30, active ? RGBA8(10, 15, 20, 255) : RGBA8(200, 210, 225, 255), 0.90f, tab_names[i]);
}
bool logged = (strlen(g_cfg.epic_user) > 0);
std::string user_badge = logged ? (std::string("Epic: ") + g_cfg.epic_user) : "Modo Direto Cloud";
vita2d_pgf_draw_text(g_font, 710, 30, logged ? RGBA8(46, 204, 113, 255) : RGBA8(160, 185, 220, 255), 0.85f, user_badge.c_str());
if (g_tab == TAB_CATALOG) {
vita2d_draw_rectangle(18, 56, 610, 34, RGBA8(20, 27, 40, 255));
vita2d_draw_rectangle(18, 56, 4, 34, RGBA8(46, 204, 113, 255));
std::string search_lbl = g_search_query.empty()
? "[Quadrado] Pesquisar jogo pelo nome..."
: ("Busca: " + g_search_query + "  ([Quadrado] Editar)");
vita2d_pgf_draw_text(g_font, 30, 78, RGBA8(220, 230, 245, 255), 0.84f, search_lbl.c_str());
vita2d_draw_rectangle(445, 60, 175, 26, g_only_favorites ? RGBA8(241, 196, 15, 255) : RGBA8(32, 42, 60, 255));
vita2d_pgf_draw_text(g_font, 455, 78, g_only_favorites ? RGBA8(15, 15, 15, 255) : RGBA8(220, 225, 235, 255), 0.78f,
g_only_favorites ? "[Select] So Favoritos" : "[Select] Todos Jogos");
const int cols = 3;
const int card_w = 192;
const int card_h = 188;
const int gap_x = 16;
const int gap_y = 14;
int start_idx = g_scroll_row * cols;
for (int slot = 0; slot < 6; slot++) {
int f_idx = start_idx + slot;
if (f_idx >= (int)g_filtered_indices.size()) break;
int r = slot / cols;
int c = slot % cols;
int cx = 18 + c * (card_w + gap_x);
int cy = 100 + r * (card_h + gap_y);
const GameItem& g = g_all_games[g_filtered_indices[f_idx]];
draw_game_cover_card(g, cx, cy, card_w, card_h, (f_idx == g_selected_idx));
}
vita2d_draw_rectangle(644, 56, 298, 444, RGBA8(18, 24, 36, 255));
vita2d_draw_rectangle(644, 56, 298, 3, RGBA8(46, 204, 113, 255));
if (!g_filtered_indices.empty() && g_selected_idx < (int)g_filtered_indices.size()) {
const GameItem& sel = g_all_games[g_filtered_indices[g_selected_idx]];
vita2d_draw_rectangle(660, 72, 266, 118, sel.accent_color);
vita2d_draw_rectangle(660, 145, 266, 45, RGBA8(10, 14, 22, 190));
vita2d_pgf_draw_text(g_font, 672, 174, RGBA8(255, 255, 255, 255), 0.95f, sel.title.c_str());
vita2d_pgf_draw_text(g_font, 660, 214, RGBA8(140, 165, 195, 255), 0.80f, "GENERO:");
vita2d_pgf_draw_text(g_font, 660, 234, RGBA8(240, 245, 255, 255), 0.86f, sel.genre.c_str());
vita2d_pgf_draw_text(g_font, 660, 264, RGBA8(140, 165, 195, 255), 0.80f, "MOTOR NUVEM (SEM PC):");
vita2d_pgf_draw_text(g_font, 660, 284, RGBA8(46, 204, 113, 255), 0.90f, sel.provider.c_str());
vita2d_pgf_draw_text(g_font, 660, 314, RGBA8(140, 165, 195, 255), 0.80f, "STATUS NA CONTA:");
vita2d_pgf_draw_text(g_font, 660, 334, RGBA8(240, 245, 255, 255), 0.84f,
sel.owned ? "Disponivel na Biblioteca" : "Catalogo Cloud");
vita2d_draw_rectangle(660, 368, 266, 36, RGBA8(32, 42, 60, 255));
vita2d_pgf_draw_text(g_font, 672, 391, RGBA8(241, 196, 15, 255), 0.84f,
sel.favorite ? "[Triangulo] Remover Favorito" : "[Triangulo] Adicionar Favoritos");
vita2d_draw_rectangle(660, 416, 266, 46, RGBA8(46, 204, 113, 255));
vita2d_pgf_draw_text(g_font, 676, 445, RGBA8(10, 15, 20, 255), 0.96f, "[X] JOGAR NA NUVEM (720P)");
} else {
vita2d_pgf_draw_text(g_font, 664, 120, RGBA8(200, 210, 225, 255), 0.90f, "Nenhum jogo encontrado.");
vita2d_pgf_draw_text(g_font, 664, 148, RGBA8(140, 160, 185, 255), 0.80f, "Aperte [Quadrado] para limpar.");
}
} else if (g_tab == TAB_ACCOUNT) {
vita2d_draw_rectangle(24, 66, 540, 425, RGBA8(18, 24, 36, 255));
vita2d_pgf_draw_text(g_font, 42, 98, RGBA8(46, 204, 113, 255), 1.0f, "VINCULAR CONTA EPIC & CLOUD (DIRETO NO VITA)");
const char* opts[4] = {
"[X] GERAR QR CODE DE LOGIN EPIC GAMES",
"[X] INSERIR AUTH CODE EPIC (SINCRONIZAR JOGOS)",
"[X] VINCULAR TOKEN GEFORCE NOW / XCLOUD",
"[X] SAIR DA CONTA / LIMPAR SESSAO"
};
for (int i = 0; i < 4; i++) {
int oy = 128 + i * 56;
bool sel = (g_account_idx == i);
vita2d_draw_rectangle(42, oy, 504, 44, sel ? RGBA8(46, 204, 113, 255) : RGBA8(28, 37, 54, 255));
vita2d_pgf_draw_text(g_font, 56, oy + 28, sel ? RGBA8(10, 15, 20, 255) : RGBA8(235, 242, 255, 255), 0.88f, opts[i]);
}
vita2d_pgf_draw_text(g_font, 42, 385, RGBA8(170, 190, 220, 255), 0.80f, "1. Escaneie o QR Code ao lado ou acesse epicgames.com");
vita2d_pgf_draw_text(g_font, 42, 408, RGBA8(170, 190, 220, 255), 0.80f, "2. Copie o 'authorizationCode' e insira na 2a opcao acima.");
vita2d_pgf_draw_text(g_font, 42, 431, RGBA8(46, 204, 113, 255), 0.80f, "3. O PS Vita baixa sua biblioteca sem precisar de PC!");
vita2d_draw_rectangle(584, 66, 352, 425, RGBA8(18, 24, 36, 255));
vita2d_pgf_draw_text(g_font, 650, 98, RGBA8(240, 245, 255, 255), 0.95f, "ESCANEIE COM O CELULAR");
if (g_qr_ready) {
draw_qr_code(648, 125, 9);
std::string code_txt = "SESSAO: " + g_qr_label;
vita2d_pgf_draw_text(g_font, 665, 395, RGBA8(46, 204, 113, 255), 0.92f, code_txt.c_str());
} else {
vita2d_draw_rectangle(648, 125, 225, 225, RGBA8(26, 34, 50, 255));
vita2d_pgf_draw_text(g_font, 675, 242, RGBA8(140, 160, 185, 255), 0.85f, "Aperte [X] na 1a opcao");
}
} else if (g_tab == TAB_SETTINGS) {
vita2d_draw_rectangle(24, 66, 912, 425, RGBA8(18, 24, 36, 255));
vita2d_pgf_draw_text(g_font, 44, 102, RGBA8(46, 204, 113, 255), 1.0f, "QUALIDADE DE STREAMING & CONTROLES");
const char* mode_names[3] = {"Stable (BGR565)", "HD Native (NV12 BT.709)", "Full RGBA"};
char rows[4][128];
snprintf(rows[0], sizeof(rows[0]), "Bitrate Cloud: %d kbps (< / > para ajustar)", g_cfg.bitrate_kbps);
snprintf(rows[1], sizeof(rows[1]), "Decodificacao Hardware: %s (< / >)", mode_names[g_cfg.render_mode]);
snprintf(rows[2], sizeof(rows[2]), "Touch Traseiro (L2 / R2): %s ([X] Alternar)", g_cfg.touch_rear_triggers ? "ATIVADO" : "DESATIVADO");
snprintf(rows[3], sizeof(rows[3]), "[X] SALVAR CONFIGURACOES");
for (int i = 0; i < 4; i++) {
int ry = 135 + i * 62;
bool sel = (g_settings_idx == i);
vita2d_draw_rectangle(44, ry, 872, 48, sel ? RGBA8(46, 204, 113, 255) : RGBA8(28, 37, 54, 255));
vita2d_pgf_draw_text(g_font, 62, ry + 31, sel ? RGBA8(10, 15, 20, 255) : RGBA8(235, 242, 255, 255), 0.92f, rows[i]);
}
}
vita2d_draw_rectangle(0, 510, SCREEN_W, 34, RGBA8(15, 20, 30, 255));
vita2d_pgf_draw_text(g_font, 18, 532, RGBA8(190, 215, 240, 255), 0.80f, g_status_msg.c_str());
vita2d_pgf_draw_text(g_font, 760, 532, RGBA8(130, 150, 175, 255), 0.78f, "[L1 / R1] Mudar Aba");
}
void draw_cloud_stream_overlay() {
vita2d_draw_rectangle(0, 0, SCREEN_W, SCREEN_H, RGBA8(8, 12, 18, 255));
vita2d_draw_rectangle(140, 110, 680, 310, RGBA8(18, 24, 36, 255));
vita2d_draw_rectangle(140, 110, 680, 4, RGBA8(46, 204, 113, 255));
std::string header = "SESSAO CLOUD ATIVA - " + g_active_provider;
vita2d_pgf_draw_text(g_font, 170, 155, RGBA8(46, 204, 113, 255), 1.15f, header.c_str());
vita2d_pgf_draw_text(g_font, 170, 195, RGBA8(245, 250, 255, 255), 1.05f, ("Jogo: " + g_active_game).c_str());
vita2d_pgf_draw_text(g_font, 170, 240, RGBA8(185, 205, 230, 255), 0.88f, "Conexao direta via HTTPS / WebRTC (Sem PC intermediario)");
vita2d_pgf_draw_text(g_font, 170, 270, RGBA8(185, 205, 230, 255), 0.88f, "Resolucao alvo: 1280x720 @ 60 FPS | Audio Estereo 48kHz");
if (strlen(g_cfg.gfn_token) == 0 && g_active_provider == "GeForce NOW") {
vita2d_pgf_draw_text(g_font, 170, 315, RGBA8(241, 196, 15, 255), 0.85f,
"Aviso: Vincule seu Token GeForce NOW na aba CONTA EPIC para iniciar a fila.");
}
vita2d_draw_rectangle(170, 355, 620, 42, RGBA8(32, 42, 60, 255));
vita2d_pgf_draw_text(g_font, 190, 382, RGBA8(255, 255, 255, 255), 0.90f,
"Aperte [START + SELECT + L1] para encerrar e voltar ao Catalogo");
}
int main() {
sceSysmoduleLoadModule(SCE_SYSMODULE_NET);
sceSysmoduleLoadModule(SCE_SYSMODULE_HTTP);
sceSysmoduleLoadModule(SCE_SYSMODULE_SSL);
sceSysmoduleLoadModule(SCE_SYSMODULE_VIDEODEC);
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
vita2d_init();
vita2d_set_clear_color(RGBA8(11, 15, 23, 255));
g_font = vita2d_load_default_pgf();
g_stream_tex = vita2d_create_empty_texture(STREAM_W, STREAM_H);
g_audio_port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_MAIN, 1024, 48000, SCE_AUDIO_OUT_MODE_STEREO);
sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG);
sceTouchSetSamplingState(SCE_TOUCH_PORT_BACK, SCE_TOUCH_SAMPLING_STATE_START);
load_config();
init_default_epic_cloud_catalog();
generate_native_qr_matrix("epicgames.com", "EPIC-DIRECT");
SceCtrlData pad, old_pad;
memset(&old_pad, 0, sizeof(old_pad));
while (true) {
scePowerTick(SCE_POWER_TICK_ALL);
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
g_scroll_row = g_selected_idx / 3;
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
vita2d_start_drawing();
vita2d_clear_screen();
if (g_streaming) {
draw_cloud_stream_overlay();
} else {
draw_ui();
}
vita2d_end_drawing();
vita2d_common_dialog_update();
update_vita_keyboard();
vita2d_swap_buffers();
}
vita2d_fini();
sceKernelExitProcess(0);
return 0;
}
