#pragma once
#include "wake_audio_stream.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cJSON.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t tater_wake_engine_init(void);
bool tater_wake_engine_ready(void);
bool tater_wake_engine_background_download_active(void);
void tater_wake_engine_reset(void);
void tater_wake_engine_note_audio(const int16_t *pcm, size_t sample_count);
void tater_wake_engine_process(const int16_t *pcm, size_t sample_count);
void tater_wake_engine_poll(void);
bool tater_wake_engine_read_capture_samples(uint64_t first_sample, int16_t *output, size_t count);
void tater_wake_engine_wake_audio_sent(uint32_t request_id, bool ok);
void tater_wake_engine_capture_result(uint32_t request_id, bool ok, const char *reason);
void tater_wake_engine_capture_cancelled(uint32_t request_id);
bool tater_wake_engine_capture_idle(void);
/* Atom Echo can exercise local models over USB while its setup AP is active. */
void tater_wake_engine_set_setup_diagnostics(bool enabled);
bool tater_wake_engine_prepare_playback(void);
void tater_wake_engine_finish_playback(void);
void tater_wake_engine_set_timer_stop_mode(bool enabled);
void tater_wake_engine_add_status(cJSON *payload);
void tater_wake_engine_verification_result(
    uint32_t request_id,
    bool accepted,
    bool fail_open,
    const char *reason
);

#ifdef __cplusplus
}
#endif
