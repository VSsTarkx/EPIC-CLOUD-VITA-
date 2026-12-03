#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/modulemgr.h>
#include <psp2/ctrl.h>
#include <psp2/touch.h>
#include <psp2/power.h>
#include <psp2/net/net.h>
#include <psp2/net/netctl.h>
#include <psp2/sysmodule.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <vitaGL.h>
#include <imgui_vita.h>

#include <malloc.h>
#include <cstring>
#include <cstdlib>
#include <cstdio>
#include <atomic>
#include <vector>
#include <string>

// Resolução de tela do Vita e resolução interna do Stream (720p)
#define SCREEN_W 960
#define SCREEN_H 544
#define STREAM_W 1280
#define STREAM_H 720
#define MAX_UDP_PACKET 65507

// Perfis de Qualidade (estilo GreenVita)
enum RenderMode {
    MODE_STABLE_BGR565 = 0,
    MODE_LOW_LATENCY_NV12 = 1,
    MODE_HIGH_FIDELITY_RGBA8888 = 2
};

// Estado Global
char server_ip[64] = "192.168.1.100";
int server_port = 5000;
int bitrate_mbps = 10; // 2 a 15 Mbps
int selected_render_mode = MODE_LOW_LATENCY_NV12; // Experimental Default
bool rear_touch_l2r2 = true;

// Conta Epic Games & Catálogo
char epic_auth_code[128] = "";
char epic_username[64] = "Desconectado";
bool epic_logged_in = false;
char status_msg[128] = "Conecte sua conta Epic Games para carregar seu catalogo.";

struct EpicGameItem {
    std::string title;
    std::string app_name;
};
std::vector<EpicGameItem> user_catalog;
int selected_game_idx = -1;

std::atomic<bool> is_streaming(false);
std::atomic<bool> app_running(true);

int udp_sock = -1;
SceNetSockaddrIn server_addr;

// Buffers de Vídeo (alocado para comportar até 1280x720 RGBA8888 = ~3.68 MB)
GLuint stream_texture;
uint8_t* raw_stream_buffer = nullptr;
uint8_t* display_rgba_buffer = nullptr;
std::atomic<bool> new_frame_ready(false);
SceUID frame_mutex;

#pragma pack(push, 1)
struct VitaInputPacket {
    uint32_t magic;      // 0x45504943 ("EPIC")
    uint32_t buttons;    // Botões físicos + virtuais
    uint8_t lx, ly;      // Analógico Esquerdo
    uint8_t rx, ry;      // Analógico Direito
};
#pragma pack(pop)

enum ExtraButtons {
    VITA_BTN_L2 = (1 << 24),
    VITA_BTN_R2 = (1 << 25),
    VITA_BTN_L3 = (1 << 26),
    VITA_BTN_R3 = (1 << 27)
};

// Conversão rápida NV12 (YUV 4:2:0 BT.709 Limited) -> RGBA8888 para o vitaGL
void convert_nv12_bt709_to_rgba(const uint8_t* nv12, uint8_t* rgba, int w, int h) {
    const uint8_t* y_plane = nv12;
    const uint8_t* uv_plane = nv12 + (w * h);

    for (int j = 0; j < h; j++) {
        const uint8_t* y_row = y_plane + j * w;
        const uint8_t* uv_row = uv_plane + (j >> 1) * w;
        uint32_t* dst_row = (uint32_t*)(rgba + j * w * 4);

        for (int i = 0; i < w; i += 2) {
            int u = uv_row[i] - 128;
            int v = uv_row[i + 1] - 128;

            // Coeficientes BT.709 Limited Range (16-235)
            int r_diff = (459 * v) >> 8;
            int g_diff = (-55 * u - 136 * v) >> 8;
            int b_diff = (541 * u) >> 8;

            for (int k = 0; k < 2; k++) {
                int y_val = (298 * (y_row[i + k] - 16)) >> 8;
                int r = y_val + r_diff;
                int g = y_val + g_diff;
                int b = y_val + b_diff;

                r = r < 0 ? 0 : (r > 255 ? 255 : r);
                g = g < 0 ? 0 : (g > 255 ? 255 : g);
                b = b < 0 ? 0 : (b > 255 ? 255 : b);

                dst_row[i + k] = (0xFF << 24) | (b << 16) | (g << 8) | r;
            }
        }
    }
}

void save_session() {
    sceIoMkdir("ux0:data/EpicVitaCloud", 0777);
    SceUID fd = sceIoOpen("ux0:data/EpicVitaCloud/session.cfg", SCE_O_WRONLY | SCE_O_CREAT | SCE_O_TRUNC, 0777);
    if (fd >= 0) {
        char buf[256];
        snprintf(buf, sizeof(buf), "%s|%d|%d|%d|%s", server_ip, server_port, bitrate_mbps, selected_render_mode, epic_username);
        sceIoWrite(fd, buf, strlen(buf));
        sceIoClose(fd);
    }
}

void load_session() {
    SceUID fd = sceIoOpen("ux0:data/EpicVitaCloud/session.cfg", SCE_O_RDONLY, 0777);
    if (fd >= 0) {
        char buf[256] = {0};
        sceIoRead(fd, buf, sizeof(buf) - 1);
        sceIoClose(fd);
        sscanf(buf, "%63[^|]|%d|%d|%d|%63[^\n]", server_ip, &server_port, &bitrate_mbps, &selected_render_mode, epic_username);
        if (strcmp(epic_username, "Desconectado") != 0 && strlen(epic_username) > 0) {
            epic_logged_in = true;
        }
    }
}

void init_network() {
    sceSysmoduleLoadModule(SCE_SYSMODULE_NET);
    SceNetInitParam netInitParam;
    int size = 4 * 1024 * 1024;
    netInitParam.memory = malloc(size);
    netInitParam.size = size;
    netInitParam.flags = 0;
    sceNetInit(&netInitParam);
    sceNetCtlInit();

    udp_sock = sceNetSocket("EpicStreamUDP", SCE_NET_AF_INET, SCE_NET_SOCK_DGRAM, SCE_NET_IPPROTO_UDP);
    int nonblock = 1;
    sceNetSetsockopt(udp_sock, SCE_NET_SOL_SOCKET, SCE_NET_SO_NBIO, &nonblock, sizeof(nonblock));

    // Buffer de 2MB para suportar frames 720p até 15 Mbps sem perda de pacotes
    int rcvbuf = 2 * 1024 * 1024;
    sceNetSetsockopt(udp_sock, SCE_NET_SOL_SOCKET, SCE_NET_SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
}

void send_command(const char* cmd) {
    memset(&server_addr, 0, sizeof(server_addr));
    server_addr.sin_family = SCE_NET_AF_INET;
    server_addr.sin_port = sceNetHtons(server_port);
    sceNetInetPton(SCE_NET_AF_INET, server_ip, &server_addr.sin_addr);

    sceNetSendto(udp_sock, cmd, strlen(cmd), 0, (SceNetSockaddr*)&server_addr, sizeof(server_addr));
}

void parse_catalog_packet(const char* payload) {
    user_catalog.clear();
    std::string data(payload);
    size_t pos = 0;
    while ((pos = data.find(';')) != std::string::npos) {
        std::string item = data.substr(0, pos);
        size_t sep = item.find(':');
        if (sep != std::string::npos) {
            EpicGameItem game;
            game.app_name = item.substr(0, sep);
            game.title = item.substr(sep + 1);
            user_catalog.push_back(game);
        }
        data.erase(0, pos + 1);
    }
}

size_t get_expected_frame_bytes() {
    if (selected_render_mode == MODE_STABLE_BGR565) return STREAM_W * STREAM_H * 2;
    if (selected_render_mode == MODE_LOW_LATENCY_NV12) return (STREAM_W * STREAM_H * 3) / 2;
    return STREAM_W * STREAM_H * 4; // RGBA8888
}

int network_video_thread(SceSize args, void* argp) {
    uint8_t* recv_buf = (uint8_t*)malloc(MAX_UDP_PACKET);
    SceNetSockaddrIn from_addr;
    unsigned int from_len = sizeof(from_addr);

    while (app_running) {
        int len = sceNetRecvfrom(udp_sock, recv_buf, MAX_UDP_PACKET, 0, (SceNetSockaddr*)&from_addr, &from_len);
        if (len > 0) {
            // Verifica se é resposta de Login ou Catálogo da Epic Games
            if (len > 5 && memcmp(recv_buf, "AUTH:", 5) == 0) {
                recv_buf[len] = '\0';
                char* resp = (char*)(recv_buf + 5);
                if (strncmp(resp, "OK|", 3) == 0) {
                    snprintf(epic_username, sizeof(epic_username), "%s", resp + 3);
                    epic_logged_in = true;
                    snprintf(status_msg, sizeof(status_msg), "Conectado como %s! Carregando jogos...", epic_username);
                    save_session();
                    send_command("CMD:CATALOG");
                } else {
                    snprintf(status_msg, sizeof(status_msg), "Falha no login Epic: %s", resp);
                }
                continue;
            }
            if (len > 8 && memcmp(recv_buf, "CATALOG:", 8) == 0) {
                recv_buf[len] = '\0';
                parse_catalog_packet((char*)(recv_buf + 8));
                snprintf(status_msg, sizeof(status_msg), "Catalogo sincronizado: %d jogos disponiveis.", (int)user_catalog.size());
                continue;
            }

            // Pacote de Frame de Vídeo 720p
            if (is_streaming && len > 8) {
                uint32_t offset = *(uint32_t*)(recv_buf);
                uint32_t chunk_size = *(uint32_t*)(recv_buf + 4);
                size_t max_bytes = get_expected_frame_bytes();

                if (offset + chunk_size <= max_bytes) {
                    sceKernelLockMutex(frame_mutex, 1, nullptr);
                    memcpy(raw_stream_buffer + offset, recv_buf + 8, chunk_size);
                    if (offset + chunk_size >= max_bytes - 4096) {
                        new_frame_ready = true;
                    }
                    sceKernelUnlockMutex(frame_mutex, 1);
                }
            }
        } else {
            sceKernelDelayThread(300);
        }
    }

    free(recv_buf);
    return 0;
}

void process_and_send_inputs() {
    SceCtrlData pad;
    sceCtrlPeekBufferPositive(0, &pad, 1);

    VitaInputPacket pkt;
    pkt.magic = 0x45504943;
    pkt.buttons = pad.buttons;
    pkt.lx = pad.lx;
    pkt.ly = pad.ly;
    pkt.rx = pad.rx;
    pkt.ry = pad.ry;

    SceTouchData touch;
    int port = rear_touch_l2r2 ? SCE_TOUCH_PORT_BACK : SCE_TOUCH_PORT_FRONT;
    if (sceTouchPeek(port, &touch, 1) > 0) {
        for (int i = 0; i < touch.reportNum; i++) {
            int x = touch.report[i].x;
            int y = touch.report[i].y;
            if (y < 544) {
                if (x < 960) pkt.buttons |= VITA_BTN_L2;
                else pkt.buttons |= VITA_BTN_R2;
            } else {
                if (x < 960) pkt.buttons |= VITA_BTN_L3;
                else pkt.buttons |= VITA_BTN_R3;
            }
        }
    }

    sceNetSendto(udp_sock, &pkt, sizeof(pkt), 0, (SceNetSockaddr*)&server_addr, sizeof(server_addr));

    if ((pad.buttons & SCE_CTRL_START) && (pad.buttons & SCE_CTRL_SELECT) && (pad.buttons & SCE_CTRL_LTRIGGER)) {
        send_command("CMD:STOP");
        is_streaming = false;
    }
}

void init_vitaGL_texture() {
    size_t max_720p_rgba = STREAM_W * STREAM_H * 4;
    raw_stream_buffer = (uint8_t*)memalign(64, max_720p_rgba);
    display_rgba_buffer = (uint8_t*)memalign(64, max_720p_rgba);
    memset(raw_stream_buffer, 0, max_720p_rgba);
    memset(display_rgba_buffer, 0, max_720p_rgba);

glGenTextures(1, &stream_texture);
glBindTexture(GL_TEXTURE_2D, stream_texture);
glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, STREAM_W, STREAM_H, 0, GL_RGBA, GL_UNSIGNED_BYTE, display_rgba_buffer);
}

void apply_greenvita_theme() {
ImGui::StyleColorsDark();
ImGuiStyle& style = ImGui::GetStyle();
style.WindowRounding = 10.0f;
style.FrameRounding = 6.0f;
style.ChildRounding = 6.0f;
style.ScrollbarRounding = 6.0f;
style.Colors[ImGuiCol_WindowBg] = ImVec4(0.07f, 0.08f, 0.11f, 0.96f);
style.Colors[ImGuiCol_Header] = ImVec4(0.12f, 0.45f, 0.85f, 0.80f);
style.Colors[ImGuiCol_Button] = ImVec4(0.14f, 0.48f, 0.90f, 1.00f);
style.Colors[ImGuiCol_ButtonHovered] = ImVec4(0.20f, 0.58f, 1.00f, 1.00f);
style.Colors[ImGuiCol_FrameBg] = ImVec4(0.12f, 0.14f, 0.19f, 1.00f);
}

void apply_greenvita_theme() {
ImGui::StyleColorsDark();
ImGuiStyle& style = ImGui::GetStyle();
style.WindowRounding = 10.0f;
style.FrameRounding = 6.0f;
style.ChildRounding = 6.0f;
style.ScrollbarRounding = 6.0f;
style.Colors[ImGuiCol_WindowBg] = ImVec4(0.07f, 0.08f, 0.11f, 0.96f);
style.Colors[ImGuiCol_Header] = ImVec4(0.12f, 0.45f, 0.85f, 0.80f);
style.Colors[ImGuiCol_Button] = ImVec4(0.14f, 0.48f, 0.90f, 1.00f);
style.Colors[ImGuiCol_ButtonHovered] = ImVec4(0.20f, 0.58f, 1.00f, 1.00f);
style.Colors[ImGuiCol_FrameBg] = ImVec4(0.12f, 0.14f, 0.19f, 1.00f);
}

vglInitWithCustomThreshold(0, SCREEN_W, SCREEN_H, 0x1800000, 0, 0, 0, SCE_GXM_MULTISAMPLE_NONE);
init_vitaGL_texture();
SceUID net_thid = sceKernelCreateThread("NetVideoThread", network_video_thread, 0x40, 0x10000, 0, 0, nullptr);
sceKernelStartThread(net_thid, 0, nullptr);
ImGui::CreateContext();
ImGuiIO& io = ImGui::GetIO();
io.Fonts->AddFontDefault();
io.Fonts->Build();
ImGui_ImplVitaGL_Init();
ImGui_ImplVitaGL_TouchUsage(true);
ImGui_ImplVitaGL_UseIndirectFrontTouch(true);
ImGui_ImplVitaGL_GamepadUsage(true);
apply_greenvita_theme();
// Se já havia sessão salva, solicita o catálogo da Epic automaticamente
if (epic_logged_in) {
send_command("CMD:CATALOG");
}
int active_tab = 0; // 0 = Biblioteca Epic, 1 = Conta Epic Games, 2 = Qualidade & Rede (720p/15Mbps)
while (app_running) {
glViewport(0, 0, SCREEN_W, SCREEN_H);
glClearColor(0.05f, 0.06f, 0.08f, 1.0f);
glClear(GL_COLOR_BUFFER_BIT);
ImGui_ImplVitaGL_NewFrame();
if (!is_streaming) {
ImGui::SetNextWindowPos(ImVec2(16, 14));
ImGui::SetNextWindowSize(ImVec2(928, 516));
ImGui::Begin("EPIC CLOUD VITA v1.0  |  720p Cloud Streaming", nullptr, ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoCollapse);
// Barra Superior Estilo GreenVita (Status da Conta + Abas)
ImGui::TextColored(epic_logged_in ? ImVec4(0.2f, 1.0f, 0.5f, 1.0f) : ImVec4(1.0f, 0.6f, 0.2f, 1.0f),
"Conta Epic: %s", epic_username);
ImGui::SameLine(340);
if (ImGui::Button("Catalogo de Jogos", ImVec2(180, 34))) active_tab = 0;
ImGui::SameLine();
if (ImGui::Button("Conta Epic Games", ImVec2(180, 34))) active_tab = 1;
ImGui::SameLine();
if (ImGui::Button("Qualidade & Rede", ImVec2(180, 34))) active_tab = 2;
ImGui::Separator();
// ABA 0: CATÁLOGO DE JOGOS DA CONTA EPIC
if (active_tab == 0) {
ImGui::TextColored(ImVec4(0.4f, 0.8f, 1.0f, 1.0f), "Seus Jogos Disponiveis na Epic Games (720p @ %d Mbps):", bitrate_mbps);
ImGui::SameLine(730);
if (ImGui::Button("Atualizar Lista", ImVec2(170, 28))) {
send_command("CMD:CATALOG");
snprintf(status_msg, sizeof(status_msg), "Sincronizando catalogo com servidores Epic...");
}
ImGui::Spacing();
ImGui::BeginChild("CatalogGrid", ImVec2(900, 360), true);
if (!epic_logged_in) {
ImGui::Spacing();
ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.2f, 1.0f), "Voce ainda nao conectou sua conta Epic Games.");
ImGui::Text("Va na aba 'Conta Epic Games' acima para fazer login e carregar seus jogos.");
if (ImGui::Button("Ir para Login Epic Games", ImVec2(260, 45))) active_tab = 1;
} else if (user_catalog.empty()) {
ImGui::Text("Nenhum jogo carregado ainda. Clique em 'Atualizar Lista' ou verifique o servidor.");
} else {
for (size_t i = 0; i < user_catalog.size(); i++) {
if (i % 2 != 0) ImGui::SameLine();
char btn_label[160];
snprintf(btn_label, sizeof(btn_label), "%s\n[Jogar Online - 720p]", user_catalog[i].title.c_str());
if (ImGui::Button(btn_label, ImVec2(432, 68))) {
char launch_cmd[256];
snprintf(launch_cmd, sizeof(launch_cmd), "CMD:START|%d|%d|%s",
bitrate_mbps * 1000, selected_render_mode, user_catalog[i].app_name.c_str());
send_command(launch_cmd);
is_streaming = true;
}
}
}
ImGui::EndChild();
}
// ABA 1: CONTA EPIC GAMES (AUTENTICAÇÃO OAUTH2)
else if (active_tab == 1) {
ImGui::TextColored(ImVec4(0.3f, 0.85f, 1.0f, 1.0f), "Autenticacao Oficial Epic Games Store");
ImGui::Spacing();
ImGui::TextWrapped("1. No navegador do PC ou celular, acesse: epicgames.com");
ImGui::TextWrapped("2. Faca login na sua conta Epic e copie o codigo exibido em 'authorizationCode'.");
ImGui::TextWrapped("3. Cole o codigo abaixo e clique em Conectar:");
ImGui::Spacing();
ImGui::InputText("Authorization Code", epic_auth_code, sizeof(epic_auth_code));
ImGui::Spacing();
if (ImGui::Button("Conectar Conta Epic Games", ImVec2(280, 45))) {
if (strlen(epic_auth_code) > 5) {
char auth_cmd[256];
snprintf(auth_cmd, sizeof(auth_cmd), "CMD:AUTH|%s", epic_auth_code);
send_command(auth_cmd);
snprintf(status_msg, sizeof(status_msg), "Autenticando com os servidores da Epic Games...");
} else {
snprintf(status_msg, sizeof(status_msg), "Insira um Authorization Code valido.");
}
}
ImGui::SameLine();
if (epic_logged_in && ImGui::Button("Desconectar Conta", ImVec2(200, 45))) {
epic_logged_in = false;
snprintf(epic_username, sizeof(epic_username), "Desconectado");
user_catalog.clear();
save_session();
send_command("CMD:LOGOUT");
}
}
// ABA 2: QUALIDADE & REDE (720P, ATÉ 15 MBPS, BGR565 / NV12 BT.709 / RGBA8888)
else if (active_tab == 2) {
ImGui::TextColored(ImVec4(0.3f, 0.85f, 1.0f, 1.0f), "Servidor Cloud & Taxa de Bits (720p Nativo)");
ImGui::InputText("IP do Servidor Cloud", server_ip, sizeof(server_ip));
ImGui::InputInt("Porta UDP", &server_port);
ImGui::SliderInt("Bitrate Maximo (Mbps)", &bitrate_mbps, 2, 15, "%d Mbps");
ImGui::Checkbox("Touch Traseiro como L2/R2/L3/R3 (Desmarque para Touch Frontal)", &rear_touch_l2r2);
ImGui::Spacing();
ImGui::Separator();
ImGui::TextColored(ImVec4(0.3f, 1.0f, 0.6f, 1.0f), "Modo de Renderizacao e Cor (Video Pipeline):");
ImGui::Spacing();
ImGui::RadioButton("Stable (BGR565)", &selected_render_mode, MODE_STABLE_BGR565);
ImGui::TextDisabled("   Proven 16-bit, lower color precision. Ideal para Wi-Fi instavel.");
ImGui::Spacing();
ImGui::RadioButton("Quality with low latency (NV12) [Experimental Default]", &selected_render_mode, MODE_LOW_LATENCY_NV12);
ImGui::TextDisabled("   Direct 4:2:0 YUV with B420 BT.709 limited SDL mode. Melhor equilibrio 720p.");
ImGui::Spacing();
ImGui::RadioButton("High fidelity (RGBA8888)", &selected_render_mode, MODE_HIGH_FIDELITY_RGBA8888);
ImGui::TextDisabled("   32-bit direct RGB, larger textures and potentially higher latency (15 Mbps).");
ImGui::Spacing();
if (ImGui::Button("Salvar Configuracoes", ImVec2(240, 38))) {
save_session();
snprintf(status_msg, sizeof(status_msg), "Configuracoes salvas (720p @ %d Mbps).", bitrate_mbps);
}
}
// Rodapé de Status
ImGui::SetCursorPosY(482);
ImGui::Separator();
ImGui::TextColored(ImVec4(0.7f, 0.8f, 0.9f, 1.0f), "Status: %s", status_msg);
ImGui::End();
} else {
process_and_send_inputs();
if (new_frame_ready) {
sceKernelLockMutex(frame_mutex, 1, nullptr);
glBindTexture(GL_TEXTURE_2D, stream_texture);
if (selected_render_mode == MODE_STABLE_BGR565) {
glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, STREAM_W, STREAM_H, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, raw_stream_buffer);
} else if (selected_render_mode == MODE_LOW_LATENCY_NV12) {
convert_nv12_bt709_to_rgba(raw_stream_buffer, display_rgba_buffer, STREAM_W, STREAM_H);
glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, STREAM_W, STREAM_H, GL_RGBA, GL_UNSIGNED_BYTE, display_rgba_buffer);
} else {
glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, STREAM_W, STREAM_H, GL_RGBA, GL_UNSIGNED_BYTE, raw_stream_buffer);
}
new_frame_ready = false;
sceKernelUnlockMutex(frame_mutex, 1);
}
// Escala o vídeo 720p (1280x720) perfeitamente para a tela do Vita (960x544) via GPU vitaGL
ImGui::SetNextWindowPos(ImVec2(0, 0));
ImGui::SetNextWindowSize(ImVec2(SCREEN_W, SCREEN_H));
ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
ImGui::Begin("GameStream", nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoInputs);
ImGui::Image((void*)(intptr_t)stream_texture, ImVec2(SCREEN_W, SCREEN_H));
ImGui::End();
ImGui::PopStyleVar();
}
ImGui::Render();
ImGui_ImplVitaGL_RenderDrawData(ImGui::GetDrawData());
vglSwapBuffers(GL_FALSE);
}
return 0;
}
