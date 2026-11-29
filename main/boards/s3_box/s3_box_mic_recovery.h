#pragma once

#include <stdbool.h>
#include <stdint.h>

/* GPIO1 is the BOX-3's active-low hardware mute status. The switch removes
 * ES7210 power, so unmuting requires register initialization, not just resuming
 * I2S reads. Only exact digital silence is a fault; quiet analog audio is valid.
 * The audio task owns this policy and the microphone codec. */
#define S3_BOX_MIC_UNMUTE_MS 50U
#define S3_BOX_MIC_SETTLE_MS 200U
#define S3_BOX_MIC_ZERO_MS 2000U
#define S3_BOX_MIC_RETRY_MS 5000U

typedef enum {
    S3_BOX_MIC_WAIT,
    S3_BOX_MIC_REINITIALIZE,
    S3_BOX_MIC_STREAM,
} s3_box_mic_action_t;

typedef struct {
    bool hardware_muted;
    bool codec_ready;
    bool zero_active;
    uint64_t zero_since_ms;
    uint64_t retry_after_ms;
    uint64_t settle_until_ms;
    uint32_t attempts;
    uint32_t recoveries;
    uint32_t failures;
} s3_box_mic_recovery_t;

static inline void s3_box_mic_recovery_init(s3_box_mic_recovery_t *s, bool muted, bool ready)
{
    *s = (s3_box_mic_recovery_t){ .hardware_muted = muted, .codec_ready = ready && !muted };
}

static inline s3_box_mic_action_t s3_box_mic_recovery_step(
    s3_box_mic_recovery_t *s, bool muted, uint64_t now_ms)
{
    bool was_muted = s->hardware_muted;
    s->hardware_muted = muted;
    if (muted) {
        s->codec_ready = false;
        s->zero_active = false;
        return S3_BOX_MIC_WAIT;
    }
    if (was_muted) {
        s->codec_ready = false;
        s->retry_after_ms = now_ms + S3_BOX_MIC_UNMUTE_MS;
    }
    if (!s->codec_ready) {
        if (now_ms < s->retry_after_ms) return S3_BOX_MIC_WAIT;
        s->retry_after_ms = now_ms + S3_BOX_MIC_RETRY_MS;
        return S3_BOX_MIC_REINITIALIZE;
    }
    return now_ms < s->settle_until_ms ? S3_BOX_MIC_WAIT : S3_BOX_MIC_STREAM;
}

static inline void s3_box_mic_recovery_result(s3_box_mic_recovery_t *s, bool ok, uint64_t now_ms)
{
    ++s->attempts;
    s->codec_ready = ok;
    s->zero_active = false;
    if (ok) {
        ++s->recoveries;
        s->settle_until_ms = now_ms + S3_BOX_MIC_SETTLE_MS;
    } else {
        ++s->failures;
    }
}

static inline void s3_box_mic_recovery_note_frame(s3_box_mic_recovery_t *s, bool nonzero, uint64_t now_ms)
{
    if (!s->codec_ready || s->hardware_muted) return;
    if (nonzero) {
        s->zero_active = false;
    } else if (!s->zero_active) {
        s->zero_active = true;
        s->zero_since_ms = now_ms;
    } else if (now_ms - s->zero_since_ms >= S3_BOX_MIC_ZERO_MS) {
        s->codec_ready = false;
        s->zero_active = false;
    }
}
