#pragma once

#include <stddef.h>
#include <stdint.h>

/* Two seconds of 16 kHz PCM without requiring one 64 KB heap allocation. */
#define TATER_AUDIO_SEGMENT_COUNT 64
#define TATER_AUDIO_SEGMENT_SAMPLES 500
#define TATER_AUDIO_SEGMENT_CAPACITY (TATER_AUDIO_SEGMENT_COUNT * TATER_AUDIO_SEGMENT_SAMPLES)

typedef struct {
    int16_t *blocks[TATER_AUDIO_SEGMENT_COUNT];
    size_t start;
} tater_segmented_audio_t;

static inline int16_t *tater_segmented_audio_sample(const tater_segmented_audio_t *audio, size_t index)
{
    size_t offset = (audio->start + index) % TATER_AUDIO_SEGMENT_CAPACITY;
    return &audio->blocks[offset / TATER_AUDIO_SEGMENT_SAMPLES][offset % TATER_AUDIO_SEGMENT_SAMPLES];
}
