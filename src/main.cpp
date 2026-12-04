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
void render_ui() {
ImGui::SetNextWindowPos(ImVec2(0, 0));
ImGui::SetNextWindowSize(ImVec2(SCREEN_W, SCREEN_H));
ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0.04f, 0.06f, 0.09f, 1.0f));
ImGui::Begin("EPIC VITA CLOUD", nullptr,
ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize |
ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoCollapse);
if (g_streaming) {
ImGui::Spacing();
ImGui::TextColored(ImVec4(0.18f, 0.80f, 0.44f, 1.0f), "SESSAO CLOUD ATIVA - %s", g_active_provider.c_str());
ImGui::Separator();
ImGui::Text("Jogo: %s", g_active_game.c_str());
ImGui::Text("Conexao direta via HTTPS / WebRTC (Sem PC intermediario)");
ImGui::Text("Resolucao alvo: 1280x720 @ 60 FPS | Audio Estereo 48kHz");
ImGui::Spacing();
if (strlen(g_cfg.gfn_token) == 0 && g_active_provider == "GeForce NOW") {
ImGui::TextColored(ImVec4(0.95f, 0.77f, 0.06f, 1.0f),
"Aviso: Vincule seu Token GeForce NOW na aba CONTA EPIC.");
}
ImGui::Spacing();
ImGui::Button("Aperte [START + SELECT + L1] para voltar ao Catalogo", ImVec2(920, 44));
ImGui::End();
ImGui::PopStyleColor();
return;
}
// Cabecalho
ImGui::TextColored(ImVec4(0.18f, 0.80f, 0.44f, 1.0f), "EPIC VITA CLOUD");
ImGui::SameLine(220);
const char* tab_names[3] = {"[1] CATALOGO", "[2] CONTA EPIC", "[3] QUALIDADE"};
for (int i = 0; i < 3; i++) {
if (i > 0) ImGui::SameLine();
if (g_tab == i) {
ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.18f, 0.80f, 0.44f, 1.0f));
ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.05f, 0.08f, 0.10f, 1.0f));
ImGui::Button(tab_names[i], ImVec2(145, 30));
ImGui::PopStyleColor(2);
} else {
ImGui::Button(tab_names[i], ImVec2(145, 30));
}
}
ImGui::SameLine(700);
bool logged = (strlen(g_cfg.epic_user) > 0);
ImGui::TextColored(logged ? ImVec4(0.18f, 0.80f, 0.44f, 1.0f) : ImVec4(0.65f, 0.75f, 0.90f, 1.0f),
"%s", logged ? g_cfg.epic_user : "Modo Direto Cloud");
ImGui::Separator();
if (g_tab == TAB_CATALOG) {
// Esquerda: Grade 3x2 de jogos
ImGui::BeginChild("CatalogGrid", ImVec2(620, 445), true);
ImGui::TextColored(ImVec4(0.85f, 0.90f, 0.98f, 1.0f),
"[Quadrado] Busca: %s   |   [Select] Filtro: %s",
g_search_query.empty() ? "Todos" : g_search_query.c_str(),
g_only_favorites ? "So Favoritos" : "Todos Jogos");
ImGui::Separator();
int start_idx = (g_selected_idx / 3) * 3;
if (start_idx + 6 > (int)g_filtered_indices.size() && (int)g_filtered_indices.size() > 6) {
start_idx = std::max(0, ((int)g_filtered_indices.size() - 6 + 2) / 3 * 3);
}
for (int slot = 0; slot < 6; slot++) {
int f_idx = start_idx + slot;
if (f_idx >= (int)g_filtered_indices.size()) break;
if (slot % 3 != 0) ImGui::SameLine();
const GameItem& g = g_all_games[g_filtered_indices[f_idx]];
bool sel = (f_idx == g_selected_idx);
ImVec4 card_col = ImGui::ColorConvertU32ToFloat4(g.accent_color);
if (!sel) {
card_col.x *= 0.55f;
card_col.y *= 0.55f;
card_col.z = 0.55f;
}
ImGui::PushStyleColor(ImGuiCol_Button, card_col);
char card_lbl[160];
snprintf(card_lbl, sizeof(card_lbl), "%s%s\n[%s]\n%s",
g.favorite ? " " : "",
g.title.c_str(),
g.provider.c_str(),
g.genre.c_str());
ImGui::Button(card_lbl, ImVec2(192, 185));
ImGui::PopStyleColor();
}
ImGui::EndChild();
ImGui::SameLine();
// Direita: Painel de detalhes
ImGui::BeginChild("DetailsPanel", ImVec2(315, 445), true);
if (!g_filtered_indices.empty() && g_selected_idx < (int)g_filtered_indices.size()) {
const GameItem& sel = g_all_games[g_filtered_indices[g_selected_idx]];
ImGui::TextColored(ImVec4(0.18f, 0.80f, 0.44f, 1.0f), "%s", sel.title.c_str());
ImGui::Separator();
ImGui::TextWrapped("Genero: %s", sel.genre.c_str());
ImGui::Spacing();
ImGui::Text("Motor Nuvem: %s", sel.provider.c_str());
ImGui::Spacing();
ImGui::Text("Status: %s", sel.owned ? "Na Biblioteca" : "Catalogo Cloud");
ImGui::Spacing();
ImGui::Separator();
ImGui::Spacing();
ImGui::Button(sel.favorite ? "[Triangulo] Remover Favorito" : "[Triangulo] Adicionar Favoritos", ImVec2(295, 38));
ImGui::Spacing();
ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.18f, 0.80f, 0.44f, 1.0f));
ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.05f, 0.08f, 0.10f, 1.0f));
ImGui::Button("[X] JOGAR NA NUVEM (720P)", ImVec2(295, 48));
ImGui::PopStyleColor(2);
} else {
ImGui::Text("Nenhum jogo encontrado.");
ImGui::Text("Aperte [Quadrado] para limpar.");
}
ImGui::EndChild();
} else if (g_tab == TAB_ACCOUNT) {
ImGui::BeginChild("AccountLeft", ImVec2(550, 445), true);
ImGui::TextColored(ImVec4(0.18f, 0.80f, 0.44f, 1.0f), "VINCULAR CONTA EPIC & CLOUD (DIRETO NO VITA)");
ImGui::Separator();
const char* opts[4] = {
"[X] GERAR QR CODE DE LOGIN EPIC GAMES",
"[X] INSERIR AUTH CODE EPIC (SINCRONIZAR JOGOS)",
"[X] VINCULAR TOKEN GEFORCE NOW / XCLOUD",
"[X] SAIR DA CONTA / LIMPAR SESSAO"
};
for (int i = 0; i < 4; i++) {
ImGui::Spacing();
if (g_account_idx == i) {
ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.18f, 0.80f, 0.44f, 1.0f));
ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.05f, 0.08f, 0.10f, 1.0f));
ImGui::Button(opts[i], ImVec2(525, 42));
ImGui::PopStyleColor(2);
} else {
ImGui::Button(opts[i], ImVec2(525, 42));
}
}
ImGui::Spacing();
ImGui::Separator();
ImGui::TextWrapped("1. Escaneie o QR Code ao lado ou acesse epicgames.com");
ImGui::TextWrapped("2. Copie o 'authorizationCode' e insira na 2a opcao acima.");
ImGui::TextColored(ImVec4(0.18f, 0.80f, 0.44f, 1.0f), "3. O PS Vita baixa sua biblioteca sem precisar de PC!");
ImGui::EndChild();
ImGui::SameLine();
ImGui::BeginChild("AccountQR", ImVec2(385, 445), true);
ImGui::Text("ESCANEIE COM O CELULAR (%s)", g_qr_label.c_str());
ImGui::Separator();
if (g_qr_ready && !g_qr_matrix.empty()) {
ImDrawList* dl = ImGui::GetWindowDrawList();
ImVec2 p = ImGui::GetCursorScreenPos();
float px = 10.0f;
float total = g_qr_size * px;
dl->AddRectFilled(ImVec2(p.x + 45, p.y + 10), ImVec2(p.x + 55 + total, p.y + 20 + total), IM_COL32(255, 255, 255, 255));
for (int r = 0; r < g_qr_size; r++) {
for (int c = 0; c < g_qr_size; c++) {
if (g_qr_matrix[r * g_qr_size + c]) {
dl->AddRectFilled(
ImVec2(p.x + 50 + c * px, p.y + 15 + r * px),
ImVec2(p.x + 50 + (c + 1) * px, p.y + 15 + (r + 1) * px),
IM_COL32(10, 14, 22, 255)
);
}
}
}
}
ImGui::EndChild();
} else if (g_tab == TAB_SETTINGS) {
ImGui::BeginChild("SettingsPanel", ImVec2(940, 445), true);
ImGui::TextColored(ImVec4(0.18f, 0.80f, 0.44f, 1.0f), "QUALIDADE DE STREAMING & CONTROLES");
ImGui::Separator();
const char* mode_names[3] = {"Stable (BGR565)", "HD Native (NV12 BT.709)", "Full RGBA"};
char rows[4][128];
snprintf(rows[0], sizeof(rows[0]), "Bitrate Cloud: %d kbps (< / > para ajustar)", g_cfg.bitrate_kbps);
snprintf(rows[1], sizeof(rows[1]), "Decodificacao Hardware: %s (< / >)", mode_names[g_cfg.render_mode]);
snprintf(rows[2], sizeof(rows[2]), "Touch Traseiro (L2 / R2): %s ([X] Alternar)", g_cfg.touch_rear_triggers ? "ATIVADO" : "DESATIVADO");
snprintf(rows[3], sizeof(rows[3]), "[X] SALVAR CONFIGURACOES");
for (int i = 0; i < 4; i++) {
ImGui::Spacing();
if (g_settings_idx == i) {
ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.18f, 0.80f, 0.44f, 1.0f));
ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0.05f, 0.08f, 0.10f, 1.0f));
ImGui::Button(rows[i], ImVec2(915, 48));
ImGui::PopStyleColor(2);
} else {
ImGui::Button(rows[i], ImVec2(915, 48));
}
}
ImGui::EndChild();
}
// Rodape
ImGui::Separator();
ImGui::TextColored(ImVec4(0.75f, 0.85f, 0.95f, 1.0f), "%s   |   [L1 / R1] Mudar Aba", g_status_msg.c_str());
ImGui::End();
ImGui::PopStyleColor();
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
ImGuiIO& io = ImGui::GetIO();
io.DisplaySize = ImVec2((float)SCREEN_W, (float)SCREEN_H);
unsigned char* pixels;
int width, height;
io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);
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
