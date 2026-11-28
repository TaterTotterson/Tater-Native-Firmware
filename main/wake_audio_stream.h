#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define TATER_WAKE_AUDIO_ENFORCE 1
#define TATER_WAKE_AUDIO_VERIFY 2
#define TATER_WAKE_AUDIO_CAPTURE_WAKE 4
#define TATER_WAKE_AUDIO_CAPTURE_CLOSE 8
#define TATER_WAKE_AUDIO_MAX_SAMPLES 24000
#define TATER_WAKE_AUDIO_NATIVE_MAX_SAMPLES 48000
#define TATER_WAKE_AUDIO_CHUNK_BYTES 1024
#define TATER_WAKE_AUDIO_BEGIN 1
#define TATER_WAKE_AUDIO_DATA 2
#define TATER_WAKE_AUDIO_END 3
#define TATER_WAKE_AUDIO_CANCEL 4

/* TWA2: one complete binary WebSocket message per chunk, <= 1056 bytes.
 * Header: magic[4], version:u8, kind:u8, flags:u16, id:u32, rate:u32,
 * total_samples:u32, verification_samples:u32, offset_samples:u32,
 * metadata_bytes:u32; all integers little-endian. BEGIN carries JSON;
 * DATA carries PCM16; END permits trainer forwarding; CANCEL discards it.
 * Verification tail arrives first, then the remaining prefix during idle.
 * Each PCM sample is sent once, and live audio may run between messages.
 */

typedef struct {
    uint32_t request_id;
    uint64_t start_sample;
    uint32_t sample_count;
    uint32_t verification_samples;
    uint16_t flags;
    char wake_word[32];
    char profile[32];
    char probability_history[128];
    float maximum, average, cutoff, peak_cutoff, rise;
    uint8_t active_windows, minimum_windows;
} tater_wake_audio_request_t;
