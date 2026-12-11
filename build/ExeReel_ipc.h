/*
 * ExeReel_ipc.h - Shared IPC protocol between ExeReel.exe and embedded hook DLLs
 */
#pragma once
#include <stdint.h>

#define EXEREEL_IPC_MAGIC 0x4C525845u /* 'EXRL' */

enum ExeReelMsgType : uint32_t {
    MSG_VIDEO_FRAME  = 1,
    MSG_AUDIO_FORMAT = 2,
    MSG_AUDIO_DATA   = 3,
    MSG_BYE          = 4
};

#pragma pack(push, 1)
struct ExeReelConfig {
    uint32_t magic;
    uint32_t target_fps;
    uint32_t force_w;      /* 0 = do not spoof GetSystemMetrics */
    uint32_t force_h;
    uint32_t max_frames;   /* 0 = unlimited (until exit or F9) */
    uint32_t capture_audio;
};

struct ExeReelPacketHeader {
    uint32_t magic;
    uint32_t type;
    uint32_t payload_bytes;
};

struct ExeReelVideoHeader {
    uint32_t width;
    uint32_t height;
    uint32_t frame_index;
    uint32_t bottom_up;    /* 1 = OpenGL glReadPixels (bottom-up), 0 = D3D11 (top-down) */
};

struct ExeReelAudioFormat {
    uint32_t sample_rate;
    uint16_t channels;
    uint16_t bits_per_sample;
    uint16_t is_float;     /* 1 = IEEE float32, 0 = PCM */
    uint16_t block_align;
};

struct ExeReelAudioChunk {
    uint32_t flags;        /* WHDR_BEGINLOOP=4, WHDR_ENDLOOP=8 */
    uint32_t loops;        /* 0xFFFFFFFF = infinite loop */
    uint32_t data_bytes;
};
#pragma pack(pop)
