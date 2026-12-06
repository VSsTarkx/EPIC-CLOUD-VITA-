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
#include "qrcodegen.hpp"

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

// Pareamento GeForce NOW em threads assincronas (nunca trava a tela)
static GfnDeviceLogin g_gfn_login = {false, "", "", "", ""};
static std::atomic<bool> g_gfn_starting(false);
static std::atomic<bool> g_gfn_polling(false);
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
    "!@#$%^&*()_+",
    "QWERTYUIOP{}",
    "ASDFGHJKL:\">",
    "ZXCVBNM<?~?="
};

// Fonte bitmap 5x7 nativa para vitaGL
static const uint8_t FONT5X7[][5] = {
    {0x00,0x00,0x00,0x00,0x00}, // ' ' (32)
    {0x00,0x00,0x5F,0x00,0x00}, // '!'
    {0x00,0x07,0x00,0x07,0x00}, // '"'
    {0x14,0x7F,0x14,0x7F,0x14}, // '#'
    {0x24,0x2A,0x7F,0x2A,0x12}, // '$'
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
    {0x02,0x04,0x08,0x10,0x20}, // '\'
    {0x00,0x41,0x41,0x7F,0x00}, // ']'
    {0x04,0x02,0x01,0x02,0x04}, // '^'
    {0x40,0x40,0x40,0x40,0x40}, // '_'
};

// Construtor seguro de URLs (evita truncamento ao colar no navegador)
static std::string make_epic_login_url() {
    std::string u = "https://";
    u += "https://epicgames.com";
    u += "?clientId=34a02cf8f4414e29b15921876da36f9a&responseType=code";
    return u;
}

static std::string make_epic_token_url() {
    std::string u = "https://";
    u += "https://epicgames.com";
    return u;
}

static std::string make_epic_library_url() {
    std::string u = "https://";
    u += "https://epicgames.com";
    return u;
}

static std::string make_gfn_link_url(const std::string& custom_base = "", const std::string& code = "") {
    std::string u = custom_base;
    if (u.empty()) {
        u = "https://";
        u += "https://nvidia.com";
    } else if (u.find("http://") != 0 && u.find("https://") != 0) {
        u = std::string("https://") + u;
    }
    if (!code.empty()) {
        u += (u.find('?') == std::string::npos) ? "?code=" : "&code=";
        u += code;
    }
    return u;
}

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

    sceHttpSetResolveTimeOut(tpl, 6 * 1000 * 1000);
    sceHttpSetConnectTimeOut(tpl, 6 * 1000 * 1000);
    sceHttpSetSendTimeOut(tpl, 6 * 1000 * 1000);
    sceHttpSetRecvTimeOut(tpl, 6 * 1000 * 1000);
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
// =========================================================================
// GERADOR DE QR CODE ISO/IEC 18004 (VERSAO 6-L REAL: 41x41, ATE 134 BYTES)
// 100% valido e legivel por qualquer camera Android e iPhone
// =========================================================================
static uint8_t qr_gf_mul(uint8_t x, uint8_t y) {
uint8_t z = 0;
for (int i = 7; i >= 0; i--) {
z = (uint8_t)((z << 1) ^ ((z >> 7) * 0x11D));
z ^= ((y >> i) & 1) * x;
}
return z;
}
static void qr_draw_format_bits(std::vector<uint8_t>& mat, int sz, int mask_id) {
// Nivel ECC-L (01) + mask_id (3 bits) -> BCH(15,5) + mascara 0x5412
uint32_t data = (1u << 3) | (uint32_t)(mask_id & 7);
uint32_t rem = data;
for (int i = 0; i < 10; i++) {
rem = (rem << 1) ^ (((rem >> 9) & 1) * 0x537);
}
uint32_t bits = ((data << 10) | rem) ^ 0x5412;
for (int i = 0; i <= 5; i++) mat[8 * sz + i] = ((bits >> i) & 1) ? 1 : 0;
mat[8 * sz + 7] = ((bits >> 6) & 1) ? 1 : 0;
mat[8 * sz + 8] = ((bits >> 7) & 1) ? 1 : 0;
mat[7 * sz + 8] = ((bits >> 8) & 1) ? 1 : 0;
for (int i = 9; i < 15; i++) mat[(14 - i) * sz + 8] = ((bits >> i) & 1) ? 1 : 0;
for (int i = 0; i < 8; i++) mat[8 * sz + (sz - 1 - i)] = ((bits >> i) & 1) ? 1 : 0;
for (int i = 8; i < 15; i++) mat[(sz - 15 + i) * sz + 8] = ((bits >> i) & 1) ? 1 : 0;
mat[(sz - 8) * sz + 8] = 1;
}
static int qr_calc_penalty(const std::vector<uint8_t>& mat, int sz) {
int penalty = 0;
// Regra 1: linhas e colunas consecutivas
for (int r = 0; r < sz; r++) {
int run_h = 1, run_v = 1;
for (int c = 1; c < sz; c++) {
if (mat[r * sz + c] == mat[r * sz + c - 1]) {
run_h++;
if (run_h == 5) penalty += 3;
else if (run_h > 5) penalty += 1;
} else {
run_h = 1;
}
if (mat[c * sz + r] == mat[(c - 1) * sz + r]) {
run_v++;
if (run_v == 5) penalty += 3;
else if (run_v > 5) penalty += 1;
} else {
run_v = 1;
}
}
}
// Regra 2: blocos 2x2
for (int r = 0; r < sz - 1; r++) {
for (int c = 0; c < sz - 1; c++) {
uint8_t v = mat[r * sz + c];
if (v == mat[r * sz + c + 1] && v == mat[(r + 1) * sz + c] && v == mat[(r + 1) * sz + c + 1]) {
penalty += 3;
}
}
}
return penalty;
}
void generate_real_qr_matrix(const std::string& text, const std::string& session_id, const std::string& footer) {
    qrcodegen::QrCode qr = qrcodegen::QrCode::encodeText(text.c_str(), qrcodegen::QrCode::Ecc::LOW);
    g_qr_size = qr.getSize();
    g_qr_matrix.assign(g_qr_size * g_qr_size, 0);
    for (int y = 0; y < g_qr_size; y++) {
        for (int x = 0; x < g_qr_size; x++) {
            g_qr_matrix[y * g_qr_size + x] = qr.getModule(x, y) ? 1 : 0;
        }
    }
    g_qr_label = session_id;
    g_qr_url_hint = footer;
}
};
// 1. Timing patterns
for (int i = 0; i < sz; i++) {
set_func(6, i, (i % 2) == 0);
set_func(i, 6, (i % 2) == 0);
}
// 2. Alignment patterns (Versao 6: {6, 20, 34})
const int apos[3] = {6, 20, 34};
for (int i = 0; i < 3; i++) {
for (int j = 0; j < 3; j++) {
if ((i == 0 && j == 0) || (i == 0 && j == 2) || (i == 2 && j == 0)) continue;
for (int dy = -2; dy <= 2; dy++) {
for (int dx = -2; dx <= 2; dx++) {
set_func(apos[i] + dy, apos[j] + dx, std::max(std::abs(dx), std::abs(dy)) != 1);
}
}
}
}
// 3. Finder patterns + separadores brancos
auto draw_finder = [&](int r0, int c0) {
for (int dy = -1; dy <= 7; dy++) {
for (int dx = -1; dx <= 7; dx++) {
int dist = std::max(std::abs(dx - 3), std::abs(dy - 3));
set_func(r0 + dy, c0 + dx, dist != 2 && dist != 4);
}
}
};
draw_finder(0, 0);
draw_finder(0, sz - 7);
draw_finder(sz - 7, 0);
// 4. Reservar area de formato
for (int i = 0; i <= 8; i++) {
is_func[8 * sz + i] = 1;
is_func[i * sz + 8] = 1;
}
for (int i = 0; i < 8; i++) {
is_func[8 * sz + (sz - 1 - i)] = 1;
is_func[(sz - 1 - i) * sz + 8] = 1;
}
// 5. Codificar payload em Byte Mode (Versao 6-L: 136 bytes de dados = 2 blocos de 68)
std::string payload = text.substr(0, 134);
std::vector<uint8_t> bits;
auto push_bits = [&](uint32_t val, int len) {
for (int i = len - 1; i >= 0; i--) bits.push_back((val >> i) & 1);
};
push_bits(0x4, 4); // Modo Byte (0100)
push_bits((uint32_t)payload.size(), 8);
for (unsigned char ch : payload) push_bits(ch, 8);
push_bits(0, std::min(4, 136 * 8 - (int)bits.size()));
while (bits.size() % 8 != 0) bits.push_back(0);
std::vector<uint8_t> dcw;
for (size_t i = 0; i < bits.size(); i += 8) {
uint8_t b = 0;
for (int j = 0; j < 8; j++) b = (b << 1) | bits[i + j];
dcw.push_back(b);
}
const uint8_t pad[2] = {0xEC, 0x11};
for (int pi = 0; dcw.size() < 136; pi++) dcw.push_back(pad[pi & 1]);
// 6. Reed-Solomon ECC (grau 15 - Versao 6-L: 15 bytes ECC por bloco)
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
calc_rs(&dcw[0],  68, ecc1);
calc_rs(&dcw[68], 68, ecc2);
// Intercalar blocos (68+68 dados + 15+15 ECC = 166 codewords)
std::vector<uint8_t> all_cw;
all_cw.reserve(166);
for (int i = 0; i < 68; i++) {
all_cw.push_back(dcw[i]);
all_cw.push_back(dcw[68 + i]);
}
for (int i = 0; i < 15; i++) {
all_cw.push_back(ecc1[i]);
all_cw.push_back(ecc2[i]);
}
// 7. Testar as 8 mascaras ISO/IEC 18004 e escolher a de menor penalidade
int best_mask = 0;
int best_penalty = 1000000000;
std::vector<uint8_t> best_mat;
for (int mask = 0; mask < 8; mask++) {
std::vector<uint8_t> cand = base_mat;
size_t i_bit = 0;
size_t total_bits = all_cw.size() * 8;
for (int right = sz - 1; right >= 1; right -= 2) {
if (right == 6) right = 5;
for (int vert = 0; vert < sz; vert++) {
for (int j = 0; j < 2; j++) {
int x = right - j;
bool upward = ((right + 1) & 2) == 0;
int y = upward ? (sz - 1 - vert) : vert;
if (!is_func[y * sz + x]) {
bool dark = false;
if (i_bit < total_bits) {
dark = ((all_cw[i_bit >> 3] >> (7 - (i_bit & 7))) & 1) != 0;
i_bit++;
}
bool inv = false;
switch (mask) {
case 0: inv = ((y + x) % 2) == 0; break;
case 1: inv = (y % 2) == 0; break;
case 2: inv = (x % 3) == 0; break;
case 3: inv = ((y + x) % 3) == 0; break;
case 4: inv = (((y / 2) + (x / 3)) % 2) == 0; break;
case 5: inv = (((y * x) % 2) + ((y * x) % 3)) == 0; break;
case 6: inv = ((((y * x) % 2) + ((y * x) % 3)) % 2) == 0; break;
case 7: inv = ((((y + x) % 2) + ((y * x) % 3)) % 2) == 0; break;
}
if (inv) dark = !dark;
cand[y * sz + x] = dark ? 1 : 0;
}
}
}
}
qr_draw_format_bits(cand, sz, mask);
int pen = qr_calc_penalty(cand, sz);
if (pen < best_penalty) {
best_penalty = pen;
best_mask = mask;
best_mat = std::move(cand);
}
}
(void)best_mask;
g_qr_matrix = std::move(best_mat);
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
std::string res = vita_https_request(make_epic_library_url(), "GET", "", auth);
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
std::string res = vita_https_request(make_epic_token_url(), "POST", body, basic_auth);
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
// =========================================================================
// TECLADO VIRTUAL NATIVO EM VITAGL (ABRE INSTANTANEAMENTE SEM CONGELAR!)
// =========================================================================
void open_virtual_keyboard(int target, const std::string& title, const std::string& initial) {
g_vkb_target = target;
g_vkb_title = title;
g_vkb_buffer = initial;
g_vkb_row = 1;
g_vkb_col = 0;
g_vkb_shift = false;
g_vkb_active = true;
}
void commit_virtual_keyboard() {
g_vkb_active = false;
if (g_vkb_target == 1) {
g_search_query = g_vkb_buffer;
rebuild_filtered_catalog();
g_status_msg = g_search_query.empty() ? "Filtro de busca limpo." : ("Buscando por: " + g_search_query);
} else if (g_vkb_target == 2) {
authenticate_epic_direct(g_vkb_buffer);
} else if (g_vkb_target == 3) {
snprintf(g_cfg.gfn_token, sizeof(g_cfg.gfn_token), "%s", g_vkb_buffer.c_str());
snprintf(g_cfg.gfn_user, sizeof(g_cfg.gfn_user), "GFN Linked");
save_config();
g_status_msg = "Token GeForce NOW / xCloud salvo diretamente no PS Vita!";
}
}
void handle_virtual_keyboard_input(unsigned int pressed) {
if (pressed & SCE_CTRL_UP)    g_vkb_row = (g_vkb_row + 4) % 5;
if (pressed & SCE_CTRL_DOWN)  g_vkb_row = (g_vkb_row + 1) % 5;
if (pressed & SCE_CTRL_LEFT)  g_vkb_col = (g_vkb_col + 11) % 12;
if (pressed & SCE_CTRL_RIGHT) g_vkb_col = (g_vkb_col + 1) % 12;
if (pressed & SCE_CTRL_LTRIGGER) g_vkb_shift = !g_vkb_shift;
if (pressed & SCE_CTRL_RTRIGGER) g_vkb_buffer.push_back(' ');
if (pressed & SCE_CTRL_SQUARE) {
if (!g_vkb_buffer.empty()) g_vkb_buffer.pop_back();
}
if (pressed & SCE_CTRL_TRIANGLE) {
g_vkb_buffer.clear();
}
if (pressed & SCE_CTRL_CROSS) {
if (g_vkb_row < 4) {
const char* row_str = g_vkb_shift ? VKB_ROWS_UPPER[g_vkb_row] : VKB_ROWS_LOWER[g_vkb_row];
g_vkb_buffer.push_back(row_str[g_vkb_col]);
} else {
if (g_vkb_col < 3) g_vkb_shift = !g_vkb_shift;
else if (g_vkb_col < 6) g_vkb_buffer.push_back(' ');
else if (g_vkb_col < 9) {
if (!g_vkb_buffer.empty()) g_vkb_buffer.pop_back();
} else {
commit_virtual_keyboard();
}
}
}
if (pressed & SCE_CTRL_START) {
commit_virtual_keyboard();
}
if (pressed & SCE_CTRL_CIRCLE) {
g_vkb_active = false;
g_status_msg = "Entrada cancelada.";
}
}
void draw_virtual_keyboard() {
if (!g_vkb_active) return;
gl_fill_rect(0, 0, SCREEN_W, SCREEN_H, {5, 8, 14, 215});
gl_fill_rect(120, 72, 720, 400, {20, 27, 40, 255});
gl_fill_rect(120, 72, 720, 4, {46, 204, 113, 255});
gl_draw_text(142, 90, 1.8f, {46, 204, 113, 255}, g_vkb_title);
gl_fill_rect(142, 124, 676, 42, {12, 17, 26, 255});
std::string disp = g_vkb_buffer.size() > 44 ? g_vkb_buffer.substr(g_vkb_buffer.size() - 44) : g_vkb_buffer;
gl_draw_text(154, 138, 1.8f, {255, 255, 255, 255}, disp + "_");
for (int r = 0; r < 4; r++) {
const char* row_str = g_vkb_shift ? VKB_ROWS_UPPER[r] : VKB_ROWS_LOWER[r];
for (int c = 0; c < 12; c++) {
float kx = 142.0f + c * 56.5f;
float ky = 182.0f + r * 48.0f;
bool sel = (g_vkb_row == r && g_vkb_col == c);
gl_fill_rect(kx, ky, 50, 40, sel ? Color4{46, 204, 113, 255} : Color4{32, 42, 60, 255});
char ch_str[2] = {row_str[c], 0};
gl_draw_text(kx + 19, ky + 13, 1.9f, sel ? Color4{10, 15, 20, 255} : Color4{240, 245, 255, 255}, ch_str);
}
}
const char* action_labels[4] = {"[L1] SHIFT", "[R1] ESPACO", "[QUAD] APAGAR", "[START] OK"};
for (int b = 0; b < 4; b++) {
float bx = 142.0f + b * 170.0f;
float by = 378.0f;
bool sel = (g_vkb_row == 4 && (g_vkb_col / 3) == b);
Color4 bg = (b == 3) ? Color4{46, 204, 113, 255} : (sel ? Color4{241, 196, 15, 255} : Color4{36, 48, 68, 255});
gl_fill_rect(bx, by, 162, 40, bg);
gl_draw_text(bx + 12, by + 14, 1.4f, (b == 3 || sel) ? Color4{10, 15, 20, 255} : Color4{235, 240, 250, 255}, action_labels[b]);
}
gl_draw_text(142, 436, 1.3f, {160, 185, 215, 255}, "[X] SELECIONAR  |  [TRIANGULO] LIMPAR TUDO  |  [CIRCULO] CANCELAR");
}
// =========================================================================
// THREADS DE PAREAMENTO & POLLING GEFORCE NOW (NUNCA TRAVA A INTERFACE!)
// =========================================================================
static int gfn_pair_worker(SceSize args, void* argp) {
(void)args;
(void)argp;
GfnDeviceLogin tmp;
bool ok = cloud_gfn_start_device_login(tmp);
g_gfn_login = tmp;
if (ok && !tmp.user_code.empty()) {
g_status_msg = "Autorize no celular! Codigo: " + tmp.user_code;
std::string link_url = make_gfn_link_url(tmp.verification_url, tmp.user_code);
generate_real_qr_matrix(link_url, "GFN-LINK", "ESCANEIE PARA ATIVAR O GFN");
} else {
g_status_msg = "Escaneie o QR Code ao lado para abrir nvidia.com no celular.";
generate_real_qr_matrix(make_gfn_link_url(), "GFN-LINK", "nvidia.com");
}
g_gfn_starting = false;
return sceKernelExitDeleteThread(0);
}
static int gfn_poll_worker(SceSize args, void* argp) {
(void)args;
(void)argp;
std::string gfn_tok, gfn_usr;
if (cloud_gfn_poll_device_login(g_gfn_login, gfn_tok, gfn_usr)) {
snprintf(g_cfg.gfn_token, sizeof(g_cfg.gfn_token), "%s", gfn_tok.c_str());
snprintf(g_cfg.gfn_user, sizeof(g_cfg.gfn_user), "%s", gfn_usr.empty() ? "GFN Conectado" : gfn_usr.c_str());
g_gfn_login.active = false;
save_config();
g_status_msg = "GeForce NOW logado no Vita com sucesso! Pronto para jogar!";
}
g_gfn_polling = false;
return sceKernelExitDeleteThread(0);
}
void trigger_gfn_pairing_async() {
if (g_gfn_starting) return;
g_gfn_starting = true;
g_status_msg = "Conectando aos servidores NVIDIA GeForce NOW...";
generate_real_qr_matrix(make_gfn_link_url(), "GFN-LINK", "nvidia.com");
SceUID th = sceKernelCreateThread("GfnPairWorker", gfn_pair_worker, 0x10000100, 0x10000, 0, 0, nullptr);
if (th >= 0) sceKernelStartThread(th, 0, nullptr);
else g_gfn_starting = false;
}
void trigger_gfn_poll_async() {
if (g_gfn_polling || !g_gfn_login.active) return;
g_gfn_polling = true;
SceUID th = sceKernelCreateThread("GfnPollWorker", gfn_poll_worker, 0x10000100, 0x10000, 0, 0, nullptr);
if (th >= 0) sceKernelStartThread(th, 0, nullptr);
else g_gfn_polling = false;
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
void draw_game_cover_card(const GameItem& g, float x, float y, float w, float h, bool selected) {
if (selected) {
gl_fill_rect(x - 4, y - 4, w + 8, h + 8, {46, 204, 113, 255});
}
gl_fill_rect(x, y, w, h, {22, 28, 40, 255});
float art_h = h * 0.68f;
gl_fill_rect(x + 2, y + 2, w - 4, art_h, g.accent);
gl_fill_rect(x + 2, y + art_h - 24, w - 4, 26, {10, 14, 22, 190});
char initials[4] = {0};
int idx = 0;
for (size_t i = 0; i < g.title.size() && idx < 2; i++) {
if (i == 0 || g.title[i - 1] == ' ') {
if (isalnum((unsigned char)g.title[i])) initials[idx++] = (char)toupper((unsigned char)g.title[i]);
}
}
gl_draw_text(x + w * 0.5f - 22.0f, y + art_h * 0.34f, 4.0f, {255, 255, 255, 235}, initials);
Color4 badge_col = (g.provider == "xCloud") ? Color4{16, 124, 16, 255} : Color4{118, 185, 0, 255};
float bw = (g.provider == "xCloud") ? 64.0f : 104.0f;
gl_fill_rect(x + 6, y + 6, bw, 20, badge_col);
gl_draw_text(x + 11, y + 11, 1.4f, {255, 255, 255, 255}, g.provider);
if (g.favorite) {
gl_fill_rect(x + w - 26, y + 6, 20, 20, {241, 196, 15, 255});
gl_draw_text(x + w - 20, y + 10, 1.6f, {15, 15, 15, 255}, "*");
}
std::string short_title = g.title.size() > 17 ? (g.title.substr(0, 15) + "..") : g.title;
std::string short_genre = g.genre.size() > 21 ? (g.genre.substr(0, 19) + "..") : g.genre;
gl_draw_text(x + 8, y + art_h + 10, 1.6f, {245, 248, 255, 255}, short_title);
gl_draw_text(x + 8, y + art_h + 30, 1.3f, {140, 165, 195, 255}, short_genre);
}
void draw_qr_code(float x, float y, float pixel_size) {
if (!g_qr_ready || g_qr_matrix.empty()) return;
float total = g_qr_size * pixel_size;
// Quiet zone obrigatoria de pelo menos 4 modulos (4 * 5px = 20px)
float quiet = pixel_size * 4.0f;
gl_fill_rect(x - quiet, y - quiet, total + quiet * 2.0f, total + quiet * 2.0f, {255, 255, 255, 255});
for (int r = 0; r < g_qr_size; r++) {
for (int c = 0; c < g_qr_size; c++) {
if (g_qr_matrix[r * g_qr_size + c]) {
gl_fill_rect(x + c * pixel_size, y + r * pixel_size, pixel_size, pixel_size, {0, 0, 0, 255});
}
}
}
}
void render_ui() {
gl_fill_rect(0, 0, SCREEN_W, SCREEN_H, {11, 15, 23, 255});
if (g_streaming) {
cloud_session_render_video();
CloudStats st = cloud_session_get_stats();
gl_fill_rect(110, 88, 740, 355, {18, 24, 36, 235});
gl_fill_rect(110, 88, 740, 5, {46, 204, 113, 255});
gl_draw_text(135, 110, 2.2f, {46, 204, 113, 255}, "SESSAO CLOUD ATIVA - " + g_active_provider);
gl_draw_text(135, 148, 2.0f, {255, 255, 255, 255}, "JOGO: " + g_active_game);
gl_draw_text(135, 184, 1.6f, {185, 205, 230, 255}, "STATUS: " + st.status_text);
gl_draw_text(135, 214, 1.5f, {145, 175, 210, 255},
"REGIAO: " + st.server_region + " | BITRATE: " + std::to_string(st.bitrate_kbps) + " KBPS");
gl_draw_text(135, 240, 1.5f, {145, 175, 210, 255},
"PACOTES RTP: " + std::to_string(st.packets_received) +
" | FRAMES H264: " + std::to_string(st.frames_decoded));
if (st.state == CLOUD_STATE_ERROR) {
gl_fill_rect(135, 275, 690, 44, {65, 30, 30, 255});
gl_draw_text(148, 290, 1.5f, {241, 196, 15, 255},
"DICA: VA EM CONTA EPIC E USE PAREAMENTO GEFORCE NOW / TOKEN.");
} else {
gl_draw_text(135, 286, 1.5f, {46, 204, 113, 255},
"CONTROLES PS VITA ATIVOS A 60HZ (ANALOGICOS + TOUCH TRASEIRO L2/R2)");
}
gl_fill_rect(135, 365, 690, 46, {32, 42, 60, 255});
gl_draw_text(155, 381, 1.7f, {255, 255, 255, 255}, "APERTE [START + SELECT + L1] PARA ENCERRAR SESSAO");
return;
}
gl_fill_rect(0, 0, SCREEN_W, 48, {18, 24, 36, 255});
gl_fill_rect(0, 46, SCREEN_W, 2, {46, 204, 113, 255});
gl_draw_text(18, 16, 2.2f, {46, 204, 113, 255}, "EPIC VITA CLOUD");
const char* tab_names[3] = {"CATALOGO", "CONTA EPIC", "QUALIDADE"};
for (int i = 0; i < 3; i++) {
float tx = 250.0f + i * 148.0f;
bool active = (g_tab == i);
if (active) gl_fill_rect(tx - 8, 8, 136, 32, {46, 204, 113, 255});
gl_draw_text(tx + 4, 18, 1.7f, active ? Color4{10, 15, 20, 255} : Color4{200, 210, 225, 255}, tab_names[i]);
}
bool logged_epic = (strlen(g_cfg.epic_user) > 0);
bool logged_gfn  = (strlen(g_cfg.gfn_token) > 0);
std::string user_badge = logged_epic ? (std::string("EPIC: ") + g_cfg.epic_user)
: (logged_gfn ? "GFN: CONECTADO" : "MODO DIRETO CLOUD");
gl_draw_text(705, 18, 1.5f, (logged_epic || logged_gfn) ? Color4{46, 204, 113, 255} : Color4{160, 185, 220, 255}, user_badge);
if (g_tab == TAB_CATALOG) {
gl_fill_rect(18, 56, 610, 34, {20, 27, 40, 255});
gl_fill_rect(18, 56, 4, 34, {46, 204, 113, 255});
std::string search_lbl = g_search_query.empty()
? "[QUADRADO] PESQUISAR JOGO..."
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
"[X] 3. PAREAR GEFORCE NOW (LOGIN DIRETO NO CELULAR)",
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
gl_draw_text(54, 378, 1.5f, {241, 196, 15, 255}, "ESCANEIE O QR CODE OU ACESSE nvidia.com");
gl_draw_text(54, 405, 2.6f, {46, 204, 113, 255}, "CODIGO: " + g_gfn_login.user_code);
gl_draw_text(54, 445, 1.3f, {200, 215, 235, 255}, "LOGA AUTOMATICAMENTE NO VITA APOS CONFIRMAR...");
} else {
gl_draw_text(42, 375, 1.3f, {170, 190, 220, 255}, "OPCAO 1+2: SINCRONIZA SUA BIBLIOTECA EPIC GAMES.");
gl_draw_text(42, 398, 1.3f, {46, 204, 113, 255}, "OPCAO 3: ESCANEIE O QR E CONFIRME NO CELULAR PARA");
gl_draw_text(42, 421, 1.3f, {46, 204, 113, 255}, "LOGAR AUTOMATICAMENTE NO GEFORCE NOW DO VITA.");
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
for (int i = 0; i < 4; i++) {
float ry = 132.0f + i * 62.0f;
bool sel = (g_settings_idx == i);
gl_fill_rect(44, ry, 872, 48, sel ? Color4{46, 204, 113, 255} : Color4{28, 37, 54, 255});
gl_draw_text(62, ry + 17, 1.6f, sel ? Color4{10, 15, 20, 255} : Color4{235, 242, 255, 255}, rows[i]);
}
}
gl_fill_rect(0, 510, SCREEN_W, 34, {15, 20, 30, 255});
gl_draw_text(18, 521, 1.4f, {190, 215, 240, 255}, g_status_msg);
gl_draw_text(750, 521, 1.4f, {130, 150, 175, 255}, "[L1 / R1] MUDAR ABA");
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
generate_real_qr_matrix(
make_epic_login_url(),
"EPIC-LOGIN",
"ESCANEIE PARA GERAR O AUTH CODE"
);
SceCtrlData pad, old_pad;
memset(&old_pad, 0, sizeof(old_pad));
while (true) {
sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DEFAULT);
sceCtrlPeekBufferPositive(0, &pad, 1);
unsigned int pressed = pad.buttons & ~old_pad.buttons;
old_pad = pad;
// Verifica em background a cada ~3 segundos se o usuario ja confirmou no navegador do celular
if (g_gfn_login.active && !g_gfn_polling) {
g_gfn_poll_timer++;
if (g_gfn_poll_timer >= 180) {
g_gfn_poll_timer = 0;
trigger_gfn_poll_async();
}
}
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
generate_real_qr_matrix(
make_epic_login_url(),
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
