#pragma once

#include <string>
#include <vector>
#include <cstdint>
#include <vitaGL.h>
#include <psp2/ctrl.h>

enum CloudSessionState {
    CLOUD_STATE_IDLE = 0,
    CLOUD_STATE_REQUESTING_SESSION = 1,
    CLOUD_STATE_IN_QUEUE = 2,
    CLOUD_STATE_NEGOTIATING_WEBRTC = 3,
    CLOUD_STATE_STREAMING = 4,
    CLOUD_STATE_ERROR = 5
};

struct CloudStats {
    CloudSessionState state;
    std::string status_text;
    std::string server_region;
    int queue_position;
    int estimated_wait_sec;
    int bitrate_kbps;
    int video_fps;
    int latency_ms;
    uint32_t packets_received;
    uint32_t frames_decoded;
};

struct GfnDeviceLogin {
    bool active;
    std::string user_code;
    std::string device_code;
    std::string verification_url;
    std::string status_text;
};

// Inicializa hardware de video (SceVideodec), audio (SceAudioOut + Opus) e rede UDP
bool cloud_engine_init();
void cloud_engine_shutdown();

// Login estilo Smart TV no GeForce NOW (gera codigo curto de 6-8 digitos para ativar no celular)
bool cloud_gfn_start_device_login(GfnDeviceLogin& out_login);
bool cloud_gfn_poll_device_login(GfnDeviceLogin& login, std::string& out_access_token, std::string& out_user_name);

// Inicia sessao real na nuvem (GeForce NOW para biblioteca Epic ou xCloud para Fortnite)
bool cloud_session_start(const std::string& provider,
                         const std::string& server_host,
                         const std::string& app_name,
                         const std::string& game_title,
                         const std::string& epic_token,
                         const std::string& gfn_token,
                         int target_bitrate_kbps);

// Atualiza rede, fila, decodificacao de video/audio e envia controles do PS Vita
void cloud_session_update(const SceCtrlData& pad, bool touch_rear_triggers);

// Renderiza o frame de video H.264 decodificado em tela cheia (960x544) via vitaGL
void cloud_session_render_video();

// Encerra a sessao atual e libera recursos
void cloud_session_stop();

// Retorna estado e telemetria em tempo real
CloudStats cloud_session_get_stats();
