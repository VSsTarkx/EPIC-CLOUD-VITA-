#include "media_decoder.hpp"
#include <psp2/videodec.h>
#include <psp2/audioout.h>
#include <psp2/sysmodule.h>
#include <psp2/kernel/sysmem.h>
#include <opus/opus.h>
#include <cstring>

constexpr int OPUS_FRAME_SIZE = 960;
constexpr int AUDIO_CHANNELS = 2;

static SceUID g_videodec_memblock = -1;

bool MediaDecoder::init(int width, int height) {
    video_width = width;
    video_height = height;

    // 1. Carrega módulo de hardware de vídeo do PS Vita
    sceSysmoduleLoadModule(SCE_SYSMODULE_VIDEODEC);

    SceVideodecQueryInitInfoHwAvcdec init_info = {};
    init_info.size = sizeof(SceVideodecQueryInitInfoHwAvcdec);
    init_info.horizontal = video_width;
    init_info.vertical = video_height;
    init_info.numOfRefFrames = 1;
    init_info.numOfStreams = 1;

    SceVideodecTimeStamp empty_ts = {};
    sceVideodecInitLibraryWithUnmapMem(SCE_VIDEODEC_TYPE_HW_AVCDEC, &init_info, &empty_ts);

    // 2. Aloca memória para a instância do decodificador H.264
    SceAvcdecQueryDecoderInfo query_info = {};
    query_info.horizontal = video_width;
    query_info.vertical = video_height;
    query_info.numOfRefFrames = 1;

    SceAvcdecDecoderInfo decoder_info = {};
    if (sceAvcdecQueryDecoderMemSize(SCE_VIDEODEC_TYPE_HW_AVCDEC, &query_info, &decoder_info) >= 0) {
        size_t mem_size = (decoder_info.frameMemSize + 0xFFF) & ~0xFFF;
        g_videodec_memblock = sceKernelAllocMemBlock("VideodecMem", SCE_KERNEL_MEMBLOCK_TYPE_USER_CDRAM_RW, mem_size, nullptr);
        if (g_videodec_memblock >= 0) {
            void* mem_base = nullptr;
            sceKernelGetMemBlockBase(g_videodec_memblock, &mem_base);

            SceAvcdecCtrl* ctrl = new SceAvcdecCtrl();
            memset(ctrl, 0, sizeof(SceAvcdecCtrl));
            ctrl->handle = 0;
            ctrl->frameBuf.pBuf = mem_base;
            ctrl->frameBuf.size = mem_size;

            if (sceAvcdecCreateDecoder(SCE_VIDEODEC_TYPE_HW_AVCDEC, ctrl, &query_info) >= 0) {
                videodec_handle = ctrl;
            } else {
                delete ctrl;
            }
        }
    }

    // 3. Inicializa saída de áudio do Vita (48kHz Estéreo)
    audio_port = sceAudioOutOpenPort(
        SCE_AUDIO_OUT_PORT_TYPE_MAIN,
        OPUS_FRAME_SIZE,
        48000,
        SCE_AUDIO_OUT_MODE_STEREO
    );
    if (audio_port >= 0) {
        int vols[2] = {SCE_AUDIO_VOLUME_0DB, SCE_AUDIO_VOLUME_0DB};
        sceAudioOutSetVolume(audio_port, (SceAudioOutChannelFlag)(SCE_AUDIO_VOLUME_FLAG_L_CH | SCE_AUDIO_VOLUME_FLAG_R_CH), vols);
    }

    // 4. Inicializa decodificador Opus
    int opus_err = 0;
    opus_decoder = opus_decoder_create(48000, AUDIO_CHANNELS, &opus_err);

    return (opus_err == OPUS_OK && audio_port >= 0);
}

bool MediaDecoder::decodeVideoPacket(const uint8_t* data, size_t size, void* out_rgba_buffer) {
    if (!videodec_handle || !data || size == 0 || !out_rgba_buffer) return false;

    SceAvcdecCtrl* ctrl = static_cast<SceAvcdecCtrl*>(videodec_handle);

    SceAvcdecAu au = {};
    au.es.pBuf = const_cast<uint8_t*>(data);
    au.es.size = size;

    SceAvcdecArrayPicture array_pic = {};
    SceAvcdecPicture pic = {};
    SceAvcdecPicture* pic_ptr = &pic;

    pic.size = sizeof(SceAvcdecPicture);
    pic.frame.pixelType = SCE_AVCDEC_PIXEL_RGBA8888;
    pic.frame.framePitch = video_width;
    pic.frame.frameWidth = video_width;
    pic.frame.frameHeight = video_height;
    pic.frame.pPicture[0] = out_rgba_buffer;

    array_pic.numOfElm = 1;
    array_pic.pPicture = &pic_ptr;

    int res = sceAvcdecDecode(ctrl, &au, &array_pic);
    return (res >= 0 && array_pic.numOfOutput > 0);
}

bool MediaDecoder::decodeAndPlayAudio(const uint8_t* opus_data, size_t size) {
    if (!opus_decoder || audio_port < 0 || !opus_data || size == 0) return false;

    static int16_t pcm_out[OPUS_FRAME_SIZE * AUDIO_CHANNELS];
    int decoded_samples = opus_decode(
        static_cast<OpusDecoder*>(opus_decoder),
        opus_data,
        static_cast<opus_int32>(size),
        pcm_out,
        OPUS_FRAME_SIZE,
        0
    );

    if (decoded_samples > 0) {
        sceAudioOutOutput(audio_port, pcm_out);
        return true;
    }
    return false;
}

void MediaDecoder::shutdown() {
    if (opus_decoder) {
        opus_decoder_destroy(static_cast<OpusDecoder*>(opus_decoder));
        opus_decoder = nullptr;
    }
    if (audio_port >= 0) {
        sceAudioOutReleasePort(audio_port);
        audio_port = -1;
    }
    if (videodec_handle) {
        SceAvcdecCtrl* ctrl = static_cast<SceAvcdecCtrl*>(videodec_handle);
        sceAvcdecDeleteDecoder(ctrl);
        delete ctrl;
        videodec_handle = nullptr;
    }
    if (g_videodec_memblock >= 0) {
        sceKernelFreeMemBlock(g_videodec_memblock);
        g_videodec_memblock = -1;
    }
    sceVideodecTermLibrary(SCE_VIDEODEC_TYPE_HW_AVCDEC);
    sceSysmoduleUnloadModule(SCE_SYSMODULE_VIDEODEC);
}

