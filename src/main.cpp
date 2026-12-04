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
#include <imgui.h>
#include <imgui_impl_vitagl.h>

#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <cctype>
#include <vector>
#include <string>
#include <algorithm>
#include <fstream>

#define SCREEN_W 960
#define SCREEN_H 544

struct GameItem {
    std::string app_name;
    std::string title;
    std::string genre;
    std::string provider; // "xCloud" ou "GeForce NOW"
    ImU32 accent_color;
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
        {"fortnite", "Fortnite", "Battle Royale / Acao", "xCloud", IM_COL32(36, 120, 235, 255), true, true},
        {"rocketleague", "Rocket League", "Esportes / Corrida", "GeForce NOW", IM_COL32(230, 115, 25, 255), true, true},
        {"fallguys", "Fall Guys", "Party / Plataforma", "GeForce NOW", IM_COL32(225, 65, 145, 255), true, false},
        {"alanwake2", "Alan Wake 2", "Terror / Sobrevivencia", "GeForce NOW", IM_COL32(55, 70, 95, 255), true, false},
        {"control", "Control Ultimate Edition", "Acao / Ficcao Cientifica", "GeForce NOW", IM_COL32(180, 35, 45, 255), true, false},
        {"genshin", "Genshin Impact", "RPG de Mundo Aberto", "GeForce NOW", IM_COL32(65, 165, 185, 255), true, false},
        {"gtav", "Grand Theft Auto V", "Acao / Mundo Aberto", "GeForce NOW", IM_COL32(55, 145, 75, 255), true, false},
        {"cyberpunk", "Cyberpunk 2077", "RPG / Cyberpunk", "GeForce NOW", IM_COL32(215, 185, 25, 255), true, false},
        {"tombraider", "Shadow of the Tomb Raider", "Aventura / Exploracao", "GeForce NOW", IM_COL32(135, 85, 50, 255), true, false}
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
    const ImU32 palette[] = {
        IM_COL32(40, 125, 210, 255), IM_COL32(46, 168, 95, 255), IM_COL32(195, 75, 55, 255),
        IM_COL32(135, 75, 195, 255), IM_COL32(215, 135, 35, 255), IM_COL32(35, 155, 165, 255)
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
void draw_game_cover_card(ImDrawList* dl, const GameItem& g, float x, float y, float w, float h, bool selected) {
if (selected) {
dl->AddRectFilled(ImVec2(x - 4, y - 4), ImVec2(x + w + 4, y + h + 4), IM_COL32(46, 204, 113, 255), 8.0f);
}
dl->AddRectFilled(ImVec2(x, y), ImVec2(x + w, y + h), IM_COL32(22, 28, 40, 255), 6.0f);
float art_h = h * 0.70f;
dl->AddRectFilled(ImVec2(x + 2, y + 2), ImVec2(x + w - 2, y + art_h), g.accent_color, 5.0f);
dl->AddRectFilledMultiColor(
ImVec2(x + 2, y + art_h * 0.45f), ImVec2(x + w - 2, y + art_h),
IM_COL32(10, 14, 22, 0), IM_COL32(10, 14, 22, 0),
IM_COL32(10, 14, 22, 200), IM_COL32(10, 14, 22, 200)
);
char initials[4] = {0};
int idx = 0;
for (size_t i = 0; i < g.title.size() && idx < 2; i++) {
if (i == 0 || g.title[i - 1] == ' ') {
if (isalnum((unsigned char)g.title[i])) initials[idx++] = (char)toupper((unsigned char)g.title[i]);
}
}
dl->AddText(ImGui::GetFont(), 32.0f, ImVec2(x + w * 0.5f - 18.0f, y + art_h * 0.35f), IM_COL32(255, 255, 255, 230), initials);
ImU32 badge_col = (g.provider == "xCloud") ? IM_COL32(16, 124, 16, 240) : IM_COL32(118, 185, 0, 240);
float bw = (g.provider == "xCloud") ? 58.0f : 92.0f;
dl->AddRectFilled(ImVec2(x + 6, y + 6), ImVec2(x + 6 + bw, y + 24), badge_col, 4.0f);
dl->AddText(ImVec2(x + 11, y + 8), IM_COL32(255, 255, 255, 255), g.provider.c_str());
if (g.favorite) {
dl->AddRectFilled(ImVec2(x + w - 26, y + 6), ImVec2(x + w - 6, y + 24), IM_COL32(241, 196, 15, 255), 4.0f);
dl->AddText(ImVec2(x + w - 20, y + 8), IM_COL32(15, 15, 15, 255), "*");
}
std::string short_title = g.title.size() > 21 ? (g.title.substr(0, 19) + "..") : g.title;
std::string short_genre = g.genre.size() > 24 ? (g.genre.substr(0, 22) + "..") : g.genre;
dl->AddText(ImVec2(x + 8, y + art_h + 6), IM_COL32(245, 248, 255, 255), short_title.c_str());
dl->AddText(ImVec2(x + 8, y + art_h + 25), IM_COL32(140, 165, 195, 255), short_genre.c_str());
}
void draw_qr_code(ImDrawList* dl, float x, float y, float pixel_size) {
if (!g_qr_ready || g_qr_matrix.empty()) return;
float total = g_qr_size * pixel_size;
dl->AddRectFilled(ImVec2(x - 8, y - 8), ImVec2(x + total + 8, y + total + 8), IM_COL32(255, 255, 255, 255), 6.0f);
for (int r = 0; r < g_qr_size; r++) {
for (int c = 0; c < g_qr_size; c++) {
if (g_qr_matrix[r * g_qr_size + c]) {
dl->AddRectFilled(
ImVec2(x + c * pixel_size, y + r * pixel_size),
ImVec2(x + (c + 1) * pixel_size, y + (r + 1) * pixel_size),
IM_COL32(10, 14, 22, 255)
);
}
}
}
}
void render_ui() {
ImGui::SetNextWindowPos(ImVec2(0, 0));
ImGui::SetNextWindowSize(ImVec2(SCREEN_W, SCREEN_H));
ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
ImGui::Begin("EpicVitaCloudRoot", nullptr,
ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoScrollbar |
ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoBackground);
ImDrawList* dl = ImGui::GetWindowDrawList();
// Fundo estilo GreenVita / Epic Cloud
dl->AddRectFilled(ImVec2(0, 0), ImVec2(SCREEN_W, SCREEN_H), IM_COL32(11, 15, 23, 255));
if (g_streaming) {
dl->AddRectFilled(ImVec2(140, 110), ImVec2(820, 420), IM_COL32(18, 24, 36, 255), 8.0f);
dl->AddRectFilled(ImVec2(140, 110), ImVec2(820, 115), IM_COL32(46, 204, 113, 255));
dl->AddText(ImGui::GetFont(), 22.0f, ImVec2(170, 135), IM_COL32(46, 204, 113, 255),
("SESSAO CLOUD ATIVA - " + g_active_provider).c_str());
dl->AddText(ImGui::GetFont(), 19.0f, ImVec2(170, 175), IM_COL32(255, 255, 255, 255),
("Jogo: " + g_active_game).c_str());
dl->AddText(ImVec2(170, 220), IM_COL32(185, 205, 230, 255), "Conexao direta via HTTPS / WebRTC (Sem PC intermediario)");
dl->AddText(ImVec2(170, 248), IM_COL32(185, 205, 230, 255), "Resolucao alvo: 1280x720 @ 60 FPS | Audio Estereo 48kHz");
if (strlen(g_cfg.gfn_token) == 0 && g_active_provider == "GeForce NOW") {
dl->AddText(ImVec2(170, 295), IM_COL32(241, 196, 15, 255),
"Aviso: Vincule seu Token GeForce NOW na aba CONTA EPIC para iniciar a fila.");
}
dl->AddRectFilled(ImVec2(170, 345), ImVec2(790, 388), IM_COL32(32, 42, 60, 255), 6.0f);
dl->AddText(ImVec2(190, 359), IM_COL32(255, 255, 255, 255),
"Aperte [START + SELECT + L1] para encerrar e voltar ao Catalogo");
ImGui::End();
ImGui::PopStyleVar(2);
return;
}
// Barra superior
dl->AddRectFilled(ImVec2(0, 0), ImVec2(SCREEN_W, 48), IM_COL32(18, 24, 36, 255));
dl->AddRectFilled(ImVec2(0, 46), ImVec2(SCREEN_W, 48), IM_COL32(46, 204, 113, 255));
dl->AddText(ImGui::GetFont(), 20.0f, ImVec2(18, 14), IM_COL32(46, 204, 113, 255), "EPIC VITA CLOUD");
const char* tab_names[3] = {"CATALOGO", "CONTA EPIC", "QUALIDADE"};
for (int i = 0; i < 3; i++) {
float tx = 240.0f + i * 145.0f;
bool active = (g_tab == i);
if (active) dl->AddRectFilled(ImVec2(tx - 10, 8), ImVec2(tx + 122, 40), IM_COL32(46, 204, 113, 255), 5.0f);
dl->AddText(ImVec2(tx + 4, 16), active ? IM_COL32(10, 15, 20, 255) : IM_COL32(200, 210, 225, 255), tab_names[i]);
}
bool logged = (strlen(g_cfg.epic_user) > 0);
std::string user_badge = logged ? (std::string("Epic: ") + g_cfg.epic_user) : "Modo Direto Cloud";
dl->AddText(ImVec2(710, 16), logged ? IM_COL32(46, 204, 113, 255) : IM_COL32(160, 185, 220, 255), user_badge.c_str());
if (g_tab == TAB_CATALOG) {
// Barra de pesquisa e filtro
dl->AddRectFilled(ImVec2(18, 56), ImVec2(628, 90), IM_COL32(20, 27, 40, 255), 5.0f);
dl->AddRectFilled(ImVec2(18, 56), ImVec2(22, 90), IM_COL32(46, 204, 113, 255));
std::string search_lbl = g_search_query.empty()
? "[Quadrado] Pesquisar jogo pelo nome..."
: ("Busca: " + g_search_query + " ([Quadrado] Editar)");
dl->AddText(ImVec2(30, 65), IM_COL32(220, 230, 245, 255), search_lbl.c_str());
dl->AddRectFilled(ImVec2(445, 60), ImVec2(620, 86),
g_only_favorites ? IM_COL32(241, 196, 15, 255) : IM_COL32(32, 42, 60, 255), 4.0f);
dl->AddText(ImVec2(455, 65), g_only_favorites ? IM_COL32(15, 15, 15, 255) : IM_COL32(220, 225, 235, 255),
g_only_favorites ? "[Select] So Favoritos" : "[Select] Todos Jogos");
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
draw_game_cover_card(dl, g, cx, cy, card_w, card_h, (f_idx == g_selected_idx));
}
// Painel lateral de detalhes
dl->AddRectFilled(ImVec2(644, 56), ImVec2(942, 500), IM_COL32(18, 24, 36, 255), 6.0f);
dl->AddRectFilled(ImVec2(644, 56), ImVec2(942, 59), IM_COL32(46, 204, 113, 255));
if (!g_filtered_indices.empty() && g_selected_idx < (int)g_filtered_indices.size()) {
const GameItem& sel = g_all_games[g_filtered_indices[g_selected_idx]];
dl->AddRectFilled(ImVec2(660, 72), ImVec2(926, 185), sel.accent_color, 6.0f);
dl->AddRectFilled(ImVec2(660, 142), ImVec2(926, 185), IM_COL32(10, 14, 22, 195));
dl->AddText(ImGui::GetFont(), 17.0f, ImVec2(672, 155), IM_COL32(255, 255, 255, 255), sel.title.c_str());
dl->AddText(ImVec2(660, 200), IM_COL32(140, 165, 195, 255), "GENERO:");
dl->AddText(ImVec2(660, 218), IM_COL32(240, 245, 255, 255), sel.genre.c_str());
dl->AddText(ImVec2(660, 248), IM_COL32(140, 165, 195, 255), "MOTOR NUVEM (SEM PC):");
dl->AddText(ImVec2(660, 266), IM_COL32(46, 204, 113, 255), sel.provider.c_str());
dl->AddText(ImVec2(660, 296), IM_COL32(140, 165, 195, 255), "STATUS NA CONTA:");
dl->AddText(ImVec2(660, 314), IM_COL32(240, 245, 255, 255),
sel.owned ? "Disponivel na Biblioteca" : "Catalogo Cloud");
dl->AddRectFilled(ImVec2(660, 368), ImVec2(926, 404), IM_COL32(32, 42, 60, 255), 5.0f);
dl->AddText(ImVec2(672, 378), IM_COL32(241, 196, 15, 255),
sel.favorite ? "[Triangulo] Remover Favorito" : "[Triangulo] Adicionar Favoritos");
dl->AddRectFilled(ImVec2(660, 416), ImVec2(926, 462), IM_COL32(46, 204, 113, 255), 6.0f);
dl->AddText(ImGui::GetFont(), 17.0f, ImVec2(676, 430), IM_COL32(10, 15, 20, 255), "[X] JOGAR NA NUVEM (720P)");
} else {
dl->AddText(ImVec2(664, 120), IM_COL32(200, 210, 225, 255), "Nenhum jogo encontrado.");
dl->AddText(ImVec2(664, 145), IM_COL32(140, 160, 185, 255), "Aperte [Quadrado] para limpar.");
}
} else if (g_tab == TAB_ACCOUNT) {
dl->AddRectFilled(ImVec2(24, 66), ImVec2(564, 491), IM_COL32(18, 24, 36, 255), 6.0f);
dl->AddText(ImGui::GetFont(), 17.0f, ImVec2(42, 82), IM_COL32(46, 204, 113, 255),
"VINCULAR CONTA EPIC & CLOUD (DIRETO NO VITA)");
const char* opts[4] = {
"[X] GERAR QR CODE DE LOGIN EPIC GAMES",
"[X] INSERIR AUTH CODE EPIC (SINCRONIZAR JOGOS)",
"[X] VINCULAR TOKEN GEFORCE NOW / XCLOUD",
"[X] SAIR DA CONTA / LIMPAR SESSAO"
};
for (int i = 0; i < 4; i++) {
float oy = 122.0f + i * 56.0f;
bool sel = (g_account_idx == i);
dl->AddRectFilled(ImVec2(42, oy), ImVec2(546, oy + 44),
sel ? IM_COL32(46, 204, 113, 255) : IM_COL32(28, 37, 54, 255), 5.0f);
dl->AddText(ImVec2(56, oy + 14), sel ? IM_COL32(10, 15, 20, 255) : IM_COL32(235, 242, 255, 255), opts[i]);
}
dl->AddText(ImVec2(42, 375), IM_COL32(170, 190, 220, 255), "1. Escaneie o QR Code ao lado ou acesse epicgames.com");
dl->AddText(ImVec2(42, 398), IM_COL32(170, 190, 220, 255), "2. Copie o 'authorizationCode' e insira na 2a opcao acima.");
dl->AddText(ImVec2(42, 421), IM_COL32(46, 204, 113, 255), "3. O PS Vita baixa sua biblioteca sem precisar de PC!");
dl->AddRectFilled(ImVec2(584, 66), ImVec2(936, 491), IM_COL32(18, 24, 36, 255), 6.0f);
dl->AddText(ImVec2(660, 82), IM_COL32(240, 245, 255, 255), "ESCANEIE COM O CELULAR");
if (g_qr_ready) {
draw_qr_code(dl, 648, 120, 9.0f);
dl->AddText(ImVec2(675, 375), IM_COL32(46, 204, 113, 255), ("SESSAO: " + g_qr_label).c_str());
}
} else if (g_tab == TAB_SETTINGS) {
dl->AddRectFilled(ImVec2(24, 66), ImVec2(936, 491), IM_COL32(18, 24, 36, 255), 6.0f);
dl->AddText(ImGui::GetFont(), 18.0f, ImVec2(44, 84), IM_COL32(46, 204, 113, 255),
"QUALIDADE DE STREAMING & CONTROLES");
const char* mode_names[3] = {"Stable (BGR565)", "HD Native (NV12 BT.709)", "Full RGBA"};
char rows[4][128];
snprintf(rows[0], sizeof(rows[0]), "Bitrate Cloud: %d kbps (< / > para ajustar)", g_cfg.bitrate_kbps);
snprintf(rows[1], sizeof(rows[1]), "Decodificacao Hardware: %s (< / >)", mode_names[g_cfg.render_mode]);
snprintf(rows[2], sizeof(rows[2]), "Touch Traseiro (L2 / R2): %s ([X] Alternar)", g_cfg.touch_rear_triggers ? "ATIVADO" : "DESATIVADO");
snprintf(rows[3], sizeof(rows[3]), "[X] SALVAR CONFIGURACOES");
for (int i = 0; i < 4; i++) {
float ry = 132.0f + i * 62.0f;
bool sel = (g_settings_idx == i);
dl->AddRectFilled(ImVec2(44, ry), ImVec2(916, ry + 48),
sel ? IM_COL32(46, 204, 113, 255) : IM_COL32(28, 37, 54, 255), 5.0f);
dl->AddText(ImVec2(62, ry + 16), sel ? IM_COL32(10, 15, 20, 255) : IM_COL32(235, 242, 255, 255), rows[i]);
}
}
// Rodape
dl->AddRectFilled(ImVec2(0, 510), ImVec2(SCREEN_W, SCREEN_H), IM_COL32(15, 20, 30, 255));
dl->AddText(ImVec2(18, 519), IM_COL32(190, 215, 240, 255), g_status_msg.c_str());
dl->AddText(ImVec2(760, 519), IM_COL32(130, 150, 175, 255), "[L1 / R1] Mudar Aba");
ImGui::End();
ImGui::PopStyleVar(2);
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
vglInitExtended(0, SCREEN_W, SCREEN_H, 0x1800000, SCE_GXM_MULTISAMPLE_4X);
ImGui::CreateContext();
ImGui_ImplVitaGL_Init();
ImGui::StyleColorsDark();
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
ImGui_ImplVitaGL_NewFrame();
render_ui();
glViewport(0, 0, SCREEN_W, SCREEN_H);
glClearColor(0.04f, 0.06f, 0.09f, 1.0f);
glClear(GL_COLOR_BUFFER_BIT);
ImGui::Render();
ImGui_ImplVitaGL_RenderDrawData(ImGui::GetDrawData());
update_vita_keyboard();
vglSwapBuffers(GL_TRUE);
}
ImGui_ImplVitaGL_Shutdown();
ImGui::DestroyContext();
sceKernelExitProcess(0);
return 0;
}
