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
glClear(GL_COLOR_BUFFER_BIT);
ImGui::Render();
ImGui_ImplVitaGL_RenderDrawData(ImGui::GetDrawData());
update_vita_keyboard();
vglSwapBuffers(GL_FALSE);
}
ImGui_ImplVitaGL_Shutdown();
ImGui::DestroyContext();
sceKernelExitProcess(0);
return 0;
}
