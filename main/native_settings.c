#include "native_settings.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "board.h"
#include "ble_proxy.h"
#include "audio_i2s.h"
#include "sendspin_player.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "leds.h"
#include "wake_model_policy.h"
#if TATER_BOARD_ATOM_ECHO
#include "nvs.h"
#endif

static const char *TAG = "tater_settings";

static tater_live_settings_t s_settings;
void tater_live_settings_reset_wake_audio_streaming(void)
{
    s_settings.wake_audio_streaming = false;
    s_settings.wake_audio_streaming_version = 0;
#if TATER_BOARD_ATOM_ECHO
    s_settings.capture_wake_audio = false;
    s_settings.capture_close_misses = false;
    snprintf(s_settings.wake_verifier_mode, sizeof(s_settings.wake_verifier_mode), "off");
#endif
}
static int64_t s_screen_time_sync_us;

static bool valid_activation_mode(const char *mode)
{
    return mode && (strcmp(mode, "wake_word") == 0 || strcmp(mode, "push_to_talk") == 0 || strcmp(mode, "both") == 0);
}

bool tater_live_settings_wake_enabled(void)
{
    return strcmp(s_settings.activation_mode, "push_to_talk") != 0;
}

bool tater_live_settings_push_to_talk_enabled(void)
{
    return strcmp(s_settings.activation_mode, "wake_word") != 0;
}

static void strlcpy_or_empty(char *dst, const char *src, size_t dst_len)
{
    if (!dst || dst_len == 0) {
        return;
    }
    if (!src) {
        dst[0] = '\0';
        return;
    }
    snprintf(dst, dst_len, "%s", src);
}

static bool json_bool(const cJSON *value, bool fallback)
{
    if (cJSON_IsBool(value)) {
        return cJSON_IsTrue(value);
    }
    if (cJSON_IsNumber(value)) {
        return value->valuedouble != 0.0;
    }
    if (cJSON_IsString(value) && value->valuestring) {
        if (strcasecmp(value->valuestring, "true") == 0 || strcmp(value->valuestring, "1") == 0 ||
            strcasecmp(value->valuestring, "yes") == 0 || strcasecmp(value->valuestring, "on") == 0 ||
            strcasecmp(value->valuestring, "enabled") == 0) {
            return true;
        }
        if (strcasecmp(value->valuestring, "false") == 0 || strcmp(value->valuestring, "0") == 0 ||
            strcasecmp(value->valuestring, "no") == 0 || strcasecmp(value->valuestring, "off") == 0 ||
            strcasecmp(value->valuestring, "disabled") == 0) {
            return false;
        }
    }
    return fallback;
}

static float json_float_range(const cJSON *value, float fallback, float min_value, float max_value)
{
    float out = fallback;
    if (cJSON_IsNumber(value)) {
        out = (float)value->valuedouble;
    } else if (cJSON_IsString(value) && value->valuestring) {
        char *end = NULL;
        out = strtof(value->valuestring, &end);
        if (end == value->valuestring) {
            out = fallback;
        }
    }
    if (!isfinite(out)) {
        out = fallback;
    }
    if (out < min_value) {
        out = min_value;
    }
    if (out > max_value) {
        out = max_value;
    }
    return out;
}

static uint8_t json_u8_range(const cJSON *value, uint8_t fallback, uint8_t min_value, uint8_t max_value)
{
    float out = json_float_range(value, fallback, min_value, max_value);
    return (uint8_t)(out + 0.5f);
}

static uint16_t json_u16_range(const cJSON *value, uint16_t fallback, uint16_t min_value, uint16_t max_value)
{
    float out = json_float_range(value, fallback, min_value, max_value);
    return (uint16_t)(out + 0.5f);
}

static uint32_t json_u32_range(const cJSON *value, uint32_t fallback, uint32_t min_value, uint32_t max_value)
{
    double out = fallback;
    if (cJSON_IsNumber(value)) {
        out = value->valuedouble;
    } else if (cJSON_IsString(value) && value->valuestring) {
        char *end = NULL;
        out = strtod(value->valuestring, &end);
        if (end == value->valuestring) {
            out = fallback;
        }
    }
    if (!isfinite(out)) {
        out = fallback;
    }
    if (out < min_value) {
        out = min_value;
    }
    if (out > max_value) {
        out = max_value;
    }
    return (uint32_t)(out + 0.5);
}

static uint16_t json_time_minute(const cJSON *value, uint16_t fallback)
{
    if (cJSON_IsNumber(value)) {
        return json_u16_range(value, fallback, 0, 1439);
    }
    if (!cJSON_IsString(value) || !value->valuestring) {
        return fallback;
    }
    int hour = -1;
    int minute = -1;
    char trailing = '\0';
    if (sscanf(value->valuestring, "%d:%d%c", &hour, &minute, &trailing) != 2
            || hour < 0
            || hour > 23
            || minute < 0
            || minute > 59) {
        return fallback;
    }
    return (uint16_t)((hour * 60) + minute);
}

void tater_live_settings_init_defaults(void)
{
    strlcpy_or_empty(s_settings.activation_mode, TATER_BOARD_ATOM_ECHO ? "both" : "wake_word", sizeof(s_settings.activation_mode));
#if TATER_BOARD_ATOM_ECHO
    nvs_handle_t options;
    if (nvs_open("atom_voice", NVS_READONLY, &options) == ESP_OK) {
        char mode[sizeof(s_settings.activation_mode)] = {0};
        size_t size = sizeof(mode);
        if (nvs_get_str(options, "activation", mode, &size) == ESP_OK && valid_activation_mode(mode)) {
            strlcpy_or_empty(s_settings.activation_mode, mode, sizeof(s_settings.activation_mode));
        }
        nvs_close(options);
    }
#endif
    strlcpy_or_empty(s_settings.wake_engine, "micro_wake_word", sizeof(s_settings.wake_engine));
    strlcpy_or_empty(s_settings.wake_word, "hey_tater", sizeof(s_settings.wake_word));
    strlcpy_or_empty(s_settings.wake_word_url, "", sizeof(s_settings.wake_word_url));
    strlcpy_or_empty(s_settings.wake_model_revision, "", sizeof(s_settings.wake_model_revision));
    s_settings.wake_settings_generation = 0;
#if TATER_BOARD_SAT1
    strlcpy_or_empty(s_settings.wake_sensitivity, "high", sizeof(s_settings.wake_sensitivity));
#else
    strlcpy_or_empty(s_settings.wake_sensitivity, "normal", sizeof(s_settings.wake_sensitivity));
#endif
#if TATER_BOARD_SAT1
    strlcpy_or_empty(s_settings.wake_environment, "far_field", sizeof(s_settings.wake_environment));
#else
    strlcpy_or_empty(s_settings.wake_environment, "balanced", sizeof(s_settings.wake_environment));
#endif
    s_settings.wake_threshold = 0.97f;
    s_settings.wake_sliding_window = 5;
    s_settings.capture_wake_audio = false;
    s_settings.capture_close_misses = false;
    s_settings.close_miss_threshold = 0.80f;
    strlcpy_or_empty(s_settings.trainer_app_url, "http://trainer.local:8789", sizeof(s_settings.trainer_app_url));
    s_settings.room_verifier_enabled = true;
    strlcpy_or_empty(s_settings.wake_verifier_mode, "off", sizeof(s_settings.wake_verifier_mode));
    s_settings.wake_verifier_window_ms = TATER_BOARD_ATOM_ECHO ? 1500 : 1000;
    s_settings.wake_verifier_timeout_ms = 500;
    s_settings.wake_sound_enabled = false;
    strlcpy_or_empty(s_settings.wake_sound, "no_sound", sizeof(s_settings.wake_sound));
    strlcpy_or_empty(s_settings.wake_sound_url, "", sizeof(s_settings.wake_sound_url));
    s_settings.aec_enabled = false;
    s_settings.aec_strength_percent = 70;
    s_settings.aec_delay_ms = 85;
    s_settings.continued_chat = true;
    s_settings.barge_in_enabled = false;
    s_settings.volume_percent = 80;
    s_settings.muted = false;
    strlcpy_or_empty(s_settings.audio_output_mode, "auto", sizeof(s_settings.audio_output_mode));
    s_settings.screen_brightness = 80;
    s_settings.screen_night_mode_enabled = false;
    s_settings.screen_night_brightness = 10;
    s_settings.screen_night_start_minute = 22 * 60;
    s_settings.screen_night_end_minute = 7 * 60;
    s_settings.screen_local_time_seconds = 0;
    s_settings.screen_local_time_valid = false;
    s_screen_time_sync_us = 0;
    s_settings.led_brightness = 80;
    strlcpy_or_empty(s_settings.led_color, "#ff5a1f", sizeof(s_settings.led_color));
    strlcpy_or_empty(s_settings.led_listening_animation, "directional", sizeof(s_settings.led_listening_animation));
    strlcpy_or_empty(s_settings.led_thinking_animation, "sparkle", sizeof(s_settings.led_thinking_animation));
    strlcpy_or_empty(s_settings.led_tool_call_animation, "ping_pong", sizeof(s_settings.led_tool_call_animation));
#if TATER_BOARD_S3_BOX
    strlcpy_or_empty(s_settings.led_replying_animation, "voice_ring", sizeof(s_settings.led_replying_animation));
#else
    strlcpy_or_empty(s_settings.led_replying_animation, "audio_glow", sizeof(s_settings.led_replying_animation));
#endif
    strlcpy_or_empty(s_settings.led_music_animation, "music_bars", sizeof(s_settings.led_music_animation));
    strlcpy_or_empty(s_settings.logging_level, "info", sizeof(s_settings.logging_level));
#if TATER_BOARD_S3_BOX
    tater_leds_set_brightness(s_settings.screen_brightness);
#else
    tater_leds_set_brightness(s_settings.led_brightness);
#endif
}

const tater_live_settings_t *tater_live_settings_get(void)
{
    return &s_settings;
}

void tater_live_settings_set_volume_percent(uint8_t volume_percent)
{
    if (volume_percent > 100) {
        volume_percent = 100;
    }
    s_settings.volume_percent = volume_percent;
    tater_sendspin_set_volume(volume_percent);
}

uint8_t tater_live_settings_adjust_volume(int delta_percent)
{
    int next = (int)s_settings.volume_percent + delta_percent;
    if (next < 0) {
        next = 0;
    } else if (next > 100) {
        next = 100;
    }
    s_settings.volume_percent = (uint8_t)next;
    tater_sendspin_set_volume(s_settings.volume_percent);
    return s_settings.volume_percent;
}

bool tater_live_settings_set_muted(bool muted)
{
    s_settings.muted = muted;
#if TATER_BOARD_RESPEAKER_XVF3800
    ESP_ERROR_CHECK_WITHOUT_ABORT(tater_audio_xvf3800_set_mute(muted));
#endif
    return s_settings.muted;
}

bool tater_live_settings_apply_json(const cJSON *payload)
{
    if (!cJSON_IsObject(payload)) {
        return false;
    }

    const cJSON *ble_continuous = cJSON_GetObjectItemCaseSensitive(payload, "ble_continuous_scan");
    if (ble_continuous) {
        if (!cJSON_IsBool(ble_continuous)
                || !tater_ble_proxy_set_continuous(cJSON_IsTrue(ble_continuous))) return false;
        s_settings.ble_continuous_scan = cJSON_IsTrue(ble_continuous);
    }

    const cJSON *wake_engine = cJSON_GetObjectItem(payload, "wake_engine");
    const cJSON *activation_mode = cJSON_GetObjectItem(payload, "activation_mode");
    bool options_changed = false;
    if (cJSON_IsString(activation_mode) && valid_activation_mode(activation_mode->valuestring)
            && strcmp(s_settings.activation_mode, activation_mode->valuestring) != 0) {
        strlcpy_or_empty(s_settings.activation_mode, activation_mode->valuestring, sizeof(s_settings.activation_mode));
        options_changed = true;
    }
#if TATER_BOARD_ATOM_ECHO
    if (options_changed) {
        nvs_handle_t options;
        if (nvs_open("atom_voice", NVS_READWRITE, &options) == ESP_OK) {
            esp_err_t err = nvs_set_str(options, "activation", s_settings.activation_mode);
            if (err == ESP_OK) err = nvs_commit(options);
            nvs_close(options);
            ESP_ERROR_CHECK_WITHOUT_ABORT(err);
        }
    }
#else
    (void)options_changed;
#endif
    const cJSON *wake_word = cJSON_GetObjectItem(payload, "wake_word");
    const cJSON *wake_word_url = cJSON_GetObjectItem(payload, "wake_word_url");
    const cJSON *wake_model_revision = cJSON_GetObjectItem(payload, "wake_model_revision");
    const cJSON *wake_sensitivity = cJSON_GetObjectItem(payload, "wake_sensitivity");
    const cJSON *wake_environment = cJSON_GetObjectItem(payload, "wake_environment");
    const cJSON *wake_threshold = cJSON_GetObjectItem(payload, "wake_threshold");
    const cJSON *wake_sliding_window = cJSON_GetObjectItem(payload, "wake_sliding_window");
    const cJSON *capture_wake_audio = cJSON_GetObjectItem(payload, "capture_wake_audio");
    s_settings.wake_audio_streaming = json_bool(cJSON_GetObjectItem(payload, "wake_audio_streaming"), s_settings.wake_audio_streaming);
    s_settings.wake_audio_streaming_version = json_u8_range(
        cJSON_GetObjectItem(payload, "wake_audio_streaming_version"), s_settings.wake_audio_streaming_version, 0, 2);
    if (!s_settings.wake_audio_streaming) s_settings.wake_audio_streaming_version = 0;
#if TATER_BOARD_ATOM_ECHO
    if (s_settings.wake_audio_streaming) s_settings.wake_audio_streaming_version = 1;
#endif
    const cJSON *capture_close_misses = cJSON_GetObjectItem(payload, "capture_close_misses");
    const cJSON *close_miss_threshold = cJSON_GetObjectItem(payload, "close_miss_threshold");
    const cJSON *trainer_app_url = cJSON_GetObjectItem(payload, "trainer_app_url");
    const cJSON *wake_verifier_mode = cJSON_GetObjectItem(payload, "wake_verifier_mode");
    const cJSON *wake_verifier_window_ms = cJSON_GetObjectItem(payload, "wake_verifier_window_ms");
    const cJSON *wake_verifier_timeout_ms = cJSON_GetObjectItem(payload, "wake_verifier_timeout_ms");
    const cJSON *wake_sound_enabled = cJSON_GetObjectItem(payload, "wake_sound_enabled");
    const cJSON *wake_sound = cJSON_GetObjectItem(payload, "wake_sound");
    const cJSON *wake_sound_url = cJSON_GetObjectItem(payload, "wake_sound_url");
    const cJSON *aec_enabled = cJSON_GetObjectItem(payload, "aec_enabled");
    const cJSON *aec_strength_percent = cJSON_GetObjectItem(payload, "aec_strength_percent");
    const cJSON *aec_delay_ms = cJSON_GetObjectItem(payload, "aec_delay_ms");
    const cJSON *continued_chat = cJSON_GetObjectItem(payload, "continued_chat");
    const cJSON *barge_in_enabled = cJSON_GetObjectItem(payload, "barge_in_enabled");
    const cJSON *volume_percent = cJSON_GetObjectItem(payload, "volume_percent");
    const cJSON *muted = cJSON_GetObjectItem(payload, "muted");
    const cJSON *output_channel_mode = cJSON_GetObjectItem(payload, "output_channel_mode");
    const cJSON *audio_output_mode = cJSON_GetObjectItem(payload, "audio_output_mode");
    const cJSON *screen_brightness = cJSON_GetObjectItem(payload, "screen_brightness");
    const cJSON *screen_night_mode_enabled = cJSON_GetObjectItem(payload, "screen_night_mode_enabled");
    const cJSON *screen_night_brightness = cJSON_GetObjectItem(payload, "screen_night_brightness");
    const cJSON *screen_night_start = cJSON_GetObjectItem(payload, "screen_night_start");
    const cJSON *screen_night_end = cJSON_GetObjectItem(payload, "screen_night_end");
    const cJSON *screen_local_time_seconds = cJSON_GetObjectItem(payload, "screen_local_time_seconds");
    const cJSON *led_brightness = cJSON_GetObjectItem(payload, "led_brightness");
    const cJSON *led_color = cJSON_GetObjectItem(payload, "led_color");
    const cJSON *led_listening_animation = cJSON_GetObjectItem(payload, "led_listening_animation");
    const cJSON *led_thinking_animation = cJSON_GetObjectItem(payload, "led_thinking_animation");
    const cJSON *led_tool_call_animation = cJSON_GetObjectItem(payload, "led_tool_call_animation");
    const cJSON *led_replying_animation = cJSON_GetObjectItem(payload, "led_replying_animation");
    const cJSON *led_music_animation = cJSON_GetObjectItem(payload, "led_music_animation");
    const cJSON *logging_level = cJSON_GetObjectItem(payload, "logging_level");

    char previous_wake_word[sizeof(s_settings.wake_word)];
    char previous_wake_word_url[sizeof(s_settings.wake_word_url)];
    char previous_wake_model_revision[sizeof(s_settings.wake_model_revision)];
    strlcpy_or_empty(previous_wake_word, s_settings.wake_word, sizeof(previous_wake_word));
    strlcpy_or_empty(previous_wake_word_url, s_settings.wake_word_url, sizeof(previous_wake_word_url));
    strlcpy_or_empty(
        previous_wake_model_revision,
        s_settings.wake_model_revision,
        sizeof(previous_wake_model_revision)
    );

    if (cJSON_IsString(wake_engine) && wake_engine->valuestring && wake_engine->valuestring[0]) {
        strlcpy_or_empty(s_settings.wake_engine, wake_engine->valuestring, sizeof(s_settings.wake_engine));
    }
    if (cJSON_IsString(wake_word) && wake_word->valuestring && wake_word->valuestring[0]) {
        strlcpy_or_empty(s_settings.wake_word, wake_word->valuestring, sizeof(s_settings.wake_word));
    }
    if (cJSON_IsString(wake_word_url) && wake_word_url->valuestring) {
        strlcpy_or_empty(s_settings.wake_word_url, wake_word_url->valuestring, sizeof(s_settings.wake_word_url));
    }
    if (cJSON_IsString(wake_model_revision) && wake_model_revision->valuestring) {
        strlcpy_or_empty(
            s_settings.wake_model_revision,
            wake_model_revision->valuestring,
            sizeof(s_settings.wake_model_revision)
        );
    }
    if (cJSON_IsString(wake_sensitivity) && wake_sensitivity->valuestring && wake_sensitivity->valuestring[0]) {
        strlcpy_or_empty(s_settings.wake_sensitivity, wake_sensitivity->valuestring, sizeof(s_settings.wake_sensitivity));
    }
    if (cJSON_IsString(wake_environment) && wake_environment->valuestring && wake_environment->valuestring[0]) {
        strlcpy_or_empty(s_settings.wake_environment, wake_environment->valuestring, sizeof(s_settings.wake_environment));
    }
    s_settings.wake_threshold = json_float_range(wake_threshold, s_settings.wake_threshold, 0.01f, 0.99f);
    s_settings.wake_sliding_window = json_u8_range(wake_sliding_window, s_settings.wake_sliding_window, 1, 10);
    s_settings.capture_wake_audio = json_bool(capture_wake_audio, s_settings.capture_wake_audio);
    s_settings.capture_close_misses = json_bool(capture_close_misses, s_settings.capture_close_misses);
    s_settings.close_miss_threshold = json_float_range(close_miss_threshold, s_settings.close_miss_threshold, 0.01f, 0.99f);
    if (cJSON_IsString(trainer_app_url) && trainer_app_url->valuestring) {
        strlcpy_or_empty(s_settings.trainer_app_url, trainer_app_url->valuestring, sizeof(s_settings.trainer_app_url));
    }
#if defined(TATER_ROOM_VERIFIER_ENABLED)
    s_settings.room_verifier_enabled = json_bool(cJSON_GetObjectItemCaseSensitive(payload, "room_verifier_enabled"),
        s_settings.room_verifier_enabled);
#endif
    if (cJSON_IsString(wake_verifier_mode) && wake_verifier_mode->valuestring) {
        const char *mode = wake_verifier_mode->valuestring;
        if (strcmp(mode, "observe") == 0 || strcmp(mode, "enforce") == 0) {
            strlcpy_or_empty(s_settings.wake_verifier_mode, mode, sizeof(s_settings.wake_verifier_mode));
        } else {
            strlcpy_or_empty(s_settings.wake_verifier_mode, "off", sizeof(s_settings.wake_verifier_mode));
        }
    }
    s_settings.wake_verifier_window_ms = json_u16_range(
        wake_verifier_window_ms,
        s_settings.wake_verifier_window_ms,
        500,
        2000
    );
    s_settings.wake_verifier_timeout_ms = json_u16_range(
        wake_verifier_timeout_ms,
        s_settings.wake_verifier_timeout_ms,
        100,
        2000
    );
    s_settings.wake_sound_enabled = json_bool(wake_sound_enabled, s_settings.wake_sound_enabled);
    if (cJSON_IsString(wake_sound) && wake_sound->valuestring && wake_sound->valuestring[0]) {
        strlcpy_or_empty(s_settings.wake_sound, wake_sound->valuestring, sizeof(s_settings.wake_sound));
    }
    if (cJSON_IsString(wake_sound_url) && wake_sound_url->valuestring) {
        strlcpy_or_empty(s_settings.wake_sound_url, wake_sound_url->valuestring, sizeof(s_settings.wake_sound_url));
    }
    s_settings.aec_enabled = json_bool(aec_enabled, s_settings.aec_enabled);
    s_settings.aec_strength_percent = json_u8_range(aec_strength_percent, s_settings.aec_strength_percent, 0, 100);
    s_settings.aec_delay_ms = json_u8_range(aec_delay_ms, s_settings.aec_delay_ms, 0, 220);
    s_settings.continued_chat = json_bool(continued_chat, s_settings.continued_chat);
    s_settings.barge_in_enabled = json_bool(barge_in_enabled, s_settings.barge_in_enabled);
    tater_live_settings_set_volume_percent(
        json_u8_range(volume_percent, s_settings.volume_percent, 0, 100)
    );
    bool next_muted = json_bool(muted, s_settings.muted);
    tater_live_settings_set_muted(next_muted);
    if (cJSON_IsString(output_channel_mode) && output_channel_mode->valuestring) {
        if (!tater_sendspin_set_output_channel_mode(output_channel_mode->valuestring)) {
            ESP_LOGW(TAG, "ignoring invalid Sendspin output channel mode=%s", output_channel_mode->valuestring);
        }
    }
    if (cJSON_IsString(audio_output_mode) && audio_output_mode->valuestring) {
        const char *mode = audio_output_mode->valuestring;
        bool valid_mode = strcasecmp(mode, "auto") == 0 ||
                          strcasecmp(mode, "internal") == 0 ||
                          strcasecmp(mode, "aux") == 0 ||
                          strcasecmp(mode, "both") == 0;
        if (valid_mode) {
            strlcpy_or_empty(s_settings.audio_output_mode, mode, sizeof(s_settings.audio_output_mode));
#if TATER_BOARD_SAT1
            esp_err_t output_err = tater_audio_sat1_set_output_mode(mode);
            if (output_err != ESP_OK) {
                ESP_LOGW(TAG, "could not apply Sat1 audio output mode=%s err=%s", mode, esp_err_to_name(output_err));
            }
#endif
        } else {
            ESP_LOGW(TAG, "ignoring invalid audio output mode=%s", mode);
        }
    }
    s_settings.screen_brightness = json_u8_range(
        screen_brightness,
        s_settings.screen_brightness,
        0,
        100
    );
    s_settings.screen_night_mode_enabled = json_bool(
        screen_night_mode_enabled,
        s_settings.screen_night_mode_enabled
    );
    s_settings.screen_night_brightness = json_u8_range(
        screen_night_brightness,
        s_settings.screen_night_brightness,
        0,
        100
    );
    s_settings.screen_night_start_minute = json_time_minute(
        screen_night_start,
        s_settings.screen_night_start_minute
    );
    s_settings.screen_night_end_minute = json_time_minute(
        screen_night_end,
        s_settings.screen_night_end_minute
    );
    if (cJSON_IsNumber(screen_local_time_seconds) || cJSON_IsString(screen_local_time_seconds)) {
        s_settings.screen_local_time_seconds = json_u32_range(
            screen_local_time_seconds,
            s_settings.screen_local_time_seconds,
            0,
            (24 * 60 * 60) - 1
        );
        s_settings.screen_local_time_valid = true;
        s_screen_time_sync_us = esp_timer_get_time();
    }
    s_settings.led_brightness = json_u8_range(led_brightness, s_settings.led_brightness, 0, 100);
    if (cJSON_IsString(led_color) && led_color->valuestring && led_color->valuestring[0]) {
        strlcpy_or_empty(s_settings.led_color, led_color->valuestring, sizeof(s_settings.led_color));
    }
    if (cJSON_IsString(led_listening_animation) && led_listening_animation->valuestring && led_listening_animation->valuestring[0]) {
        strlcpy_or_empty(s_settings.led_listening_animation, led_listening_animation->valuestring, sizeof(s_settings.led_listening_animation));
    }
    if (cJSON_IsString(led_thinking_animation) && led_thinking_animation->valuestring && led_thinking_animation->valuestring[0]) {
        strlcpy_or_empty(s_settings.led_thinking_animation, led_thinking_animation->valuestring, sizeof(s_settings.led_thinking_animation));
    }
    if (cJSON_IsString(led_tool_call_animation) && led_tool_call_animation->valuestring && led_tool_call_animation->valuestring[0]) {
        strlcpy_or_empty(s_settings.led_tool_call_animation, led_tool_call_animation->valuestring, sizeof(s_settings.led_tool_call_animation));
    }
    if (cJSON_IsString(led_replying_animation) && led_replying_animation->valuestring && led_replying_animation->valuestring[0]) {
        strlcpy_or_empty(s_settings.led_replying_animation, led_replying_animation->valuestring, sizeof(s_settings.led_replying_animation));
    }
    if (cJSON_IsString(led_music_animation) && led_music_animation->valuestring && led_music_animation->valuestring[0]) {
        strlcpy_or_empty(s_settings.led_music_animation, led_music_animation->valuestring, sizeof(s_settings.led_music_animation));
    }
#if TATER_BOARD_S3_BOX
    tater_leds_set_brightness(s_settings.screen_brightness);
#else
    tater_leds_set_brightness(s_settings.led_brightness);
#endif
    if (cJSON_IsString(logging_level) && logging_level->valuestring && logging_level->valuestring[0]) {
        strlcpy_or_empty(s_settings.logging_level, logging_level->valuestring, sizeof(s_settings.logging_level));
    }
#if TATER_BOARD_ATOM_ECHO
    /* These workloads require PSRAM or a simultaneous playback/mic path. */
    if (!s_settings.wake_audio_streaming) tater_live_settings_reset_wake_audio_streaming();
    /* A shorter tail can lose the wake phrase before MWW confirms it. Keep
     * the full bounded window on Atom, independent of larger-board tuning. */
    s_settings.wake_verifier_window_ms = 1500;
    s_settings.barge_in_enabled = false;
    s_settings.aec_enabled = false;
    s_settings.wake_sound_url[0] = '\0';
#endif
    if (tater_wake_model_config_changed(
            previous_wake_word,
            previous_wake_word_url,
            previous_wake_model_revision,
            s_settings.wake_word,
            s_settings.wake_word_url,
            s_settings.wake_model_revision)) {
        s_settings.wake_settings_generation++;
    }

    ESP_LOGI(
        TAG,
        "live settings applied wake_engine=%s wake_word=%s wake_word_url=%s wake_gen=%u sensitivity=%s environment=%s threshold=%.2f window=%u capture_wake=%d capture_close=%d close_threshold=%.2f verifier=%s/%ums/%ums wake_sound=%d/%s aec=%d/%u/%ums continued_chat=%d barge_in=%d volume=%u muted=%d output=%s screen=%u night=%d/%u/%u-%u led=%u color=%s animations=%s/%s/%s/%s/%s logging=%s",
        s_settings.wake_engine,
        s_settings.wake_word,
        s_settings.wake_word_url,
        (unsigned)s_settings.wake_settings_generation,
        s_settings.wake_sensitivity,
        s_settings.wake_environment,
        (double)s_settings.wake_threshold,
        s_settings.wake_sliding_window,
        s_settings.capture_wake_audio,
        s_settings.capture_close_misses,
        (double)s_settings.close_miss_threshold,
        s_settings.wake_verifier_mode,
        s_settings.wake_verifier_window_ms,
        s_settings.wake_verifier_timeout_ms,
        s_settings.wake_sound_enabled,
        s_settings.wake_sound,
        s_settings.aec_enabled,
        s_settings.aec_strength_percent,
        s_settings.aec_delay_ms,
        s_settings.continued_chat,
        s_settings.barge_in_enabled,
        s_settings.volume_percent,
        s_settings.muted,
        s_settings.audio_output_mode,
        s_settings.screen_brightness,
        s_settings.screen_night_mode_enabled,
        s_settings.screen_night_brightness,
        s_settings.screen_night_start_minute,
        s_settings.screen_night_end_minute,
        s_settings.led_brightness,
        s_settings.led_color,
        s_settings.led_listening_animation,
        s_settings.led_thinking_animation,
        s_settings.led_tool_call_animation,
        s_settings.led_replying_animation,
        s_settings.led_music_animation,
        s_settings.logging_level
    );
    return true;
}

void tater_live_settings_add_status(cJSON *payload)
{
    if (!cJSON_IsObject(payload)) {
        return;
    }
    cJSON *settings = cJSON_CreateObject();
    cJSON_AddStringToObject(settings, "activation_mode", s_settings.activation_mode);
    cJSON_AddStringToObject(settings, "wake_engine", s_settings.wake_engine);
    cJSON_AddStringToObject(settings, "wake_word", s_settings.wake_word);
    cJSON_AddStringToObject(settings, "wake_word_url", s_settings.wake_word_url);
    cJSON_AddStringToObject(settings, "wake_model_revision", s_settings.wake_model_revision);
    cJSON_AddNumberToObject(settings, "wake_settings_generation", s_settings.wake_settings_generation);
    cJSON_AddStringToObject(settings, "wake_sensitivity", s_settings.wake_sensitivity);
    cJSON_AddStringToObject(settings, "wake_environment", s_settings.wake_environment);
    cJSON_AddNumberToObject(settings, "wake_threshold", s_settings.wake_threshold);
    cJSON_AddNumberToObject(settings, "wake_sliding_window", s_settings.wake_sliding_window);
    cJSON_AddBoolToObject(settings, "capture_wake_audio", s_settings.capture_wake_audio);
    cJSON_AddBoolToObject(settings, "capture_close_misses", s_settings.capture_close_misses);
    cJSON_AddNumberToObject(settings, "close_miss_threshold", s_settings.close_miss_threshold);
    cJSON_AddStringToObject(settings, "trainer_app_url", s_settings.trainer_app_url);
#if defined(TATER_ROOM_VERIFIER_ENABLED)
    cJSON_AddBoolToObject(settings, "room_verifier_enabled", s_settings.room_verifier_enabled);
#endif
    cJSON_AddStringToObject(settings, "wake_verifier_mode", s_settings.wake_verifier_mode);
    cJSON_AddNumberToObject(settings, "wake_verifier_window_ms", s_settings.wake_verifier_window_ms);
    cJSON_AddNumberToObject(settings, "wake_verifier_timeout_ms", s_settings.wake_verifier_timeout_ms);
    cJSON_AddBoolToObject(settings, "wake_sound_enabled", s_settings.wake_sound_enabled);
    cJSON_AddBoolToObject(settings, "ble_continuous_scan", s_settings.ble_continuous_scan);
    cJSON_AddStringToObject(settings, "wake_sound", s_settings.wake_sound);
    cJSON_AddStringToObject(settings, "wake_sound_url", s_settings.wake_sound_url);
    cJSON_AddBoolToObject(settings, "aec_enabled", s_settings.aec_enabled);
    cJSON_AddNumberToObject(settings, "aec_strength_percent", s_settings.aec_strength_percent);
    cJSON_AddNumberToObject(settings, "aec_delay_ms", s_settings.aec_delay_ms);
    cJSON_AddBoolToObject(settings, "continued_chat", s_settings.continued_chat);
    cJSON_AddBoolToObject(settings, "barge_in_enabled", s_settings.barge_in_enabled);
    cJSON_AddNumberToObject(settings, "volume_percent", s_settings.volume_percent);
    cJSON_AddBoolToObject(settings, "muted", s_settings.muted);
    cJSON_AddStringToObject(settings, "output_channel_mode", tater_sendspin_output_channel_mode());
#if TATER_BOARD_SAT1
    cJSON_AddStringToObject(settings, "audio_output_mode", s_settings.audio_output_mode);
#endif
    cJSON_AddNumberToObject(settings, "screen_brightness", s_settings.screen_brightness);
    cJSON_AddBoolToObject(settings, "screen_night_mode_enabled", s_settings.screen_night_mode_enabled);
    cJSON_AddNumberToObject(settings, "screen_night_brightness", s_settings.screen_night_brightness);
    cJSON_AddNumberToObject(settings, "screen_night_start_minute", s_settings.screen_night_start_minute);
    cJSON_AddNumberToObject(settings, "screen_night_end_minute", s_settings.screen_night_end_minute);
    cJSON_AddBoolToObject(settings, "screen_local_time_valid", s_settings.screen_local_time_valid);
    cJSON_AddNumberToObject(settings, "led_brightness", s_settings.led_brightness);
    cJSON_AddStringToObject(settings, "led_color", s_settings.led_color);
    cJSON_AddStringToObject(settings, "led_listening_animation", s_settings.led_listening_animation);
    cJSON_AddStringToObject(settings, "led_thinking_animation", s_settings.led_thinking_animation);
    cJSON_AddStringToObject(settings, "led_tool_call_animation", s_settings.led_tool_call_animation);
    cJSON_AddStringToObject(settings, "led_replying_animation", s_settings.led_replying_animation);
    cJSON_AddStringToObject(settings, "led_music_animation", s_settings.led_music_animation);
    cJSON_AddStringToObject(settings, "logging_level", s_settings.logging_level);
    cJSON_AddItemToObject(payload, "live_settings", settings);
}

bool tater_live_settings_local_seconds(uint32_t *seconds_since_midnight)
{
    if (!seconds_since_midnight || !s_settings.screen_local_time_valid || s_screen_time_sync_us <= 0) {
        return false;
    }
    int64_t elapsed_us = esp_timer_get_time() - s_screen_time_sync_us;
    if (elapsed_us < 0) {
        elapsed_us = 0;
    }
    uint32_t elapsed_seconds = (uint32_t)(elapsed_us / 1000000LL);
    *seconds_since_midnight = (s_settings.screen_local_time_seconds + elapsed_seconds) % (24 * 60 * 60);
    return true;
}
