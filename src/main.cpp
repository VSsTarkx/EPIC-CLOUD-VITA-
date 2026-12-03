#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/modulemgr.h>
#include <psp2/ctrl.h>
#include <psp2/touch.h>
#include <psp2/power.h>
#include <psp2/audioout.h>
#include <psp2/apputil.h>
#include <psp2/ime_dialog.h>
#include <psp2/net/net.h>
#include <psp2/net/netctl.h>
#include <psp2/sysmodule.h>
#include <psp2/io/fcntl.h>
#include <psp2/io/stat.h>
#include <vitaGL.h>

#include <malloc.h>
#include <cstring>
#include <cstdlib>
#include <cstdio>
#include <atomic>
#include <vector>
#include <string>

#define SCREEN_W 960
#define SCREEN_H 544
#define STREAM_W 1280
#define STREAM_H 720
#define MAX_UDP_PACKET 65507

enum RenderMode {
    MODE_STABLE_BGR565 = 0,
    MODE_LOW_LATENCY_NV12 = 1,
    MODE_HIGH_FIDELITY_RGBA8888 = 2
};

char server_ip[64] = "192.168.1.100";
int server_port = 5000;
int bitrate_mbps = 10;
int selected_render_mode = MODE_LOW_LATENCY_NV12;
bool rear_touch_l2r2 = true;

char epic_auth_code[128] = "";
char epic_username[64] = "Desconectado";
bool epic_logged_in = false;
char status_msg[128] = "Use L1/R1 (ou toque) nas abas. Gere um QR Code em CONTA EPIC.";

// Dados do QR Code recebido da Epic Games
bool qr_ready = false;
int qr_size = 0;
char qr_user_code[32] = "";
char qr_matrix_bits[4096] = "";

struct EpicGameItem {
    std::string title;
    std::string app_name;
};
std::vector<EpicGameItem> user_catalog;

std::atomic<bool> is_streaming(false);
std::atomic<bool> app_running(true);

int udp_sock = -1;
int audio_port = -1;
SceNetSockaddrIn server_addr;

GLuint stream_texture;
uint8_t* raw_stream_buffer = nullptr;
uint8_t* display_rgba_buffer = nullptr;
std::atomic<bool> new_frame_ready(false);
SceUID frame_mutex;

bool ime_active = false;
int ime_target_field = 0;
uint16_t ime_title[64];
uint16_t ime_initial[128];
uint16_t ime_output[128];

#pragma pack(push, 1)
struct VitaInputPacket {
    uint32_t magic;
    uint32_t buttons;
    uint8_t lx, ly;
    uint8_t rx, ry;
};
#pragma pack(pop)

enum ExtraButtons {
    VITA_BTN_L2 = (1 << 24),
    VITA_BTN_R2 = (1 << 25),
    VITA_BTN_L3 = (1 << 26),
    VITA_BTN_R3 = (1 << 27)
};

static const uint8_t font8x8[96][8] = {
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00},{0x18,0x3C,0x3C,0x18,0x18,0x00,0x18,0x00},
    {0x36,0x36,0x00,0x00,0x00,0x00,0x00,0x00},{0x36,0x36,0x7F,0x36,0x7F,0x36,0x36,0x00},
    {0x0C,0x3E,0x03,0x1E,0x30,0x1F,0x0C,0x00},{0x00,0x63,0x33,0x18,0x0C,0x66,0x63,0x00},
    {0x1C,0x36,0x1C,0x6E,0x3B,0x33,0x6E,0x00},{0x06,0x06,0x03,0x00,0x00,0x00,0x00,0x00},
    {0x18,0x0C,0x06,0x06,0x06,0x0C,0x18,0x00},{0x06,0x0C,0x18,0x18,0x18,0x0C,0x06,0x00},
    {0x00,0x66,0x3C,0xFF,0x3C,0x66,0x00,0x00},{0x00,0x0C,0x0C,0x3F,0x0C,0x0C,0x00,0x00},
    {0x00,0x00,0x00,0x00,0x00,0x0C,0x0C,0x06},{0x00,0x00,0x00,0x3F,0x00,0x00,0x00,0x00},
    {0x00,0x00,0x00,0x00,0x00,0x0C,0x0C,0x00},{0x60,0x30,0x18,0x0C,0x06,0x03,0x01,0x00},
    {0x3E,0x63,0x73,0x7B,0x6F,0x67,0x3E,0x00},{0x0C,0x0E,0x0C,0x0C,0x0C,0x0C,0x3F,0x00},
    {0x1E,0x33,0x30,0x1C,0x06,0x33,0x3F,0x00},{0x1E,0x33,0x30,0x1C,0x30,0x33,0x1E,0x00},
    {0x38,0x3C,0x36,0x33,0x7F,0x30,0x78,0x00},{0x3F,0x03,0x1F,0x30,0x30,0x33,0x1E,0x00},
    {0x1C,0x06,0x03,0x1F,0x33,0x33,0x1E,0x00},{0x3F,0x33,0x30,0x18,0x0C,0x0C,0x0C,0x00},
    {0x1E,0x33,0x33,0x1E,0x33,0x33,0x1E,0x00},{0x1E,0x33,0x33,0x3E,0x30,0x18,0x0E,0x00},
    {0x00,0x0C,0x0C,0x00,0x00,0x0C,0x0C,0x00},{0x00,0x0C,0x0C,0x00,0x00,0x0C,0x0C,0x06},
    {0x18,0x0C,0x06,0x03,0x06,0x0C,0x18,0x00},{0x00,0x00,0x3F,0x00,0x00,0x3F,0x00,0x00},
    {0x06,0x0C,0x18,0x30,0x18,0x0C,0x06,0x00},{0x1E,0x33,0x30,0x18,0x0C,0x00,0x0C,0x00},
    {0x3E,0x63,0x7B,0x7B,0x7B,0x03,0x1E,0x00},{0x0C,0x1E,0x33,0x33,0x3F,0x33,0x33,0x00},
    {0x3F,0x66,0x66,0x3E,0x66,0x66,0x3F,0x00},{0x3C,0x66,0x03,0x03,0x03,0x66,0x3C,0x00},
    {0x1F,0x36,0x66,0x66,0x66,0x36,0x1F,0x00},{0x7F,0x46,0x16,0x1E,0x16,0x46,0x7F,0x00},
    {0x7F,0x46,0x16,0x1E,0x16,0x06,0x0F,0x00},{0x3C,0x66,0x03,0x03,0x73,0x66,0x7C,0x00},
    {0x33,0x33,0x33,0x3F,0x33,0x33,0x33,0x00},{0x1E,0x0C,0x0C,0x0C,0x0C,0x0C,0x1E,0x00},
    {0x78,0x30,0x30,0x30,0x33,0x33,0x1E,0x00},{0x67,0x66,0x36,0x1E,0x36,0x66,0x67,0x00},
    {0x0F,0x06,0x06,0x06,0x46,0x66,0x7F,0x00},{0x63,0x77,0x7F,0x7F,0x6B,0x63,0x63,0x00},
    {0x63,0x67,0x6F,0x7B,0x73,0x63,0x63,0x00},{0x1C,0x36,0x63,0x63,0x63,0x36,0x1C,0x00},
    {0x3F,0x66,0x66,0x3E,0x06,0x06,0x0F,0x00},{0x1E,0x33,0x33,0x33,0x3B,0x1E,0x38,0x00},
    {0x3F,0x66,0x66,0x3E,0x36,0x66,0x67,0x00},{0x1E,0x33,0x07,0x0E,0x38,0x33,0x1E,0x00},
    {0x3F,0x2D,0x0C,0x0C,0x0C,0x0C,0x1E,0x00},{0x33,0x33,0x33,0x33,0x33,0x33,0x3F,0x00},
    {0x33,0x33,0x33,0x33,0x33,0x1E,0x0C,0x00},{0x63,0x63,0x63,0x6B,0x7F,0x77,0x63,0x00},
    {0x63,0x63,0x36,0x1C,0x1C,0x36,0x63,0x00},{0x33,0x33,0x33,0x1E,0x0C,0x0C,0x1E,0x00},
    {0x7F,0x61,0x30,0x18,0x0C,0x46,0x7F,0x00},{0x1E,0x06,0x06,0x06,0x06,0x06,0x1E,0x00},
    {0x03,0x06,0x0C,0x18,0x30,0x60,0x40,0x00},{0x1E,0x18,0x18,0x18,0x18,0x18,0x1E,0x00},
    {0x08,0x1C,0x36,0x63,0x00,0x00,0x00,0x00},{0x00,0x00,0x00,0x00,0x00,0x00,0x00,0xFF},
    {0x0C,0x0C,0x18,0x00,0x00,0x00,0x00,0x00},{0x00,0x00,0x1E,0x30,0x3E,0x33,0x6E,0x00},
    {0x07,0x06,0x06,0x3E,0x66,0x66,0x3B,0x00},{0x00,0x00,0x1E,0x33,0x03,0x33,0x1E,0x00},
    {0x38,0x30,0x30,0x3e,0x33,0x33,0x6E,0x00},{0x00,0x00,0x1E,0x33,0x3f,0x03,0x1E,0x00},
    {0x1C,0x36,0x06,0x0f,0x06,0x06,0x0F,0x00},{0x00,0x00,0x6E,0x33,0x33,0x3E,0x30,0x1F},
    {0x07,0x06,0x36,0x6E,0x66,0x66,0x67,0x00},{0x0C,0x00,0x0E,0x0C,0x0C,0x0C,0x1E,0x00},
    {0x30,0x00,0x30,0x30,0x30,0x33,0x33,0x1E},{0x07,0x06,0x66,0x36,0x1E,0x36,0x67,0x00},
    {0x0E,0x0C,0x0C,0x0C,0x0C,0x0C,0x1E,0x00},{0x00,0x00,0x33,0x7F,0x7F,0x6B,0x63,0x00},
    {0x00,0x00,0x1F,0x33,0x33,0x33,0x33,0x00},{0x00,0x00,0x1E,0x33,0x33,0x33,0x1E,0x00},
    {0x00,0x00,0x3B,0x66,0x66,0x3E,0x06,0x0F},{0x00,0x00,0x6E,0x33,0x33,0x3E,0x30,0x78},
    {0x00,0x00,0x3B,0x6E,0x66,0x06,0x0F,0x00},{0x00,0x00,0x3E,0x03,0x1E,0x30,0x1F,0x00},
    {0x08,0x0C,0x3E,0x0C,0x0C,0x2C,0x18,0x00},{0x00,0x00,0x33,0x33,0x33,0x33,0x6E,0x00},
    {0x00,0x00,0x33,0x33,0x33,0x1E,0x0C,0x00},{0x00,0x00,0x63,0x6B,0x7F,0x7F,0x36,0x00},
    {0x00,0x00,0x63,0x36,0x1C,0x36,0x63,0x00},{0x00,0x00,0x33,0x33,0x33,0x3E,0x30,0x1F},
    {0x00,0x00,0x3F,0x19,0x0C,0x26,0x3F,0x00},{0x38,0x0C,0x0C,0x07,0x0C,0x0C,0x38,0x00},
    {0x18,0x18,0x18,0x00,0x18,0x18,0x18,0x00},{0x07,0x0C,0x0C,0x38,0x0C,0x0C,0x07,0x00},
    {0x6E,0x3B,0x00,0x00,0x00,0x00,0x00,0x00},{0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00}
};

void draw_rect(float x, float y, float w, float h, float r, float g, float b, float a = 1.0f) {
    glDisable(GL_TEXTURE_2D);
    glColor4f(r, g, b, a);
    glBegin(GL_QUADS);
    glVertex2f(x, y);
    glVertex2f(x + w, y);
    glVertex2f(x + w, y + h);
    glVertex2f(x, y + h);
    glEnd();
}

void draw_text(float x, float y, float scale, float r, float g, float b, const char* text) {
    glDisable(GL_TEXTURE_2D);
    glColor4f(r, g, b, 1.0f);
    glBegin(GL_QUADS);
    float cx = x;
    for (const char* p = text; *p; p++) {
        unsigned char c = (unsigned char)(*p);
        if (c < 32 || c > 127) c = '?';
        const uint8_t* glyph = font8x8[c - 32];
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

// Renderiza o QR Code nítido na tela do PS Vita
void draw_qr_code(float x, float y, float box_size) {
    if (!qr_ready || qr_size <= 0) return;
    // Fundo branco com margem para leitura fácil pela câmera do celular
    draw_rect(x - 10, y - 10, box_size + 20, box_size + 20, 1.0f, 1.0f, 1.0f);

    float cell = box_size / (float)qr_size;
    glDisable(GL_TEXTURE_2D);
    glColor4f(0.0f, 0.0f, 0.0f, 1.0f);
    glBegin(GL_QUADS);
    for (int r = 0; r < qr_size; r++) {
        for (int c = 0; c < qr_size; c++) {
            int idx = r * qr_size + c;
            if (qr_matrix_bits[idx] == '1') {
                float px = x + c * cell;
                float py = y + r * cell;
                glVertex2f(px, py);
                glVertex2f(px + cell, py);
                glVertex2f(px + cell, py + cell);
                glVertex2f(px, py + cell);
            }
        }
    }
    glEnd();
}

void open_vita_keyboard(int field, const char* title, const char* initial_text) {
    ime_target_field = field;
    memset(ime_title, 0, sizeof(ime_title));
    memset(ime_initial, 0, sizeof(ime_initial));
    memset(ime_output, 0, sizeof(ime_output));

    for (size_t i = 0; i < strlen(title) && i < 63; i++) ime_title[i] = (uint16_t)title[i];
    for (size_t i = 0; i < strlen(initial_text) && i < 127; i++) ime_initial[i] = (uint16_t)initial_text[i];

    SceImeDialogParam param;
    sceImeDialogParamInit(&param);
    param.supportedLanguages = 0;
    param.languagesForced = SCE_FALSE;
    param.type = SCE_IME_TYPE_BASIC_LATIN;
    param.option = 0;
    param.title = ime_title;
    param.maxTextLength = 120;
    param.initialText = ime_initial;
    param.inputTextBuffer = ime_output;

    if (sceImeDialogInit(&param) >= 0) {
        ime_active = true;
    }
}

void update_vita_keyboard() {
    if (!ime_active) return;
    SceCommonDialogStatus status = sceImeDialogGetStatus();
    if (status == SCE_COMMON_DIALOG_STATUS_FINISHED) {
        SceImeDialogResult result;
        memset(&result, 0, sizeof(result));
        sceImeDialogGetResult(&result);
        if (result.button == SCE_IME_DIALOG_BUTTON_ENTER) {
            char utf8_buf[128] = {0};
            for (int i = 0; i < 127 && ime_output[i] != 0; i++) {
                utf8_buf[i] = (char)(ime_output[i] & 0xFF);
            }
if (ime_target_field == 1) snprintf(epic_auth_code, sizeof(epic_auth_code), "%s", utf8_buf);
if (ime_target_field == 2) snprintf(server_ip, sizeof(server_ip), "%s", utf8_buf);
}
sceImeDialogTerm();
ime_active = false;
}
}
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
int size = 2 * 1024 * 1024;
netInitParam.memory = malloc(size);
netInitParam.size = size;
netInitParam.flags = 0;
sceNetInit(&netInitParam);
sceNetCtlInit();
udp_sock = sceNetSocket("EpicStreamUDP", SCE_NET_AF_INET, SCE_NET_SOCK_DGRAM, SCE_NET_IPPROTO_UDP);
int nonblock = 1;
sceNetSetsockopt(udp_sock, SCE_NET_SOL_SOCKET, SCE_NET_SO_NBIO, &nonblock, sizeof(nonblock));
int rcvbuf = 1024 * 1024;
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
return STREAM_W * STREAM_H * 4;
}
int network_video_thread(SceSize args, void* argp) {
uint8_t* recv_buf = (uint8_t*)malloc(MAX_UDP_PACKET);
SceNetSockaddrIn from_addr;
unsigned int from_len = sizeof(from_addr);
while (app_running) {
int len = sceNetRecvfrom(udp_sock, recv_buf, MAX_UDP_PACKET, 0, (SceNetSockaddr*)&from_addr, &from_len);
if (len > 0) {
// Pacote de Áudio Estéreo PCM 48kHz
if (is_streaming && len == 4 + 4096 && memcmp(recv_buf, "AUD:", 4) == 0) {
if (audio_port >= 0) {
sceAudioOutOutput(audio_port, recv_buf + 4);
}
continue;
}
// Pacote de QR Code gerado pela API da Epic Games
if (len > 7 && memcmp(recv_buf, "QRDATA:", 7) == 0) {
recv_buf[len] = '\0';
char* payload = (char*)(recv_buf + 7);
int parsed_size = 0;
if (sscanf(payload, "%31[^|]|%d|%4095s", qr_user_code, &parsed_size, qr_matrix_bits) == 3) {
qr_size = parsed_size;
qr_ready = true;
snprintf(status_msg, sizeof(status_msg), "Escaneie o QR Code com o celular! Codigo: %s", qr_user_code);
}
continue;
}
if (len > 5 && memcmp(recv_buf, "AUTH:", 5) == 0) {
recv_buf[len] = '\0';
char* resp = (char*)(recv_buf + 5);
if (strncmp(resp, "OK|", 3) == 0) {
snprintf(epic_username, sizeof(epic_username), "%s", resp + 3);
epic_logged_in = true;
qr_ready = false;
snprintf(status_msg, sizeof(status_msg), "Conectado como %s! Carregando catalogo...", epic_username);
save_session();
send_command("CMD:CATALOG");
} else {
snprintf(status_msg, sizeof(status_msg), "Falha login Epic: %s", resp);
}
continue;
}
if (len > 8 && memcmp(recv_buf, "CATALOG:", 8) == 0) {
recv_buf[len] = '\0';
parse_catalog_packet((char*)(recv_buf + 8));
snprintf(status_msg, sizeof(status_msg), "Catalogo sincronizado: %d jogos disponiveis.", (int)user_catalog.size());
continue;
}
if (is_streaming && len > 8) {
uint32_t offset = (uint32_t)(recv_buf);
uint32_t chunk_size = (uint32_t)(recv_buf + 4);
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
sceKernelDelayThread(400);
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
int main(int argc, char* argv[]) {
SceAppUtilInitParam initParam;
SceAppUtilBootParam bootParam;
memset(&initParam, 0, sizeof(SceAppUtilInitParam));
memset(&bootParam, 0, sizeof(SceAppUtilBootParam));
sceAppUtilInit(&initParam, &bootParam);
scePowerSetArmClockFrequency(444);
scePowerSetBusClockFrequency(222);
scePowerSetGpuClockFrequency(222);
scePowerSetGpuXbarClockFrequency(166);
sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG);
sceTouchSetSamplingState(SCE_TOUCH_PORT_FRONT, SCE_TOUCH_SAMPLING_STATE_START);
sceTouchSetSamplingState(SCE_TOUCH_PORT_BACK, SCE_TOUCH_SAMPLING_STATE_START);
// Inicializa saída de áudio nativa do PS Vita (48kHz Estéreo, 1024 samples)
audio_port = sceAudioOutOpenPort(SCE_AUDIO_OUT_PORT_TYPE_BGM, 1024, 48000, SCE_AUDIO_OUT_MODE_STEREO);
int vols[2] = {32767, 32767};
sceAudioOutSetVolume(audio_port, (SceAudioOutChannelFlag)(SCE_AUDIO_VOLUME_FLAG_L_CH | SCE_AUDIO_VOLUME_FLAG_R_CH), vols);
load_session();
init_network();
frame_mutex = sceKernelCreateMutex("FrameMutex", 0, 0, nullptr);
vglInit(0x1000000);
init_vitaGL_texture();
glMatrixMode(GL_PROJECTION);
glLoadIdentity();
glOrtho(0, SCREEN_W, SCREEN_H, 0, -1, 1);
glMatrixMode(GL_MODELVIEW);
glLoadIdentity();
SceUID net_thid = sceKernelCreateThread("NetVideoThread", network_video_thread, 0x40, 0x10000, 0, 0, nullptr);
sceKernelStartThread(net_thid, 0, nullptr);
if (epic_logged_in) {
send_command("CMD:CATALOG");
}
int active_tab = 1; // Inicia na aba Conta Epic para facilitar o login QR Code
int cursor_idx = 0;
uint32_t old_buttons = 0;
while (app_running) {
update_vita_keyboard();
glViewport(0, 0, SCREEN_W, SCREEN_H);
glClearColor(0.06f, 0.08f, 0.12f, 1.0f);
glClear(GL_COLOR_BUFFER_BIT);
if (!is_streaming) {
SceCtrlData pad;
sceCtrlPeekBufferPositive(0, &pad, 1);
uint32_t pressed = pad.buttons & ~old_buttons;
old_buttons = pad.buttons;
// Suporte a Toque Frontal nas Abas Superiores
SceTouchData f_touch;
if (!ime_active && sceTouchPeek(SCE_TOUCH_PORT_FRONT, &f_touch, 1) > 0 && f_touch.reportNum > 0) {
int tx = f_touch.report[0].x / 2;
int ty = f_touch.report[0].y / 2;
if (ty >= 10 && ty <= 55) {
if (tx >= 350 && tx <= 530) { active_tab = 0; cursor_idx = 0; }
else if (tx >= 545 && tx <= 735) { active_tab = 1; cursor_idx = 0; }
else if (tx >= 750 && tx <= 940) { active_tab = 2; cursor_idx = 0; }
}
}
if (!ime_active) {
if (pressed & SCE_CTRL_LTRIGGER) {
active_tab = (active_tab + 2) % 3;
cursor_idx = 0;
}
if (pressed & SCE_CTRL_RTRIGGER) {
active_tab = (active_tab + 1) % 3;
cursor_idx = 0;
}
if (pressed & SCE_CTRL_DOWN) cursor_idx++;
if (pressed & SCE_CTRL_UP && cursor_idx > 0) cursor_idx--;
}
// Cabeçalho
draw_rect(0, 0, SCREEN_W, 64, 0.09f, 0.12f, 0.18f);
draw_text(20, 14, 2.2f, 0.2f, 0.8f, 1.0f, "EPIC CLOUD VITA");
draw_text(20, 42, 1.4f, epic_logged_in ? 0.2f : 1.0f, epic_logged_in ? 1.0f : 0.7f, 0.3f, epic_username);
draw_rect(350, 12, 180, 40, active_tab == 0 ? 0.15f : 0.10f, active_tab == 0 ? 0.55f : 0.14f, active_tab == 0 ? 0.95f : 0.22f);
draw_text(368, 25, 1.6f, 1, 1, 1, "CATALOGO");
draw_rect(545, 12, 190, 40, active_tab == 1 ? 0.15f : 0.10f, active_tab == 1 ? 0.55f : 0.14f, active_tab == 1 ? 0.95f : 0.22f);
draw_text(560, 25, 1.6f, 1, 1, 1, "CONTA EPIC");
draw_rect(750, 12, 190, 40, active_tab == 2 ? 0.15f : 0.10f, active_tab == 2 ? 0.55f : 0.14f, active_tab == 2 ? 0.95f : 0.22f);
draw_text(765, 25, 1.6f, 1, 1, 1, "QUALIDADE");
// ABA 0: CATÁLOGO DE JOGOS
if (active_tab == 0) {
char header_info[96];
snprintf(header_info, sizeof(header_info), "BIBLIOTECA EPIC GAMES (720P @ %d MBPS) - [QUADRADO] ATUALIZAR", bitrate_mbps);
draw_text(24, 82, 1.5f, 0.5f, 0.85f, 1.0f, header_info);
if (pressed & SCE_CTRL_SQUARE) {
send_command("CMD:CATALOG");
snprintf(status_msg, sizeof(status_msg), "Sincronizando catalogo com servidores Epic...");
}
if (!epic_logged_in) {
draw_rect(24, 120, 912, 140, 0.11f, 0.14f, 0.20f);
draw_text(44, 145, 1.8f, 1.0f, 0.8f, 0.2f, "Nenhuma conta Epic Games conectada!");
draw_text(44, 180, 1.5f, 0.9f, 0.9f, 0.9f, "Va na aba CONTA EPIC e gere o QR Code para entrar pelo celular.");
} else if (user_catalog.empty()) {
draw_rect(24, 120, 912, 100, 0.11f, 0.14f, 0.20f);
draw_text(44, 155, 1.6f, 0.9f, 0.9f, 0.9f, "Catalogo vazio ou aguardando servidor. Aperte QUADRADO.");
} else {
if (cursor_idx >= (int)user_catalog.size()) cursor_idx = (int)user_catalog.size() - 1;
for (size_t i = 0; i < user_catalog.size() && i < 6; i++) {
float y = 115.0f + i * 62.0f;
bool sel = ((int)i == cursor_idx);
draw_rect(24, y, 912, 52, sel ? 0.16f : 0.11f, sel ? 0.48f : 0.14f, sel ? 0.88f : 0.20f);
draw_text(40, y + 18, 1.7f, 1, 1, 1, user_catalog[i].title.c_str());
draw_text(740, y + 19, 1.4f, 0.3f, 1.0f, 0.5f, "[X] JOGAR 720P");
if (sel && (pressed & SCE_CTRL_CROSS) && !ime_active) {
char launch_cmd[256];
snprintf(launch_cmd, sizeof(launch_cmd), "CMD:START|%d|%d|%s",
bitrate_mbps * 1000, selected_render_mode, user_catalog[i].app_name.c_str());
send_command(launch_cmd);
is_streaming = true;
}
}
}
}
// ABA 1: CONTA EPIC GAMES (QR CODE + AUTH CODE)
else if (active_tab == 1) {
if (cursor_idx > 3) cursor_idx = 3;
draw_text(24, 80, 1.7f, 0.3f, 0.85f, 1.0f, "LOGIN EPIC GAMES (QR CODE OU CODIGO)");
// Item 0: Gerar QR Code (Estilo GreenVita)
draw_rect(24, 118, 560, 52, cursor_idx == 0 ? 0.16f : 0.11f, cursor_idx == 0 ? 0.55f : 0.30f, cursor_idx == 0 ? 0.95f : 0.50f);
draw_text(42, 136, 1.6f, 1, 1, 1, "[X] GERAR QR CODE DE LOGIN (CELULAR)");
// Item 1: Inserir Auth Code manual
draw_rect(24, 184, 560, 52, cursor_idx == 1 ? 0.18f : 0.11f, cursor_idx == 1 ? 0.45f : 0.14f, cursor_idx == 1 ? 0.85f : 0.20f);
char code_disp[64];
snprintf(code_disp, sizeof(code_disp), "Auth Code: %s", strlen(epic_auth_code) > 0 ? epic_auth_code : "[X para digitar]");
draw_text(42, 202, 1.5f, 1, 1, 1, code_disp);
// Item 2: Conectar via Auth Code
draw_rect(24, 250, 560, 52, cursor_idx == 2 ? 0.15f : 0.11f, cursor_idx == 2 ? 0.65f : 0.35f, cursor_idx == 2 ? 0.35f : 0.20f);
draw_text(42, 268, 1.6f, 1, 1, 1, "[X] CONECTAR COM AUTH CODE");
// Item 3: Desconectar
draw_rect(24, 316, 560, 52, cursor_idx == 3 ? 0.70f : 0.30f, 0.15f, 0.15f);
draw_text(42, 334, 1.6f, 1, 1, 1, "[X] DESCONECTAR CONTA EPIC");
// Painel Direito: Exibe o QR Code quando gerado
draw_rect(610, 118, 326, 355, 0.10f, 0.13f, 0.19f);
if (qr_ready) {
draw_qr_code(658, 138, 230);
char ucode_lbl[64];
snprintf(ucode_lbl, sizeof(ucode_lbl), "CODIGO: %s", qr_user_code);
draw_text(665, 392, 1.7f, 0.2f, 1.0f, 0.5f, ucode_lbl);
draw_text(632, 422, 1.2f, 0.9f, 0.9f, 0.9f, "Aponte a camera do celular");
draw_text(632, 442, 1.2f, 0.9f, 0.9f, 0.9f, "e confirme o login na Epic.");
} else {
draw_text(645, 250, 1.4f, 0.7f, 0.8f, 0.9f, "QR Code aparecera aqui");
draw_text(645, 275, 1.3f, 0.6f, 0.7f, 0.8f, "ao apertar [X] no botao");
draw_text(645, 298, 1.3f, 0.6f, 0.7f, 0.8f, "'GERAR QR CODE'.");
}
if ((pressed & SCE_CTRL_CROSS) && !ime_active) {
if (cursor_idx == 0) {
send_command("CMD:QR_LOGIN");
snprintf(status_msg, sizeof(status_msg), "Solicitando QR Code oficial aos servidores Epic...");
} else if (cursor_idx == 1) {
open_vita_keyboard(1, "Cole o Authorization Code da Epic", epic_auth_code);
} else if (cursor_idx == 2) {
if (strlen(epic_auth_code) > 4) {
char auth_cmd[256];
snprintf(auth_cmd, sizeof(auth_cmd), "CMD:AUTH|%s", epic_auth_code);
send_command(auth_cmd);
snprintf(status_msg, sizeof(status_msg), "Autenticando com servidores Epic...");
} else {
snprintf(status_msg, sizeof(status_msg), "Digite o Authorization Code ou use o QR Code!");
}
} else if (cursor_idx == 3) {
epic_logged_in = false;
qr_ready = false;
snprintf(epic_username, sizeof(epic_username), "Desconectado");
user_catalog.clear();
save_session();
send_command("CMD:LOGOUT");
}
}
}
// ABA 2: QUALIDADE 720P, 15MBPS E RENDERIZADORES
else if (active_tab == 2) {
if (cursor_idx > 5) cursor_idx = 5;
draw_text(24, 80, 1.6f, 0.3f, 0.85f, 1.0f, "CONFIGURACOES DE STREAMING (720P NATIVO / ATE 15 MBPS)");
draw_rect(24, 112, 912, 44, cursor_idx == 0 ? 0.18f : 0.11f, cursor_idx == 0 ? 0.45f : 0.14f, cursor_idx == 0 ? 0.85f : 0.20f);
char ip_disp[96];
snprintf(ip_disp, sizeof(ip_disp), "IP do Servidor Cloud: %s  [Aperte X para editar]", server_ip);
draw_text(40, 126, 1.5f, 1, 1, 1, ip_disp);
draw_rect(24, 164, 912, 44, cursor_idx == 1 ? 0.18f : 0.11f, cursor_idx == 1 ? 0.45f : 0.14f, cursor_idx == 1 ? 0.85f : 0.20f);
char br_disp[96];
snprintf(br_disp, sizeof(br_disp), "Bitrate Maximo (720p): < %d Mbps >  (Use Setas Esq/Dir)", bitrate_mbps);
draw_text(40, 178, 1.5f, 1, 1, 1, br_disp);
if (cursor_idx == 1) {
if ((pressed & SCE_CTRL_LEFT) && bitrate_mbps > 2) bitrate_mbps--;
if ((pressed & SCE_CTRL_RIGHT) && bitrate_mbps < 15) bitrate_mbps++;
}
draw_rect(24, 222, 912, 58, cursor_idx == 2 ? 0.18f : 0.11f, cursor_idx == 2 ? 0.45f : 0.14f, cursor_idx == 2 ? 0.85f : 0.20f);
draw_text(40, 230, 1.5f, selected_render_mode == 0 ? 0.2f : 1.0f, 1.0f, selected_render_mode == 0 ? 0.4f : 1.0f,
selected_render_mode == 0 ? "[ATIVO] Stable (BGR565)" : "[     ] Stable (BGR565)");
draw_text(40, 254, 1.2f, 0.75f, 0.75f, 0.75f, "Proven 16-bit, lower color precision.");
draw_rect(24, 288, 912, 58, cursor_idx == 3 ? 0.18f : 0.11f, cursor_idx == 3 ? 0.45f : 0.14f, cursor_idx == 3 ? 0.85f : 0.20f);
draw_text(40, 296, 1.5f, selected_render_mode == 1 ? 0.2f : 1.0f, 1.0f, selected_render_mode == 1 ? 0.4f : 1.0f,
selected_render_mode == 1 ? "[ATIVO] Quality with low latency (NV12) [Experimental Default]" : "[     ] Quality with low latency (NV12)");
draw_text(40, 320, 1.2f, 0.75f, 0.75f, 0.75f, "Direct 4:2:0 YUV with B420 BT.709 limited SDL mode.");
draw_rect(24, 354, 912, 58, cursor_idx == 4 ? 0.18f : 0.11f, cursor_idx == 4 ? 0.45f : 0.14f, cursor_idx == 4 ? 0.85f : 0.20f);
draw_text(40, 362, 1.5f, selected_render_mode == 2 ? 0.2f : 1.0f, 1.0f, selected_render_mode == 2 ? 0.4f : 1.0f,
selected_render_mode == 2 ? "[ATIVO] High fidelity (RGBA8888)" : "[     ] High fidelity (RGBA8888)");
draw_text(40, 386, 1.2f, 0.75f, 0.75f, 0.75f, "32-bit direct RGB, larger textures and potentially higher latency.");
draw_rect(24, 422, 320, 44, cursor_idx == 5 ? 0.15f : 0.11f, cursor_idx == 5 ? 0.65f : 0.35f, cursor_idx == 5 ? 0.35f : 0.20f);
draw_text(45, 436, 1.5f, 1, 1, 1, "[X] SALVAR CONFIGURACOES");
if ((pressed & SCE_CTRL_CROSS) && !ime_active) {
if (cursor_idx == 0) open_vita_keyboard(2, "IP do Servidor Cloud", server_ip);
else if (cursor_idx == 2) selected_render_mode = MODE_STABLE_BGR565;
else if (cursor_idx == 3) selected_render_mode = MODE_LOW_LATENCY_NV12;
else if (cursor_idx == 4) selected_render_mode = MODE_HIGH_FIDELITY_RGBA8888;
else if (cursor_idx == 5) {
save_session();
snprintf(status_msg, sizeof(status_msg), "Configuracoes salvas (720p @ %d Mbps)!", bitrate_mbps);
}
}
}
draw_rect(0, 496, SCREEN_W, 48, 0.08f, 0.10f, 0.15f);
draw_text(20, 512, 1.4f, 0.7f, 0.85f, 1.0f, status_msg);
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
glEnable(GL_TEXTURE_2D);
glBindTexture(GL_TEXTURE_2D, stream_texture);
glColor4f(1.0f, 1.0f, 1.0f, 1.0f);
glBegin(GL_QUADS);
glTexCoord2f(0.0f, 0.0f); glVertex2f(0.0f, 0.0f);
glTexCoord2f(1.0f, 0.0f); glVertex2f(SCREEN_W, 0.0f);
glTexCoord2f(1.0f, 1.0f); glVertex2f(SCREEN_W, SCREEN_H);
glTexCoord2f(0.0f, 1.0f); glVertex2f(0.0f, SCREEN_H);
glEnd();
}
vglSwapBuffers(GL_TRUE);
}
return 0;
}
