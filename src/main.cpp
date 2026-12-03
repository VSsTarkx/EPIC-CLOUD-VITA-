#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/ctrl.h>
#include <psp2/touch.h>
#include <psp2/power.h>
#include <psp2/net/net.h>
#include <psp2/net/netctl.h>
#include <psp2/sysmodule.h>
#include <psp2/videodec.h>
#include <vitaGL.h>
#include <imgui_vita.h>

#include <cstring>
#include <cstdlib>
#include <cstdio>
#include <atomic>
#include <vector>

// Configurações Globais
#define SCREEN_W 960
#define SCREEN_H 544
#define MAX_UDP_PACKET 65507

char server_ip[64] = "192.168.1.100";
int server_port = 5000;
int bitrate_kbps = 4500;
bool rear_touch_l2r2 = true;

std::atomic<bool> is_streaming(false);
std::atomic<bool> app_running(true);

int udp_sock = -1;
SceNetSockaddrIn server_addr;

// Buffers de Vídeo
GLuint stream_texture;
uint8_t* frame_rgb_buffer = nullptr;
std::atomic<bool> new_frame_ready(false);
SceUID frame_mutex;

// Estrutura do Pacote de Controle enviado ao Servidor
#pragma pack(push, 1)
struct VitaInputPacket {
    uint32_t magic;      // 0x45504943 ("EPIC")
    uint32_t buttons;    // Botões físicos + virtuais (L2/R2/L3/R3)
    uint8_t lx, ly;      // Analógico Esquerdo
    uint8_t rx, ry;      // Analógico Direito
};
#pragma pack(pop)

// Mapeamento de botões virtuais extra
enum ExtraButtons {
    VITA_BTN_L2 = (1 << 24),
    VITA_BTN_R2 = (1 << 25),
    VITA_BTN_L3 = (1 << 26),
    VITA_BTN_R3 = (1 << 27)
};

void init_network() {
    sceSysmoduleLoadModule(SCE_SYSMODULE_NET);
    SceNetInitParam netInitParam;
    int size = 2 * 1024 * 1024;
    netInitParam.memory = malloc(size);
    netInitParam.size = size;
    netInitParam.flags = 0;
    sceNetInit(&netInitParam);
    sceNetCtlInit();

    udp_sock = sceNetSocket("EpicStreamUDP", SCE_NET_AF_INET, SCE_NET_SOCK_DGRAM, SCE_NET_IPPROTO_UDP);
    
    // Socket não-bloqueante para leitura rápida
    int nonblock = 1;
    sceNetSetsockopt(udp_sock, SCE_NET_SOL_SOCKET, SCE_NET_SO_NBIO, &nonblock, sizeof(nonblock));

    // Aumenta buffer de recepção UDP para evitar perda de frames
    int rcvbuf = 512 * 1024;
    sceNetSetsockopt(udp_sock, SCE_NET_SOL_SOCKET, SCE_NET_SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
}

void send_command(const char* cmd) {
    memset(&server_addr, 0, sizeof(server_addr));
    server_addr.sin_family = SCE_NET_AF_INET;
    server_addr.sin_port = sceNetHtons(server_port);
    sceNetInetPton(SCE_NET_AF_INET, server_ip, &server_addr.sin_addr);

    sceNetSendto(udp_sock, cmd, strlen(cmd), 0, (SceNetSockaddr*)&server_addr, sizeof(server_addr));
}

// Thread dedicada para receber pacotes de vídeo da rede
int network_video_thread(SceSize args, void* argp) {
    uint8_t* recv_buf = (uint8_t*)malloc(MAX_UDP_PACKET);
    SceNetSockaddrIn from_addr;
    unsigned int from_len = sizeof(from_addr);

    while (app_running) {
        if (!is_streaming) {
            sceKernelDelayThread(10000); // 10ms idle
            continue;
        }

        int len = sceNetRecvfrom(udp_sock, recv_buf, MAX_UDP_PACKET, 0, (SceNetSockaddr*)&from_addr, &from_len);
        if (len > 8) {
            // Cabeçalho simples: [uint32_t offset][uint32_t chunk_size][dados RGB565/JPEG/H264]
            uint32_t offset = *(uint32_t*)(recv_buf);
            uint32_t chunk_size = *(uint32_t*)(recv_buf + 4);

            if (offset + chunk_size <= (SCREEN_W * SCREEN_H * 2)) {
                sceKernelLockMutex(frame_mutex, 1, nullptr);
                memcpy(frame_rgb_buffer + offset, recv_buf + 8, chunk_size);
                // Se for o último pedaço do frame (final da tela)
                if (offset + chunk_size >= (SCREEN_W * SCREEN_H * 2) - 2048) {
                    new_frame_ready = true;
                }
                sceKernelUnlockMutex(frame_mutex, 1);
            }
        } else {
            sceKernelDelayThread(500); // 0.5ms yield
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

    // Mapeia Touch Traseiro para L2 / R2 / L3 / R3
    SceTouchData touch;
    int port = rear_touch_l2r2 ? SCE_TOUCH_PORT_BACK : SCE_TOUCH_PORT_FRONT;
    if (sceTouchPeek(port, &touch, 1) > 0) {
        for (int i = 0; i < touch.reportNum; i++) {
            int x = touch.report[i].x; // 0 a 1920
            int y = touch.report[i].y; // 0 a 1088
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

    // Atalho START + SELECT + L encerra o stream
    if ((pad.buttons & SCE_CTRL_START) && (pad.buttons & SCE_CTRL_SELECT) && (pad.buttons & SCE_CTRL_LTRIGGER)) {
        send_command("CMD:STOP");
        is_streaming = false;
    }
}

void init_vitaGL_texture() {
    frame_rgb_buffer = (uint8_t*)memalign(64, SCREEN_W * SCREEN_H * 2);
    memset(frame_rgb_buffer, 0, SCREEN_W * SCREEN_H * 2);

    glGenTextures(1, &stream_texture);
    glBindTexture(GL_TEXTURE_2D, stream_texture);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    // RGB565 reduz pela metade a largura de banda na rede mantendo ótima qualidade no OLED/LCD do Vita
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB, SCREEN_W, SCREEN_H, 0, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, frame_rgb_buffer);
}

int main(int argc, char* argv[]) {
    // Ativa clock máximo para decodificação e rede sem engasgos
    scePowerSetArmClockFrequency(444);
    scePowerSetBusClockFrequency(222);
    scePowerSetGpuClockFrequency(222);
    scePowerSetGpuXbarClockFrequency(166);

    sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG);
    sceTouchSetSamplingState(SCE_TOUCH_PORT_FRONT, SCE_TOUCH_SAMPLING_STATE_START);
    sceTouchSetSamplingState(SCE_TOUCH_PORT_BACK, SCE_TOUCH_SAMPLING_STATE_START);

    init_network();
    frame_mutex = sceKernelCreateMutex("FrameMutex", 0, 0, nullptr);

    // Inicializa vitaGL
    vglInitExtended(0, SCREEN_W, SCREEN_H, 0x1800000, SCE_GXM_MULTISAMPLE_NONE);
    init_vitaGL_texture();

    // Inicia Thread de Rede em segundo plano
    SceUID net_thid = sceKernelCreateThread("NetVideoThread", network_video_thread, 0x40, 0x10000, 0, 0, nullptr);
    sceKernelStartThread(net_thid, 0, nullptr);

    // Inicializa ImGui
    ImGui::CreateContext();
    ImGui_ImplVitaGL_Init();
    ImGui_ImplVitaGL_TouchUsage(true);
    ImGui_ImplVitaGL_UseIndirectFrontTouch(true);
    ImGui_ImplVitaGL_GamepadUsage(true);
    
    // Estilo visual escuro moderno (estilo Epic Games Store)
    ImGui::StyleColorsDark();
    ImGuiStyle& style = ImGui::GetStyle();
    style.WindowRounding = 8.0f;
    style.FrameRounding = 5.0f;

    const char* epic_games[] = {
        "Fortnite (Cloud)",
        "Rocket League (Cloud)",
        "Fall Guys (Cloud)",
        "Genshin Impact (Cloud)",
        "Grand Theft Auto V (Cloud)",
        "Modo Desktop / Launcher Epic"
    };

    while (app_running) {
        ImGui_ImplVitaGL_NewFrame();

        if (!is_streaming) {
            ImGui::SetNextWindowPos(ImVec2(30, 25));
            ImGui::SetNextWindowSize(ImVec2(900, 494));
            ImGui::Begin("EPIC GAMES CLOUD - PS VITA (vitaGL Engine)", nullptr, ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoCollapse);

            ImGui::TextColored(ImVec4(0.2f, 0.7f, 1.0f, 1.0f), "Conexao com Servidor Cloud / PC Host");
            ImGui::InputText("IP do Servidor", server_ip, sizeof(server_ip));
            ImGui::InputInt("Porta UDP", &server_port);
            ImGui::SliderInt("Bitrate (Kbps)", &bitrate_kbps, 1500, 8000);
            ImGui::Checkbox("Usar Touch Traseiro para L2/R2/L3/R3 (Desmarque para Touch Frontal)", &rear_touch_l2r2);

            ImGui::Separator();
            ImGui::TextColored(ImVec4(0.2f, 1.0f, 0.5f, 1.0f), "Biblioteca Epic Games (Selecione para Iniciar):");
            ImGui::Spacing();

            for (int i = 0; i < 6; i++) {
                if (i % 2 != 0) ImGui::SameLine();
                if (ImGui::Button(epic_games[i], ImVec2(425, 55))) {
                    char launch_msg[128];
                    snprintf(launch_msg, sizeof(launch_msg), "CMD:START|%d|%s", bitrate_kbps, epic_games[i]);
                    send_command(launch_msg);
                    is_streaming = true;
                }
            }

            ImGui::Spacing();
            ImGui::Separator();
            ImGui::TextDisabled("Durante o jogo: Pressione START + SELECT + L para voltar ao menu.");
            ImGui::End();
        } else {
            process_and_send_inputs();

            // Atualiza textura OpenGL via vitaGL se chegou um frame novo
            if (new_frame_ready) {
                sceKernelLockMutex(frame_mutex, 1, nullptr);
                glBindTexture(GL_TEXTURE_2D, stream_texture);
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, SCREEN_W, SCREEN_H, GL_RGB, GL_UNSIGNED_SHORT_5_6_5, frame_rgb_buffer);
                new_frame_ready = false;
                sceKernelUnlockMutex(frame_mutex, 1);
            }

            // Desenha o jogo em tela cheia sem bordas
            ImGui::SetNextWindowPos(ImVec2(0, 0));
            ImGui::SetNextWindowSize(ImVec2(SCREEN_W, SCREEN_H));
            ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
            ImGui::Begin("GameStream", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoInputs);
            ImGui::Image((void*)(intptr_t)stream_texture, ImVec2(SCREEN_W, SCREEN_H));
            ImGui::End();
            ImGui::PopStyleVar();
        }

        glViewport(0, 0, SCREEN_W, SCREEN_H);
glClearColor(0.05f, 0.05f, 0.07f, 1.0f);
glClear(GL_COLOR_BUFFER_BIT);
ImGui::Render();
ImGui_ImplVitaGL_RenderDrawData(ImGui::GetDrawData());
vglSwapBuffers(GL_FALSE);
}
vglEnd();
return 0;
}
