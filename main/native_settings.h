#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "cJSON.h"

typedef struct {
    bool ble_continuous_scan;
    bool wake_audio_streaming;
    uint8_t wake_audio_streaming_version;
    char activation_mode[16];
    char wake_engine[32];
    char wake_word[32];
    char wake_word_url[256];
    char wake_model_revision[65];
    uint32_t wake_settings_generation;
    char wake_sensitivity[24];
    char wake_environment[32];
    float wake_threshold;
    uint8_t wake_sliding_window;
    bool capture_wake_audio;
    bool capture_close_misses;
    float close_miss_threshold;
    char trainer_app_url[128];
    bool room_verifier_enabled;
    char wake_verifier_mode[12];
    uint16_t wake_verifier_window_ms;
    uint16_t wake_verifier_timeout_ms;
    bool wake_sound_enabled;
    char wake_sound[64];
    char wake_sound_url[192];
    bool aec_enabled;
    uint8_t aec_strength_percent;
    uint8_t aec_delay_ms;
    bool continued_chat;
    bool barge_in_enabled;
    uint8_t volume_percent;
    bool muted;
    char audio_output_mode[16];
    uint8_t screen_brightness;
    bool screen_night_mode_enabled;
    uint8_t screen_night_brightness;
    uint16_t screen_night_start_minute;
    uint16_t screen_night_end_minute;
    uint32_t screen_local_time_seconds;
    bool screen_local_time_valid;
    uint8_t led_brightness;
    char led_color[8];
    char led_listening_animation[32];
    char led_thinking_animation[32];
    char led_tool_call_animation[32];
    char led_replying_animation[32];
    char led_music_animation[32];
    char logging_level[16];
} tater_live_settings_t;

void tater_live_settings_init_defaults(void);
void tater_live_settings_reset_wake_audio_streaming(void);
const tater_live_settings_t *tater_live_settings_get(void);
void tater_live_settings_set_volume_percent(uint8_t volume_percent);
uint8_t tater_live_settings_adjust_volume(int delta_percent);
bool tater_live_settings_set_muted(bool muted);
bool tater_live_settings_apply_json(const cJSON *payload);
void tater_live_settings_add_status(cJSON *payload);
bool tater_live_settings_local_seconds(uint32_t *seconds_since_midnight);
bool tater_live_settings_wake_enabled(void);
bool tater_live_settings_push_to_talk_enabled(void);
