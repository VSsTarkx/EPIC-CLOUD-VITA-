#pragma once
#include <cstdint>
#include <cstddef>

class MediaDecoder {
public:
    bool init(int width = 1280, int height = 720);
    void shutdown();

    bool decodeVideoPacket(const uint8_t* data, size_t size, void* out_nv12_buffer);
    bool decodeAndPlayAudio(const uint8_t* opus_data, size_t size);

private:
    int audio_port = -1;
    void* videodec_handle = nullptr;
    void* opus_decoder = nullptr;
    int video_width = 1280;
    int video_height = 720;
};

