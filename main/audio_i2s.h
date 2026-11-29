#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

typedef struct {
    int16_t sample_delay;
    int16_t vertical_delay;
    int16_t sample_delay_q8;
    int16_t vertical_delay_q8;
    int16_t beam_delay_q8[4];
    uint16_t mic_gain_q15[4];
    uint8_t confidence;
    uint8_t angle_index;
    uint8_t control_flags;
    uint8_t mode_flags;
    uint8_t active_mic_mask;
    uint8_t signal_active;
    uint8_t mic_health_flags[4];
    bool valid;
    bool four_mic;
    uint32_t energy;
    uint32_t noise_floor_energy;
    uint32_t mic_energy[4];
    uint32_t mic_level[4];
    uint32_t frame_counter;
    uint32_t age_ms;
} tater_audio_doa_t;

typedef enum {
    TATER_XMOS_UPDATE_IDLE = 0,
    TATER_XMOS_UPDATE_SKIPPED,
    TATER_XMOS_UPDATE_RUNNING,
    TATER_XMOS_UPDATE_COMPLETE,
    TATER_XMOS_UPDATE_ERROR,
} tater_audio_xmos_update_state_t;

typedef struct {
    bool version_valid;
    uint8_t major;
    uint8_t minor;
    uint8_t patch;
    uint8_t prerelease;
    uint8_t counter;
    uint8_t target_major;
    uint8_t target_minor;
    uint8_t target_patch;
    uint8_t target_prerelease;
    uint8_t target_counter;
    tater_audio_xmos_update_state_t update_state;
    bool update_attempted;
    bool update_required;
    uint8_t progress_percent;
    uint8_t dfu_state;
    uint8_t dfu_status;
} tater_audio_xmos_status_t;

typedef struct {
    char state[24];
    bool controller_present;
    bool attached;
    bool explicit_contract;
    bool negotiation_failed;
    uint8_t device_id;
    uint8_t cc_pin;
    uint8_t source_pdo_count;
    uint8_t tas_power_mode;
    uint16_t requested_voltage_mv;
    uint16_t contract_voltage_mv;
    uint16_t contract_current_ma;
} tater_audio_power_status_t;

typedef struct {
    uint32_t submitted_frames;
    uint32_t completed_frames;
    int64_t completed_at_us;
} tater_audio_render_clock_t;

typedef struct {
    char mode[16];
    char active_output[16];
    bool line_out_connected;
    bool playing;
} tater_audio_output_status_t;

esp_err_t tater_audio_i2s_init(void);
/* Original Atom Echo: release DMA while rebuilding its large wake buffers. */
esp_err_t tater_audio_atom_suspend_microphone(void);
esp_err_t tater_audio_atom_resume_microphone(void);
void tater_audio_i2s_start_task(void);
esp_err_t tater_audio_speaker_begin(void);
esp_err_t tater_audio_write_speaker_frames(const int16_t *stereo_frames, size_t frame_count);
esp_err_t tater_audio_speaker_end(void);
bool tater_audio_speaker_ready(void);
float tater_audio_speaker_level(void);
bool tater_audio_speaker_render_clock_snapshot(tater_audio_render_clock_t *out);
bool tater_audio_doa_snapshot(tater_audio_doa_t *out);
bool tater_audio_xmos_status_snapshot(tater_audio_xmos_status_t *out);
bool tater_audio_power_status_snapshot(tater_audio_power_status_t *out);
esp_err_t tater_audio_sat1_set_output_mode(const char *mode);
bool tater_audio_sat1_output_status_snapshot(tater_audio_output_status_t *out);
esp_err_t tater_audio_sat1_read_buttons(uint8_t *buttons);
esp_err_t tater_audio_xvf3800_control_init(void);
esp_err_t tater_audio_xvf3800_set_led_ring(const uint8_t *rgb, size_t led_count);
esp_err_t tater_audio_xvf3800_set_mute(bool muted);
esp_err_t tater_audio_xvf3800_read_mute(bool *muted);

/* BOX-3 microphone diagnostics; called only by the S3-BOX protocol build. */
typedef struct {
    bool hardware_muted;
    bool codec_ready;
    uint32_t recovery_attempts;
    uint32_t recoveries;
    uint32_t recovery_failures;
    esp_err_t last_error;
} tater_s3_box_mic_status_t;
bool tater_audio_s3_box_mic_muted(void);
bool tater_audio_s3_box_mic_status_snapshot(tater_s3_box_mic_status_t *out);
