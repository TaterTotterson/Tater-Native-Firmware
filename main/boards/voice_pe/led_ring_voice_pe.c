#include "leds.h"

#include <math.h>
#include <stdint.h>
#include <string.h>
#include <strings.h>

#include "audio_i2s.h"
#include "board.h"
#include "doa_direction_memory.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "led_strip.h"
#include "native_settings.h"

#if !TATER_BOARD_S3_BOX && !TATER_BOARD_ATOM_ECHO

static const char *TAG = "tater_leds";

static bool s_led_ready;
#if TATER_BOARD_RESPEAKER_XVF3800
static uint8_t s_xvf_pixels[TATER_LED_COUNT * 3];
static uint8_t s_xvf_last_pixels[TATER_LED_COUNT * 3];
static bool s_xvf_last_frame_valid;
#else
static led_strip_handle_t s_strip;
#endif
static volatile tater_state_t s_state = TATER_STATE_DISCONNECTED;
static uint8_t s_brightness = 80;
static uint32_t s_state_epoch;

typedef struct {
    uint8_t r;
    uint8_t g;
    uint8_t b;
} rgb_t;

static portMUX_TYPE s_music_visual_lock = portMUX_INITIALIZER_UNLOCKED;
static bool s_music_active;
static bool s_music_color_valid;
static rgb_t s_music_color;
static float s_music_visual_level;
static int64_t s_music_visual_updated_us;
static int64_t s_music_transient_us;
static float s_music_spectrum[TATER_LED_COUNT];
static size_t s_music_spectrum_count;
static int64_t s_music_spectrum_updated_us;

static const rgb_t TATER_ORANGE = {227, 36, 0};
static const rgb_t TATER_BLUE = {30, 90, 255};
static const rgb_t TATER_WARM_WHITE = {255, 227, 181};
static const rgb_t TATER_RED = {255, 0, 24};
static const rgb_t TATER_GREEN = {57, 212, 160};
static const rgb_t TATER_VOICE_DEFAULT = {255, 90, 31};

static uint32_t s_render_epoch;
static uint32_t s_animation_tick;
static volatile uint8_t s_setup_feedback_mode;
static volatile uint8_t s_setup_feedback_value;
static volatile uint8_t s_setup_feedback_total;
static volatile uint8_t s_button_feedback_mode;
static volatile uint8_t s_button_feedback_value;
static volatile int64_t s_button_feedback_until_us;
static float s_thinking_levels[TATER_LED_COUNT];
static float s_speaking_radius = 1.25f;
static float s_audio_glow_envelope;
static float s_music_envelope;
static float s_music_bars[TATER_LED_COUNT];
static bool s_tool_forward = true;
static uint8_t s_tool_index;
static float s_listening_position = 6.0f;
static float s_listening_delay;
static float s_direction_scores[TATER_LED_COUNT];
static int s_listening_dominant_led = TATER_LED_COUNT / 2;
static int64_t s_listening_last_update_us;
static int64_t s_listening_last_valid_us;
static tater_doa_direction_memory_t s_reply_direction;

#if TATER_BOARD_SAT1
#define SAT1_DOA_MIN_CONFIDENCE (12)
#endif

#define DIRECTIONAL_DOA_HOLD_US (800000)

static uint8_t scale(uint8_t value)
{
    return (uint8_t)(((uint16_t)value * s_brightness) / 100);
}

static uint8_t clamp_u8(float value)
{
    if (value <= 0.0f) {
        return 0;
    }
    if (value >= 255.0f) {
        return 255;
    }
    return (uint8_t)value;
}

static float clamp01(float value)
{
    if (value <= 0.0f) {
        return 0.0f;
    }
    if (value >= 1.0f) {
        return 1.0f;
    }
    return value;
}

static float triangle_wave(uint32_t tick, uint32_t period)
{
    if (period < 2) {
        return 1.0f;
    }
    uint32_t step = tick % period;
    uint32_t half = period / 2;
    if (half == 0) {
        return 1.0f;
    }
    if (step > half) {
        step = period - step;
    }
    return clamp01((float)step / (float)half);
}

static uint8_t apply_level(uint8_t value, uint8_t level)
{
    return (uint8_t)(((uint16_t)value * level) / 255);
}

static int map_led_index(int logical_index)
{
#if TATER_BOARD_VOICE_PE
    static const uint8_t map[TATER_LED_COUNT] = {7, 8, 9, 10, 11, 0, 1, 2, 3, 4, 5, 6};
    if (logical_index < 0 || logical_index >= TATER_LED_COUNT) {
        return -1;
    }
    return map[logical_index];
#else
    if (logical_index < 0 || logical_index >= TATER_LED_COUNT) {
        return -1;
    }
    return logical_index;
#endif
}

static void set_pixel(int index, uint8_t r, uint8_t g, uint8_t b)
{
    int physical = map_led_index(index);
    if (!s_led_ready || physical < 0) {
        return;
    }
#if TATER_BOARD_RESPEAKER_XVF3800
    size_t offset = (size_t)physical * 3U;
    if (offset + 2U >= sizeof(s_xvf_pixels)) {
        return;
    }
    s_xvf_pixels[offset + 0U] = scale(r);
    s_xvf_pixels[offset + 1U] = scale(g);
    s_xvf_pixels[offset + 2U] = scale(b);
#else
    led_strip_set_pixel(s_strip, physical, scale(r), scale(g), scale(b));
#endif
}

static void refresh_leds(void)
{
#if TATER_BOARD_RESPEAKER_XVF3800
    if (s_led_ready) {
        if (s_xvf_last_frame_valid &&
            memcmp(s_xvf_pixels, s_xvf_last_pixels, sizeof(s_xvf_pixels)) == 0) {
            return;
        }
        esp_err_t err =
            tater_audio_xvf3800_set_led_ring(s_xvf_pixels, TATER_LED_COUNT);
        if (err == ESP_OK) {
            memcpy(
                s_xvf_last_pixels,
                s_xvf_pixels,
                sizeof(s_xvf_pixels));
            s_xvf_last_frame_valid = true;
        } else {
            s_xvf_last_frame_valid = false;
            ESP_ERROR_CHECK_WITHOUT_ABORT(err);
        }
    }
#else
    if (s_strip) {
        ESP_ERROR_CHECK_WITHOUT_ABORT(led_strip_refresh(s_strip));
    }
#endif
}

static void fill(uint8_t r, uint8_t g, uint8_t b)
{
    for (int i = 0; i < TATER_LED_COUNT; i++) {
        set_pixel(i, r, g, b);
    }
}

static void set_color_level(int index, rgb_t color, float level)
{
    set_pixel(
        index,
        clamp_u8((float)color.r * level),
        clamp_u8((float)color.g * level),
        clamp_u8((float)color.b * level)
    );
}

static void paired_spinner(uint32_t tick, rgb_t color, bool fast)
{
    int head = (fast ? tick : tick / 2) % TATER_LED_COUNT;
    int opposite = TATER_LED_COUNT / 2;
    for (int i = 0; i < TATER_LED_COUNT; i++) {
        uint8_t level = 0;
        if (i == head || i == (head + opposite) % TATER_LED_COUNT) {
            level = 255;
        } else if (i == (head + TATER_LED_COUNT - 1) % TATER_LED_COUNT ||
                   i == (head + opposite + TATER_LED_COUNT - 1) % TATER_LED_COUNT) {
            level = 192;
        } else if (i == (head + TATER_LED_COUNT - 2) % TATER_LED_COUNT ||
                   i == (head + opposite + TATER_LED_COUNT - 2) % TATER_LED_COUNT) {
            level = 128;
        }
        set_pixel(i, apply_level(color.r, level), apply_level(color.g, level), apply_level(color.b, level));
    }
}

static void twinkle(uint32_t tick, rgb_t color)
{
    for (int i = 0; i < TATER_LED_COUNT; i++) {
        uint8_t phase = (uint8_t)((i * 7 + tick * 3) % 31);
        float level = 0.04f;
        if (phase == 0) {
            level = 0.95f;
        } else if (phase == 1 || phase == 30) {
            level = 0.48f;
        } else if (phase == 2 || phase == 29) {
            level = 0.20f;
        }
        set_color_level(i, color, level);
    }
}

static int hex_digit(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return 10 + (c - 'a');
    }
    if (c >= 'A' && c <= 'F') {
        return 10 + (c - 'A');
    }
    return -1;
}

static bool parse_hex_color(const char *value, rgb_t *out)
{
    if (!value || !out) {
        return false;
    }
    const char *text = value[0] == '#' ? value + 1 : value;
    if (strlen(text) != 6) {
        return false;
    }
    int digits[6] = {0};
    for (int i = 0; i < 6; i++) {
        digits[i] = hex_digit(text[i]);
        if (digits[i] < 0) {
            return false;
        }
    }
    out->r = (uint8_t)((digits[0] << 4) | digits[1]);
    out->g = (uint8_t)((digits[2] << 4) | digits[3]);
    out->b = (uint8_t)((digits[4] << 4) | digits[5]);
    return true;
}

static rgb_t configured_voice_color(const tater_live_settings_t *settings)
{
    rgb_t color = TATER_VOICE_DEFAULT;
    if (settings) {
        parse_hex_color(settings->led_color, &color);
    }
    return color;
}

static bool music_active(void)
{
    bool active;
    portENTER_CRITICAL(&s_music_visual_lock);
    active = s_music_active;
    portEXIT_CRITICAL(&s_music_visual_lock);
    return active;
}

static rgb_t configured_music_color(const tater_live_settings_t *settings)
{
    rgb_t color = configured_voice_color(settings);
    portENTER_CRITICAL(&s_music_visual_lock);
    if (s_music_color_valid) {
        color = s_music_color;
    }
    portEXIT_CRITICAL(&s_music_visual_lock);
    return color;
}

static bool animation_is(const char *value, const char *expected)
{
    return value && expected && strcasecmp(value, expected) == 0;
}

static void solid_color(rgb_t color)
{
    fill(color.r, color.g, color.b);
}

static void voice_pulse(uint32_t tick, rgb_t color)
{
    uint8_t step = tick % 24;
    uint8_t wave = step <= 12 ? step : 24 - step;
    float level = 0.10f + ((float)wave / 12.0f) * 0.82f;
    for (int i = 0; i < TATER_LED_COUNT; i++) {
        set_color_level(i, color, level);
    }
}

static int ring_distance(int a, int b)
{
    int dist = a - b;
    if (dist < 0) {
        dist = -dist;
    }
    return dist > (TATER_LED_COUNT / 2) ? TATER_LED_COUNT - dist : dist;
}

static float wrap_position(float position)
{
    while (position >= (float)TATER_LED_COUNT) {
        position -= (float)TATER_LED_COUNT;
    }
    while (position < 0.0f) {
        position += (float)TATER_LED_COUNT;
    }
    return position;
}

static float ring_distance_f(float a, float b)
{
    float dist = a - b;
    if (dist < 0.0f) {
        dist = -dist;
    }
    return dist > ((float)TATER_LED_COUNT / 2.0f) ? (float)TATER_LED_COUNT - dist : dist;
}

static float delay_to_position(float delay)
{
#if TATER_BOARD_SAT1
    const float center_led = (float)TATER_LED_COUNT / 2.0f;
    const float max_abs_delay = 4.0f;
    if (delay > max_abs_delay) {
        delay = max_abs_delay;
    } else if (delay < -max_abs_delay) {
        delay = -max_abs_delay;
    }
    return wrap_position(center_led + (delay * 2.0f));
#else
    const float center_led = (float)TATER_LED_COUNT / 2.0f;
    const float side_led_span = (float)TATER_LED_COUNT * 0.29f;
    const float max_abs_delay = 1.2f;
    const float delay_deadband = 0.08f;

    if (delay > max_abs_delay) {
        delay = max_abs_delay;
    } else if (delay < -max_abs_delay) {
        delay = -max_abs_delay;
    }

    float normalized = delay / max_abs_delay;
    float magnitude = normalized < 0.0f ? -normalized : normalized;
    if (magnitude < delay_deadband) {
        normalized = 0.0f;
    } else {
        magnitude = (magnitude - delay_deadband) / (1.0f - delay_deadband);
        magnitude = 1.0f - ((1.0f - magnitude) * (1.0f - magnitude));
        normalized = normalized < 0.0f ? -magnitude : magnitude;
    }

    return wrap_position(center_led - (normalized * side_led_span));
#endif
}

static bool current_doa_position(float *position, uint8_t *confidence)
{
    tater_audio_doa_t doa = {0};
    if (!tater_audio_doa_snapshot(&doa)) {
        return false;
    }
#if TATER_BOARD_RESPEAKER_XVF3800
    if (!doa.valid || doa.age_ms > 450) {
        return false;
    }
    *position = wrap_position((float)(doa.angle_index % TATER_LED_COUNT));
    if (confidence) {
        *confidence = doa.confidence;
    }
    return true;
#endif
#if TATER_BOARD_SAT1
    if (doa.age_ms > 300) {
        return false;
    }
    if (doa.four_mic) {
        /* A valid fractional direction can round both integer delays to zero.
         * The centre LED index is also a real direction on the full ring. */
        if (doa.valid && doa.confidence >= SAT1_DOA_MIN_CONFIDENCE) {
            *position = wrap_position((float)(doa.angle_index % TATER_LED_COUNT));
            if (confidence) {
                *confidence = doa.confidence;
            }
            return true;
        }
        return false;
    }
    if (!doa.valid ||
        doa.sample_delay == 0 ||
        doa.confidence < SAT1_DOA_MIN_CONFIDENCE) {
        return false;
    }
#endif
    const uint8_t min_confidence = 1;
    if (!doa.valid || doa.confidence < min_confidence || doa.age_ms > 300) {
        return false;
    }
    *position = delay_to_position((float)doa.sample_delay);
    if (confidence) {
        *confidence = doa.confidence;
    }
    return true;
}

static void remember_listening_direction(void)
{
    float position = 0.0f;
    uint8_t confidence = 0;
    if (current_doa_position(&position, &confidence)) {
        tater_doa_direction_memory_observe(
            &s_reply_direction,
            position,
            confidence);
    }
}

static void directional_listening(rgb_t color)
{
#if TATER_BOARD_SAT1
    const int fade_leds = 6;
#else
    const int fade_leds = 3;
#endif
    const float center_led = (float)TATER_LED_COUNT / 2.0f;
    const float delay_filter_alpha =
#if TATER_BOARD_SAT1
        0.42f;
#else
        0.22f;
#endif
    const float transition_duration =
#if TATER_BOARD_SAT1
        0.18f;
#else
        0.25f;
#endif
    const int64_t now_us = esp_timer_get_time();

    float dt = 0.05f;
    if (s_listening_last_update_us > 0 && now_us >= s_listening_last_update_us) {
        dt = (float)(now_us - s_listening_last_update_us) / 1000000.0f;
        if (dt > 0.2f) {
            dt = 0.2f;
        }
    }
    s_listening_last_update_us = now_us;

    float doa_position = center_led;
    uint8_t doa_confidence = 0;
    bool has_valid_doa = current_doa_position(&doa_position, &doa_confidence);
    bool had_recent_direction =
        s_listening_last_valid_us > 0 &&
        now_us - s_listening_last_valid_us <= DIRECTIONAL_DOA_HOLD_US;
    if (s_animation_tick == 0) {
        for (int i = 0; i < TATER_LED_COUNT; i++) {
            s_direction_scores[i] = 0.0f;
        }
        s_listening_dominant_led = (int)center_led;
        s_listening_delay = doa_position;
        s_listening_position = has_valid_doa ? doa_position : center_led;
        s_listening_last_valid_us = has_valid_doa ? now_us : 0;
        dt = 0.0f;
    }

    if (has_valid_doa) {
        if (!had_recent_direction) {
            for (int i = 0; i < TATER_LED_COUNT; i++) {
                s_direction_scores[i] = 0.0f;
            }
            s_listening_delay = doa_position;
            s_listening_position = doa_position;
            s_listening_dominant_led =
                (int)(doa_position + 0.5f) % TATER_LED_COUNT;
        }
        float diff_for_filter = doa_position - s_listening_delay;
        if (diff_for_filter > ((float)TATER_LED_COUNT / 2.0f)) {
            diff_for_filter -= (float)TATER_LED_COUNT;
        } else if (diff_for_filter < -((float)TATER_LED_COUNT / 2.0f)) {
            diff_for_filter += (float)TATER_LED_COUNT;
        }
        s_listening_delay = wrap_position(s_listening_delay + (diff_for_filter * delay_filter_alpha));
        float target_position = s_listening_delay;
        s_listening_last_valid_us = now_us;

        int target_led = (int)(target_position + 0.5f) % TATER_LED_COUNT;
        if (target_led < 0) {
            target_led += TATER_LED_COUNT;
        }
        float sample_seconds = dt;
        if (sample_seconds <= 0.0f || sample_seconds > 0.20f) {
            sample_seconds = 0.05f;
        }
        for (int i = 0; i < TATER_LED_COUNT; i++) {
            s_direction_scores[i] *= 0.78f;
            if (s_direction_scores[i] < 0.0005f) {
                s_direction_scores[i] = 0.0f;
            }
        }
        uint8_t weighted_confidence = doa_confidence > 48 ? 48 : doa_confidence;
        float sample_weight = sample_seconds * (1.0f + ((float)weighted_confidence * 0.07f));
        s_direction_scores[target_led] += sample_weight;
        s_direction_scores[(target_led + 1) % TATER_LED_COUNT] += sample_weight * 0.28f;
        s_direction_scores[(target_led + TATER_LED_COUNT - 1) % TATER_LED_COUNT] += sample_weight * 0.28f;

        int best_led = s_listening_dominant_led;
        if (best_led < 0 || best_led >= TATER_LED_COUNT) {
            best_led = (int)center_led;
        }
        float best_score = s_direction_scores[best_led];
        for (int i = 0; i < TATER_LED_COUNT; i++) {
            if (s_direction_scores[i] > best_score) {
                best_score = s_direction_scores[i];
                best_led = i;
            }
        }
        int current_led = s_listening_dominant_led;
        if (current_led < 0 || current_led >= TATER_LED_COUNT) {
            current_led = (int)center_led;
        }
        float current_score = s_direction_scores[current_led];
        if (best_led == current_led || best_score > (current_score * 1.06f) + 0.004f) {
            s_listening_dominant_led = best_led;
        }
        target_position = (float)s_listening_dominant_led;

        float diff = target_position - s_listening_position;
        if (diff > ((float)TATER_LED_COUNT / 2.0f)) {
            diff -= (float)TATER_LED_COUNT;
        } else if (diff < -((float)TATER_LED_COUNT / 2.0f)) {
            diff += (float)TATER_LED_COUNT;
        }
        if (diff > 0.01f || diff < -0.01f) {
            s_listening_position += (diff / transition_duration) * dt;
        } else {
            s_listening_position = target_position;
        }
    }
    else if (!had_recent_direction) {
        for (int i = 0; i < TATER_LED_COUNT; i++) {
            s_direction_scores[i] = 0.0f;
        }
    }

    s_listening_position = wrap_position(s_listening_position);

    bool show_direction = has_valid_doa || had_recent_direction;
    if (!show_direction) {
#if TATER_BOARD_RESPEAKER_XVF3800
        float neutral_level =
            0.20f + (triangle_wave(s_animation_tick, 28) * 0.12f);
#else
        float neutral_level =
            0.08f + (triangle_wave(s_animation_tick, 28) * 0.05f);
#endif
        for (int i = 0; i < TATER_LED_COUNT; i++) {
            set_pixel(
                i,
                clamp_u8((float)color.r * neutral_level),
                clamp_u8((float)color.g * neutral_level),
                clamp_u8((float)color.b * neutral_level));
        }
        return;
    }

    for (int i = 0; i < TATER_LED_COUNT; i++) {
        float dist = ring_distance_f((float)i, s_listening_position);
        float beam_level = 1.0f - (dist / ((float)fade_leds + 1.0f));
        if (beam_level < 0.0f) {
            beam_level = 0.0f;
        }
        beam_level *= 0.65f;

        float center_level = 1.0f - (dist / 1.20f);
        if (center_level < 0.0f) {
            center_level = 0.0f;
        }

        float color_level = 0.06f + beam_level;
        float r = (float)color.r * color_level + 255.0f * center_level;
        float g = (float)color.g * color_level + 240.0f * center_level;
        float b = (float)color.b * color_level + 170.0f * center_level;
        set_pixel(i, clamp_u8(r), clamp_u8(g), clamp_u8(b));
    }
}

static void thinking(uint32_t tick, rgb_t color)
{
    uint8_t breath_step = tick % 18;
    uint8_t breath = breath_step <= 9 ? breath_step : 18 - breath_step;

    for (int i = 0; i < TATER_LED_COUNT; i++) {
        float target = 0.025f + ((float)breath * 0.006f);

        uint8_t bit_phase = (uint8_t)((i * 7 + tick * 5) % 29);
        if (bit_phase == 0) {
            target += 0.86f;
        } else if (bit_phase == 1 || bit_phase == 28) {
            target += 0.46f;
        }

        uint8_t calc_phase = (uint8_t)((i * 5 + tick * 2) % 17);
        if (calc_phase == 0 || calc_phase == 8) {
            target += 0.50f;
        } else if (calc_phase == 1 || calc_phase == 9) {
            target += 0.24f;
        }

        if (target > 1.0f) {
            target = 1.0f;
        }

        float alpha = target > s_thinking_levels[i] ? 0.58f : 0.20f;
        s_thinking_levels[i] += (target - s_thinking_levels[i]) * alpha;

        float color_level = s_thinking_levels[i];
        float white_level = color_level > 0.55f ? (color_level - 0.55f) * 0.46f : 0.0f;
        float r = (float)color.r * color_level + 255.0f * white_level;
        float g = (float)color.g * color_level + 240.0f * white_level;
        float b = (float)color.b * color_level + 170.0f * white_level;
        set_pixel(i, clamp_u8(r), clamp_u8(g), clamp_u8(b));
    }
}

static void tool_call(uint32_t tick, rgb_t color)
{
    (void)tick;
    uint8_t span = TATER_LED_COUNT / 2;
    if (span < 2) {
        span = TATER_LED_COUNT;
    }
    uint8_t lead_a = s_tool_index % span;

    uint8_t lead_b = (uint8_t)((lead_a + span) % TATER_LED_COUNT);
    uint8_t trail_a = s_tool_forward ? (uint8_t)((TATER_LED_COUNT + lead_a - 1) % TATER_LED_COUNT) : (uint8_t)((lead_a + 1) % TATER_LED_COUNT);
    uint8_t trail_b = s_tool_forward ? (uint8_t)((lead_b + 1) % TATER_LED_COUNT) : (uint8_t)((TATER_LED_COUNT + lead_b - 1) % TATER_LED_COUNT);
    uint8_t tail_a = s_tool_forward ? (uint8_t)((TATER_LED_COUNT + lead_a - 2) % TATER_LED_COUNT) : (uint8_t)((lead_a + 2) % TATER_LED_COUNT);
    uint8_t tail_b = s_tool_forward ? (uint8_t)((lead_b + 2) % TATER_LED_COUNT) : (uint8_t)((TATER_LED_COUNT + lead_b - 2) % TATER_LED_COUNT);

    for (int i = 0; i < TATER_LED_COUNT; i++) {
        uint8_t level = 0;
        if (i == lead_a || i == lead_b) {
            level = 255;
        } else if (i == trail_a || i == trail_b) {
            level = 192;
        } else if (i == tail_a || i == tail_b) {
            level = 128;
        }
        set_pixel(i, apply_level(color.r, level), apply_level(color.g, level), apply_level(color.b, level));
    }

    if (s_tool_forward) {
        if (s_tool_index >= span - 1) {
            s_tool_index = span > 2 ? span - 2 : 0;
            s_tool_forward = false;
        } else {
            s_tool_index++;
        }
    } else if (s_tool_index <= 0) {
        s_tool_index = 1;
        s_tool_forward = true;
    } else {
        s_tool_index--;
    }
}

static void breathe(uint32_t tick, rgb_t color)
{
    float level = 0.08f + (triangle_wave(tick, 34) * 0.84f);
    for (int i = 0; i < TATER_LED_COUNT; i++) {
        set_color_level(i, color, level);
    }
}

static void comet(uint32_t tick, rgb_t color, bool dual)
{
    int head = tick % TATER_LED_COUNT;
    int second_head = (head + (TATER_LED_COUNT / 2)) % TATER_LED_COUNT;
    for (int i = 0; i < TATER_LED_COUNT; i++) {
        int dist = (head - i + TATER_LED_COUNT) % TATER_LED_COUNT;
        float level = dist == 0 ? 1.0f : dist == 1 ? 0.68f : dist == 2 ? 0.40f : dist == 3 ? 0.20f : dist == 4 ? 0.09f : 0.015f;
        if (dual) {
            int dist2 = (second_head - i + TATER_LED_COUNT) % TATER_LED_COUNT;
            float level2 = dist2 == 0 ? 1.0f : dist2 == 1 ? 0.68f : dist2 == 2 ? 0.40f : dist2 == 3 ? 0.20f : dist2 == 4 ? 0.09f : 0.015f;
            if (level2 > level) {
                level = level2;
            }
        }
        set_color_level(i, color, level);
    }
}

static void scanner(uint32_t tick, rgb_t color)
{
    const int period = (TATER_LED_COUNT - 1) * 2;
    int phase = tick % period;
    int head = phase < TATER_LED_COUNT ? phase : period - phase;
    for (int i = 0; i < TATER_LED_COUNT; i++) {
        int dist = ring_distance(i, head);
        float level = dist == 0 ? 1.0f : dist == 1 ? 0.54f : dist == 2 ? 0.22f : 0.025f;
        set_color_level(i, color, level);
    }
}

static void ripple(uint32_t tick, rgb_t color)
{
    float radius = triangle_wave(tick, 24) * ((float)TATER_LED_COUNT * 0.48f);
    int center = TATER_LED_COUNT / 2;
    for (int i = 0; i < TATER_LED_COUNT; i++) {
        float dist = (float)ring_distance(i, center);
        float level = 1.0f - ((dist - radius) < 0.0f ? radius - dist : dist - radius) / 1.45f;
        level = 0.035f + (clamp01(level) * 0.88f);
        set_color_level(i, color, level);
    }
}

static void heartbeat(uint32_t tick, rgb_t color)
{
    uint32_t phase = tick % 34;
    float pulse = 0.0f;
    if (phase <= 4) {
        pulse = 1.0f - ((float)phase / 5.0f);
    } else if (phase >= 8 && phase <= 11) {
        pulse = 0.72f * (1.0f - ((float)(phase - 8) / 4.0f));
    }
    float level = 0.04f + (pulse * 0.92f);
    for (int i = 0; i < TATER_LED_COUNT; i++) {
        float offset = (i % 2) == 0 ? 1.0f : 0.72f;
        set_color_level(i, color, level * offset);
    }
}

static void theater(uint32_t tick, rgb_t color)
{
    uint8_t phase = tick % 6;
    for (int i = 0; i < TATER_LED_COUNT; i++) {
        uint8_t slot = (uint8_t)((i + phase) % 6);
        float level = slot == 0 ? 1.0f : slot == 1 ? 0.48f : slot == 5 ? 0.24f : 0.025f;
        set_color_level(i, color, level);
    }
}

static void wave(uint32_t tick, rgb_t color)
{
    float center = (float)((tick / 2) % TATER_LED_COUNT);
    for (int i = 0; i < TATER_LED_COUNT; i++) {
        float dist = ring_distance_f((float)i, center);
        float level = 0.05f + (clamp01(1.0f - (dist / 4.2f)) * 0.84f);
        float cross = clamp01(1.0f - (ring_distance_f((float)i, wrap_position(center + 6.0f)) / 2.4f));
        level += cross * 0.16f;
        set_color_level(i, color, clamp01(level));
    }
}

static void shimmer(uint32_t tick, rgb_t color)
{
    float breath = 0.08f + (triangle_wave(tick, 28) * 0.18f);
    for (int i = 0; i < TATER_LED_COUNT; i++) {
        uint32_t phase = (uint32_t)((i * 17 + tick * 5) % 37);
        float level = breath;
        if (phase == 0) {
            level = 1.0f;
        } else if (phase <= 3 || phase >= 34) {
            level = 0.46f;
        } else if ((phase + i) % 11 == 0) {
            level = 0.28f;
        }
        set_color_level(i, color, level);
    }
}

static void equalizer(uint32_t tick, rgb_t color)
{
    for (int i = 0; i < TATER_LED_COUNT; i++) {
        uint32_t phase = (uint32_t)((i * 5 + tick * 3) % 20);
        if (phase > 10) {
            phase = 20 - phase;
        }
        float level = 0.05f + ((float)phase / 10.0f) * 0.72f;
        if (((i * 13 + tick) % 17) == 0) {
            level = 1.0f;
        }
        set_color_level(i, color, clamp01(level));
    }
}

static void replying(uint32_t tick, rgb_t color)
{
    int center = TATER_LED_COUNT / 2;
    uint8_t reply_direction = (uint8_t)center;
    if (tater_doa_direction_memory_dominant(
            &s_reply_direction,
            &reply_direction)) {
        center = reply_direction;
    }
    float audio_level = tater_audio_speaker_level() * 5.5f;
    if (audio_level > 1.0f) {
        audio_level = 1.0f;
    }

    uint8_t breath_step = tick % 18;
    float breath = (float)(breath_step <= 9 ? breath_step : 18 - breath_step) / 9.0f;
    float motion_level = 0.10f + (breath * 0.16f);

    const tater_live_settings_t *settings = tater_live_settings_get();
    float volume_level = settings ? (float)settings->volume_percent / 100.0f : 0.8f;
    if (volume_level < 0.0f) {
        volume_level = 0.0f;
    } else if (volume_level > 1.0f) {
        volume_level = 1.0f;
    }

    float target_radius = 0.85f + ((audio_level + motion_level) * 3.15f) + (volume_level * 0.85f);
    if (target_radius > 5.5f) {
        target_radius = 5.5f;
    }
    float alpha = target_radius > s_speaking_radius ? 0.45f : 0.20f;
    s_speaking_radius += (target_radius - s_speaking_radius) * alpha;

    int sweep = (center + (int)(tick / 2)) % TATER_LED_COUNT;

    for (int i = 0; i < TATER_LED_COUNT; i++) {
        int dist = ring_distance(i, center);
        float level = s_speaking_radius - (float)dist;
        if (level <= 0.0f) {
            set_pixel(i, 0, 0, 0);
            continue;
        }
        if (level > 1.0f) {
            level = 1.0f;
        }

        float ripple = 0.80f + (0.20f * (float)((tick + dist * 3) % 8) / 7.0f);
        float color_level = (0.12f + (level * 0.76f)) * ripple;
        int sweep_dist = ring_distance(i, sweep);
        if (sweep_dist <= 2) {
            color_level += 0.12f * (1.0f - ((float)sweep_dist / 3.0f));
        }
        float center_level = 1.0f - ((float)dist / 1.6f);
        if (center_level < 0.0f) {
            center_level = 0.0f;
        }
        center_level *= 0.52f;

        float r = (float)color.r * color_level + 255.0f * center_level;
        float g = (float)color.g * color_level + 240.0f * center_level;
        float b = (float)color.b * color_level + 170.0f * center_level;
        set_pixel(i, clamp_u8(r), clamp_u8(g), clamp_u8(b));
    }
}

// Audio Glow keeps the entire ring at one brightness and follows the audio
// that is actually being rendered by the speaker. A fast attack preserves
// consonants while the slower release prevents distracting frame-to-frame
// flicker between audio blocks.
static void audio_glow_level(rgb_t color, float audio_level)
{
    float target = clamp01(audio_level / 0.22f);
    target = powf(target, 0.70f);
    float alpha = target > s_audio_glow_envelope ? 0.60f : 0.30f;
    s_audio_glow_envelope += (target - s_audio_glow_envelope) * alpha;

    float perceptual = 0.06f + (s_audio_glow_envelope * 0.94f);
    float duty = powf(perceptual, 2.20f);
    if (duty < 0.008f) {
        duty = 0.008f;
    }
    for (int i = 0; i < TATER_LED_COUNT; i++) {
        set_color_level(i, color, duty);
    }
}

static void audio_glow(rgb_t color)
{
    audio_glow_level(color, tater_audio_speaker_level());
}

static float music_audio_level(void)
{
    int64_t now_us = esp_timer_get_time();
    float level = 0.0f;
    int64_t updated_us = 0;
    int64_t transient_us = 0;
    portENTER_CRITICAL(&s_music_visual_lock);
    level = s_music_visual_level;
    updated_us = s_music_visual_updated_us;
    transient_us = s_music_transient_us;
    portEXIT_CRITICAL(&s_music_visual_lock);

    if (updated_us <= 0 || now_us - updated_us > 350000) {
        level = tater_audio_speaker_level();
    }
    if (transient_us > 0 && now_us - transient_us < 140000 && level < 0.24f) {
        level = 0.24f;
    }
    return clamp01(level);
}

static bool music_spectrum_snapshot(float *bins, size_t count)
{
    if (!bins || count == 0) {
        return false;
    }
    int64_t now_us = esp_timer_get_time();
    bool available = false;
    portENTER_CRITICAL(&s_music_visual_lock);
    if (s_music_spectrum_count > 0 &&
        s_music_spectrum_updated_us > 0 &&
        now_us - s_music_spectrum_updated_us <= 350000) {
        size_t copy_count = s_music_spectrum_count < count ? s_music_spectrum_count : count;
        memcpy(bins, s_music_spectrum, copy_count * sizeof(float));
        for (size_t index = copy_count; index < count; index++) {
            bins[index] = 0.0f;
        }
        available = true;
    }
    portEXIT_CRITICAL(&s_music_visual_lock);
    return available;
}

static float update_music_envelope(float audio_level)
{
    float target = powf(clamp01(audio_level / 0.22f), 0.70f);
    float alpha = target > s_music_envelope ? 0.64f : 0.24f;
    s_music_envelope += (target - s_music_envelope) * alpha;
    if (s_music_envelope < 0.001f && target == 0.0f) {
        s_music_envelope = 0.0f;
    }
    return clamp01(s_music_envelope);
}

static void music_pulse(rgb_t color, float audio_level)
{
    float level = 0.015f + (update_music_envelope(audio_level) * 0.985f);
    for (int index = 0; index < TATER_LED_COUNT; index++) {
        set_color_level(index, color, level);
    }
}

static void music_bars(rgb_t color, float audio_level)
{
    float spectrum[TATER_LED_COUNT] = {0};
    if (music_spectrum_snapshot(spectrum, TATER_LED_COUNT)) {
        for (int index = 0; index < TATER_LED_COUNT; index++) {
            float target = 0.012f + (clamp01(spectrum[index]) * 0.988f);
            float alpha = target > s_music_bars[index] ? 0.64f : 0.28f;
            s_music_bars[index] += (target - s_music_bars[index]) * alpha;
            set_color_level(index, color, s_music_bars[index]);
        }
        return;
    }

    float envelope = update_music_envelope(audio_level);
    int pairs = (TATER_LED_COUNT + 1) / 2;
    float height = envelope * (float)pairs;
    fill(0, 0, 0);
    for (int pair = 0; pair < pairs; pair++) {
        float level = 0.012f + (clamp01(height - (float)pair) * 0.988f);
        set_color_level(pair, color, level);
        set_color_level(TATER_LED_COUNT - 1 - pair, color, level);
    }
}

static void music_orbit(uint32_t tick, rgb_t color, float audio_level)
{
    float envelope = update_music_envelope(audio_level);
    int head = (int)(tick / 2U) % TATER_LED_COUNT;
    int tail_length = 2 + (int)roundf(envelope * ((float)TATER_LED_COUNT / 4.0f));
    int origins[2] = {head, (head + (TATER_LED_COUNT / 2)) % TATER_LED_COUNT};
    fill(0, 0, 0);
    for (int origin_index = 0; origin_index < 2; origin_index++) {
        int origin = origins[origin_index];
        for (int trail = 0; trail < tail_length; trail++) {
            int pixel = (origin - trail + TATER_LED_COUNT) % TATER_LED_COUNT;
            float level = (0.04f + (envelope * 0.96f)) * powf(0.58f, (float)trail);
            set_color_level(pixel, color, level);
        }
    }
}

static void music_wave(uint32_t tick, rgb_t color, float audio_level)
{
    float envelope = update_music_envelope(audio_level);
    float phase = (float)tick * 0.42f;
    for (int index = 0; index < TATER_LED_COUNT; index++) {
        float angle = ((float)index * 4.0f * (float)M_PI / (float)TATER_LED_COUNT) - phase;
        float wave_level = (sinf(angle) + 1.0f) * 0.5f;
        float level = 0.012f + (envelope * (0.12f + (wave_level * 0.868f)));
        set_color_level(index, color, level);
    }
}

static void render_music_animation(const tater_live_settings_t *settings, uint32_t tick)
{
    const char *animation = settings && settings->led_music_animation[0]
        ? settings->led_music_animation
        : "music_bars";
    rgb_t color = configured_music_color(settings);
    float audio_level = music_audio_level();
    if (animation_is(animation, "off")) {
        fill(0, 0, 0);
    } else if (animation_is(animation, "audio_glow")) {
        audio_glow_level(color, audio_level);
    } else if (animation_is(animation, "music_pulse")) {
        music_pulse(color, audio_level);
    } else if (animation_is(animation, "music_orbit")) {
        music_orbit(tick, color, audio_level);
    } else if (animation_is(animation, "music_wave")) {
        music_wave(tick, color, audio_level);
    } else {
        music_bars(color, audio_level);
    }
}

static void render_voice_animation(const char *animation, const char *fallback, uint32_t tick, rgb_t color)
{
    const char *token = animation && animation[0] ? animation : fallback;
    if (animation_is(token, "off")) {
        fill(0, 0, 0);
    } else if (animation_is(token, "directional")) {
        directional_listening(color);
    } else if (animation_is(token, "sparkle")) {
        thinking(tick, color);
    } else if (animation_is(token, "ping_pong")) {
        tool_call(tick, color);
    } else if (animation_is(token, "audio_glow")) {
        audio_glow(color);
    } else if (animation_is(token, "voice_ring")) {
        replying(tick, color);
    } else if (animation_is(token, "spinner")) {
        paired_spinner(tick, color, false);
    } else if (animation_is(token, "orbit")) {
        paired_spinner(tick, color, true);
    } else if (animation_is(token, "pulse")) {
        voice_pulse(tick, color);
    } else if (animation_is(token, "breathe")) {
        breathe(tick, color);
    } else if (animation_is(token, "comet")) {
        comet(tick, color, false);
    } else if (animation_is(token, "dual_comet")) {
        comet(tick, color, true);
    } else if (animation_is(token, "scanner")) {
        scanner(tick, color);
    } else if (animation_is(token, "ripple")) {
        ripple(tick, color);
    } else if (animation_is(token, "heartbeat")) {
        heartbeat(tick, color);
    } else if (animation_is(token, "theater")) {
        theater(tick, color);
    } else if (animation_is(token, "wave")) {
        wave(tick, color);
    } else if (animation_is(token, "shimmer")) {
        shimmer(tick, color);
    } else if (animation_is(token, "twinkle")) {
        twinkle(tick, color);
    } else if (animation_is(token, "equalizer")) {
        equalizer(tick, color);
    } else if (animation_is(token, "solid")) {
        solid_color(color);
    } else if (fallback && fallback[0] && !animation_is(token, fallback)) {
        render_voice_animation(fallback, "", tick, color);
    } else {
        solid_color(color);
    }
}

static void error_pulse(uint32_t tick, rgb_t color)
{
    uint8_t step = tick % 20;
    uint8_t brightness_step = step <= 10 ? step : 20 - step;
    uint8_t level = (uint8_t)(255 - (brightness_step * 22));
    for (int i = 0; i < TATER_LED_COUNT; i++) {
        set_pixel(i, apply_level(color.r, level), apply_level(color.g, level), apply_level(color.b, level));
    }
}

static void xmos_update_progress(uint32_t tick, uint8_t progress)
{
    if (progress > 100) {
        progress = 100;
    }

    int lit = (int)(((uint16_t)progress * TATER_LED_COUNT + 99) / 100);
    int sweep = (tick / 2) % TATER_LED_COUNT;
    int progress_head = progress >= 100 ? TATER_LED_COUNT - 1 : (int)(((uint16_t)progress * TATER_LED_COUNT) / 100);
    if (progress_head >= TATER_LED_COUNT) {
        progress_head = TATER_LED_COUNT - 1;
    }

    for (int i = 0; i < TATER_LED_COUNT; i++) {
        float level = i < lit ? 0.30f : 0.035f;
        int sweep_dist = ring_distance(i, sweep);
        if (sweep_dist <= 2) {
            level += 0.42f * (1.0f - ((float)sweep_dist / 3.0f));
        }
        int head_dist = ring_distance(i, progress_head);
        float white_level = head_dist == 0 ? 0.78f : head_dist == 1 ? 0.24f : 0.0f;
        float pulse = 0.82f + (triangle_wave(tick, 12) * 0.18f);
        float r = (float)TATER_ORANGE.r * level * pulse + 255.0f * white_level;
        float g = (float)TATER_ORANGE.g * level * pulse + 210.0f * white_level;
        float b = (float)TATER_ORANGE.b * level * pulse + 120.0f * white_level;
        set_pixel(i, clamp_u8(r), clamp_u8(g), clamp_u8(b));
    }
}

static bool render_xmos_update_feedback(void)
{
    tater_audio_xmos_status_t status = {0};
    if (!tater_audio_xmos_status_snapshot(&status)) {
        return false;
    }
    if (status.update_state == TATER_XMOS_UPDATE_RUNNING) {
        xmos_update_progress(s_animation_tick, status.progress_percent);
        return true;
    }
    if (status.update_state == TATER_XMOS_UPDATE_ERROR && status.update_attempted && status.update_required) {
        error_pulse(s_animation_tick, TATER_RED);
        return true;
    }
    return false;
}

static void setup_reset_clicks(uint8_t clicks, uint8_t required_clicks)
{
    if (required_clicks == 0) {
        required_clicks = 1;
    }
    if (clicks > required_clicks) {
        clicks = required_clicks;
    }

    fill(0, 0, 0);
    for (int i = 0; i < TATER_LED_COUNT; i++) {
        uint8_t segment = (uint8_t)(((i + 1) * required_clicks + TATER_LED_COUNT - 1) / TATER_LED_COUNT);
        if (segment <= clicks) {
            set_pixel(i, TATER_ORANGE.r, TATER_ORANGE.g, TATER_ORANGE.b);
        } else {
            set_pixel(i, 20, 10, 0);
        }
    }
}

static void setup_reset_countdown(uint32_t tick, uint8_t remaining_steps, uint8_t total_steps)
{
    if (total_steps == 0) {
        total_steps = 1;
    }
    if (remaining_steps > total_steps) {
        remaining_steps = total_steps;
    }

    uint8_t lit = (uint8_t)(((uint16_t)remaining_steps * TATER_LED_COUNT + total_steps - 1) / total_steps);
    uint8_t pulse = (uint8_t)(110 + ((tick % 8) * 18));
    if (pulse > 255) {
        pulse = 255;
    }

    for (int i = 0; i < TATER_LED_COUNT; i++) {
        if (i < lit) {
            rgb_t color = remaining_steps <= (total_steps / 4) ? TATER_RED : TATER_ORANGE;
            set_pixel(i, apply_level(color.r, pulse), apply_level(color.g, pulse), apply_level(color.b, pulse));
        } else {
            set_pixel(i, 8, 0, 0);
        }
    }
}

static void setup_reset_success(uint32_t tick)
{
    uint8_t level = (tick % 2) == 0 ? 255 : 120;
    for (int i = 0; i < TATER_LED_COUNT; i++) {
        set_pixel(
            i,
            apply_level(TATER_GREEN.r, level),
            apply_level(TATER_GREEN.g, level),
            apply_level(TATER_GREEN.b, level)
        );
    }
}

static void volume_feedback(uint8_t volume_percent)
{
    if (volume_percent > 100) {
        volume_percent = 100;
    }
    uint8_t lit = (uint8_t)(((uint16_t)volume_percent * TATER_LED_COUNT + 99) / 100);
    fill(0, 0, 0);
    for (int i = 0; i < TATER_LED_COUNT; i++) {
        if (i < lit) {
            set_pixel(i, TATER_ORANGE.r, TATER_ORANGE.g, TATER_ORANGE.b);
        } else {
            set_pixel(i, 18, 4, 0);
        }
    }
}

static void cardinal_feedback(rgb_t color, uint8_t level)
{
    fill(0, 0, 0);
    const int quarter = TATER_LED_COUNT / 4;
    set_pixel(0, apply_level(color.r, level), apply_level(color.g, level), apply_level(color.b, level));
    set_pixel(quarter, apply_level(color.r, level), apply_level(color.g, level), apply_level(color.b, level));
    set_pixel(quarter * 2, apply_level(color.r, level), apply_level(color.g, level), apply_level(color.b, level));
    set_pixel(quarter * 3, apply_level(color.r, level), apply_level(color.g, level), apply_level(color.b, level));
}

static void mute_feedback(uint32_t tick, bool muted)
{
    uint8_t level = muted ? 255 : (uint8_t)(140 + (uint8_t)(triangle_wave(tick, 12) * 90.0f));
    cardinal_feedback(muted ? TATER_ORANGE : TATER_GREEN, level);
}

static bool render_setup_reset_feedback(void)
{
    uint8_t mode = s_setup_feedback_mode;
    if (mode == 0) {
        return false;
    }

    uint8_t value = s_setup_feedback_value;
    uint8_t total = s_setup_feedback_total;
    if (mode == 1) {
        setup_reset_clicks(value, total);
    } else if (mode == 2) {
        setup_reset_countdown(s_animation_tick, value, total);
    } else {
        setup_reset_success(s_animation_tick);
    }
    return true;
}

static bool render_button_feedback(void)
{
    uint8_t mode = s_button_feedback_mode;
    if (mode == 0) {
        return false;
    }
    if (esp_timer_get_time() >= s_button_feedback_until_us) {
        s_button_feedback_mode = 0;
        return false;
    }

    if (mode == 1) {
        volume_feedback(s_button_feedback_value);
    } else if (mode == 2) {
        mute_feedback(s_animation_tick, s_button_feedback_value != 0);
    } else {
        return false;
    }
    return true;
}

static bool render_idle_mute_indicator(const tater_live_settings_t *settings)
{
    if (!settings || !settings->muted || s_state != TATER_STATE_IDLE) {
        return false;
    }
    cardinal_feedback(TATER_ORANGE, 220);
    return true;
}

static void render(void)
{
    if (s_render_epoch != s_state_epoch) {
        s_render_epoch = s_state_epoch;
        s_animation_tick = 0;
        s_speaking_radius = 1.25f;
        s_audio_glow_envelope = 0.0f;
        s_music_envelope = 0.0f;
        memset(s_music_bars, 0, sizeof(s_music_bars));
        s_tool_forward = true;
        s_tool_index = 0;
        s_listening_position = (float)TATER_LED_COUNT / 2.0f;
        s_listening_dominant_led = TATER_LED_COUNT / 2;
        s_listening_delay = 0.0f;
        for (int i = 0; i < TATER_LED_COUNT; i++) {
            s_direction_scores[i] = 0.0f;
        }
        s_listening_last_update_us = 0;
        s_listening_last_valid_us = 0;
        memset(s_thinking_levels, 0, sizeof(s_thinking_levels));
        if (s_state == TATER_STATE_LISTENING ||
            s_state == TATER_STATE_IDLE ||
            s_state == TATER_STATE_DISCONNECTED ||
            s_state == TATER_STATE_PROVISIONING ||
            s_state == TATER_STATE_TIMER ||
            s_state == TATER_STATE_OTA ||
            s_state == TATER_STATE_ERROR) {
            tater_doa_direction_memory_reset(
                &s_reply_direction,
                TATER_LED_COUNT,
                TATER_LED_COUNT / 2);
        }
    }

    if (s_state == TATER_STATE_LISTENING) {
        remember_listening_direction();
    }

    if (render_setup_reset_feedback()) {
        refresh_leds();
        s_animation_tick++;
        return;
    }

    if (render_xmos_update_feedback()) {
        refresh_leds();
        s_animation_tick++;
        return;
    }

    if (render_button_feedback()) {
        refresh_leds();
        s_animation_tick++;
        return;
    }

    const tater_live_settings_t *settings = tater_live_settings_get();
    rgb_t voice_color = configured_voice_color(settings);

    if (music_active() && s_state == TATER_STATE_IDLE) {
        render_music_animation(settings, s_animation_tick);
        refresh_leds();
        s_animation_tick++;
        return;
    }

    if (render_idle_mute_indicator(settings)) {
        refresh_leds();
        s_animation_tick++;
        return;
    }

    switch (s_state) {
    case TATER_STATE_PROVISIONING:
        twinkle(s_animation_tick, TATER_WARM_WHITE);
        break;
    case TATER_STATE_IDLE:
        fill(0, 0, 0);
        break;
    case TATER_STATE_LISTENING:
        render_voice_animation(settings ? settings->led_listening_animation : "", "directional", s_animation_tick, voice_color);
        break;
    case TATER_STATE_THINKING:
        render_voice_animation(settings ? settings->led_thinking_animation : "", "sparkle", s_animation_tick, voice_color);
        break;
    case TATER_STATE_SPEAKING:
        render_voice_animation(settings ? settings->led_replying_animation : "", "audio_glow", s_animation_tick, voice_color);
        break;
    case TATER_STATE_TOOL_CALL:
        render_voice_animation(settings ? settings->led_tool_call_animation : "", "ping_pong", s_animation_tick, voice_color);
        break;
    case TATER_STATE_TIMER:
        render_voice_animation("heartbeat", "heartbeat", s_animation_tick, TATER_RED);
        break;
    case TATER_STATE_OTA:
        paired_spinner(s_animation_tick, TATER_ORANGE, false);
        break;
    case TATER_STATE_ERROR:
        error_pulse(s_animation_tick, TATER_ORANGE);
        break;
    case TATER_STATE_DISCONNECTED:
    default:
        twinkle(s_animation_tick, TATER_ORANGE);
        break;
    }
    refresh_leds();
    s_animation_tick++;
}

static void led_task(void *arg)
{
    while (true) {
        if (s_led_ready) {
            render();
        }
#if TATER_BOARD_RESPEAKER_XVF3800
        // Seeed's XVF3800 examples limit custom ring updates to 100 ms.
        // The LED, DoA, and mute controls all share the same I2C endpoint.
        uint32_t delay_ms = 100;
#else
        uint32_t delay_ms = 80;
        if ((music_active() && s_state == TATER_STATE_IDLE) || s_state == TATER_STATE_SPEAKING) {
            delay_ms = 40;
        } else if (s_state == TATER_STATE_LISTENING) {
#if TATER_BOARD_SAT1
            delay_ms = 30;
#elif TATER_BOARD_VOICE_PE
            delay_ms = 25;
#else
            delay_ms = 50;
#endif
        }
#endif
#if TATER_BOARD_SAT1
        delay_ms = 100;
#endif
        vTaskDelay(pdMS_TO_TICKS(delay_ms));
    }
}

static esp_err_t start_led_task(void)
{
    // Rendering never writes flash; keep DMA-capable RAM for radio/audio work.
    return xTaskCreatePinnedToCoreWithCaps(led_task, "tater_leds", 4096, NULL, 4,
        NULL, 0, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}

esp_err_t tater_leds_init(void)
{
#if TATER_BOARD_RESPEAKER_XVF3800
    esp_err_t err = tater_audio_xvf3800_control_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "xvf3800 led control init failed: %s", esp_err_to_name(err));
        return err;
    }
    memset(s_xvf_pixels, 0, sizeof(s_xvf_pixels));
    s_led_ready = true;
    ESP_ERROR_CHECK_WITHOUT_ABORT(tater_audio_xvf3800_set_led_ring(s_xvf_pixels, TATER_LED_COUNT));
    return start_led_task();
#else
    gpio_config_t power_config = {
        .pin_bit_mask = 1ULL << TATER_LED_POWER_EN,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    esp_err_t power_err = gpio_config(&power_config);
    if (power_err != ESP_OK) {
        ESP_LOGE(TAG, "led power gpio init failed: %s", esp_err_to_name(power_err));
        return power_err;
    }
    gpio_set_level(TATER_LED_POWER_EN, 1);

    led_strip_config_t strip_config = {
        .strip_gpio_num = TATER_LED_PIN,
        .max_leds = TATER_LED_COUNT,
        .led_model = LED_MODEL_WS2812,
        .led_pixel_format = LED_PIXEL_FORMAT_GRB,
        .flags = {
            .invert_out = false,
        },
    };
    led_strip_rmt_config_t rmt_config = {
        .clk_src = RMT_CLK_SRC_DEFAULT,
        .resolution_hz = 10 * 1000 * 1000,
        .mem_block_symbols = 64,
        .flags = {
            .with_dma = false,
        },
    };
    esp_err_t err = led_strip_new_rmt_device(&strip_config, &rmt_config, &s_strip);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "led strip init failed: %s", esp_err_to_name(err));
        return err;
    }
    led_strip_clear(s_strip);
    s_led_ready = true;
    return start_led_task();
#endif
}

void tater_leds_set_state(tater_state_t state)
{
    if (s_state != state) {
        s_state = state;
        s_state_epoch++;
    }
}

void tater_leds_set_brightness(uint8_t brightness)
{
    s_brightness = brightness > 100 ? 100 : brightness;
}

void tater_leds_show_setup_reset_clicks(uint8_t clicks, uint8_t required_clicks)
{
    s_setup_feedback_value = clicks;
    s_setup_feedback_total = required_clicks ? required_clicks : 1;
    s_setup_feedback_mode = 1;
}

void tater_leds_show_setup_reset_countdown(uint8_t remaining_steps, uint8_t total_steps)
{
    s_setup_feedback_value = remaining_steps;
    s_setup_feedback_total = total_steps ? total_steps : 1;
    s_setup_feedback_mode = 2;
}

void tater_leds_show_setup_reset_success(void)
{
    s_setup_feedback_value = 0;
    s_setup_feedback_total = 0;
    s_setup_feedback_mode = 3;
}

void tater_leds_clear_setup_reset_feedback(void)
{
    s_setup_feedback_mode = 0;
    s_setup_feedback_value = 0;
    s_setup_feedback_total = 0;
}

void tater_leds_show_volume(uint8_t volume_percent)
{
    if (volume_percent > 100) {
        volume_percent = 100;
    }
    s_button_feedback_value = volume_percent;
    s_button_feedback_until_us = esp_timer_get_time() + 1200000;
    s_button_feedback_mode = 1;
}

void tater_leds_show_mute(bool muted)
{
    s_button_feedback_value = muted ? 1 : 0;
    s_button_feedback_until_us = esp_timer_get_time() + 1600000;
    s_button_feedback_mode = 2;
}

void tater_leds_set_music_active(bool active)
{
    bool changed;
    portENTER_CRITICAL(&s_music_visual_lock);
    changed = s_music_active != active;
    s_music_active = active;
    if (!active) {
        s_music_color_valid = false;
        s_music_visual_updated_us = 0;
        s_music_transient_us = 0;
        s_music_spectrum_count = 0;
        s_music_spectrum_updated_us = 0;
    }
    portEXIT_CRITICAL(&s_music_visual_lock);
    if (changed) {
        s_state_epoch++;
    }
}

void tater_leds_set_music_color(bool valid, uint8_t red, uint8_t green, uint8_t blue)
{
    uint8_t peak = red;
    if (green > peak) {
        peak = green;
    }
    if (blue > peak) {
        peak = blue;
    }
    valid = valid && peak > 0;
    if (valid && peak < 255) {
        float scale = 255.0f / (float)peak;
        red = clamp_u8((float)red * scale);
        green = clamp_u8((float)green * scale);
        blue = clamp_u8((float)blue * scale);
    }
    portENTER_CRITICAL(&s_music_visual_lock);
    s_music_color_valid = valid;
    s_music_color = (rgb_t){red, green, blue};
    portEXIT_CRITICAL(&s_music_visual_lock);
}

void tater_leds_set_music_loudness(uint16_t loudness, bool transient)
{
    float encoded = (float)loudness / 65535.0f;
    float db = (encoded * 60.0f) - 60.0f;
    float linear = powf(10.0f, db / 20.0f);
    int64_t now_us = esp_timer_get_time();
    portENTER_CRITICAL(&s_music_visual_lock);
    s_music_visual_level = clamp01(linear);
    s_music_visual_updated_us = now_us;
    if (transient) {
        s_music_transient_us = now_us;
    }
    portEXIT_CRITICAL(&s_music_visual_lock);
}

void tater_leds_set_music_spectrum(const uint16_t *bins, size_t count)
{
    if (!bins || count == 0) {
        return;
    }
    float normalized[TATER_LED_COUNT] = {0};
    for (size_t index = 0; index < TATER_LED_COUNT; index++) {
        size_t source = (index * count) / TATER_LED_COUNT;
        if (source >= count) {
            source = count - 1;
        }
        normalized[index] = (float)bins[source] / 65535.0f;
    }
    portENTER_CRITICAL(&s_music_visual_lock);
    memcpy(s_music_spectrum, normalized, sizeof(normalized));
    s_music_spectrum_count = TATER_LED_COUNT;
    s_music_spectrum_updated_us = esp_timer_get_time();
    portEXIT_CRITICAL(&s_music_visual_lock);
}

void tater_leds_clear_music_visualizer(void)
{
    portENTER_CRITICAL(&s_music_visual_lock);
    s_music_visual_updated_us = 0;
    s_music_transient_us = 0;
    s_music_spectrum_count = 0;
    s_music_spectrum_updated_us = 0;
    portEXIT_CRITICAL(&s_music_visual_lock);
}

#endif
