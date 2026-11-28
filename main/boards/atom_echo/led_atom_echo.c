#include "leds.h"
#include "board.h"

#if TATER_BOARD_ATOM_ECHO
#include <stdio.h>
#include "led_strip.h"
#include "native_settings.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static led_strip_handle_t s_strip;
static volatile tater_state_t s_state = TATER_STATE_DISCONNECTED;
static uint8_t s_brightness = 80;
static volatile uint8_t s_feedback;

static void led_task(void *arg)
{
    (void)arg;
    unsigned tick = 0;
    while (true) {
        uint8_t red = 255, green = 90, blue = 31;
        unsigned pulse = tick++ % 40;
        unsigned level = 12 + (pulse < 20 ? pulse : 40 - pulse) * 4;
        switch (s_state) {
        case TATER_STATE_PROVISIONING: red = green = blue = 255; break;
        case TATER_STATE_LISTENING: red = 30; green = 90; blue = 255; break;
        case TATER_STATE_TIMER: red = 30; green = 220; blue = 70; break;
        case TATER_STATE_ERROR: red = 255; green = 0; blue = 0; break;
        case TATER_STATE_IDLE: level = 4; break;
        case TATER_STATE_DISCONNECTED: level = 8; break;
        default: break;
        }
        const tater_live_settings_t *settings = tater_live_settings_get();
        if (settings && s_state != TATER_STATE_PROVISIONING && s_state != TATER_STATE_ERROR
                && s_state != TATER_STATE_TIMER && s_state != TATER_STATE_LISTENING) {
            unsigned color;
            if (sscanf(settings->led_color, "#%06x", &color) == 1) {
                red = color >> 16; green = color >> 8; blue = color;
            }
        }
        if (s_feedback) { red = 255; green = 200; blue = 150; level = pulse < 20 ? 80 : 8; }
        led_strip_set_pixel(s_strip, 0, red * level * s_brightness / 10000,
                           green * level * s_brightness / 10000, blue * level * s_brightness / 10000);
        led_strip_refresh(s_strip);
        vTaskDelay(pdMS_TO_TICKS(40));
    }
}

esp_err_t tater_leds_init(void)
{
    led_strip_config_t config = {
        .strip_gpio_num = TATER_LED_PIN, .max_leds = 1,
        .led_model = LED_MODEL_SK6812, .led_pixel_format = LED_PIXEL_FORMAT_GRB,
    };
    led_strip_rmt_config_t rmt = {.clk_src = RMT_CLK_SRC_DEFAULT, .resolution_hz = 10000000, .mem_block_symbols = 64};
    esp_err_t err = led_strip_new_rmt_device(&config, &rmt, &s_strip);
    if (err != ESP_OK) return err;
    return xTaskCreate(led_task, "atom_led", 2048, NULL, 3, NULL) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}
void tater_leds_set_state(tater_state_t state) { s_state = state; }
void tater_leds_set_brightness(uint8_t value) { s_brightness = value > 100 ? 100 : value; }
void tater_leds_show_setup_reset_clicks(uint8_t clicks, uint8_t required) { (void)required; s_feedback = clicks; }
void tater_leds_show_setup_reset_countdown(uint8_t remaining, uint8_t total) { (void)total; s_feedback = remaining; }
void tater_leds_show_setup_reset_success(void) { s_feedback = 1; }
void tater_leds_clear_setup_reset_feedback(void) { s_feedback = 0; }
void tater_leds_show_volume(uint8_t value) { (void)value; }
void tater_leds_show_mute(bool muted) { (void)muted; }
void tater_leds_set_music_active(bool active) { (void)active; }
void tater_leds_set_music_color(bool valid, uint8_t red, uint8_t green, uint8_t blue) { (void)valid; (void)red; (void)green; (void)blue; }
void tater_leds_set_music_loudness(uint16_t value, bool transient) { (void)value; (void)transient; }
void tater_leds_set_music_spectrum(const uint16_t *bins, size_t count) { (void)bins; (void)count; }
void tater_leds_clear_music_visualizer(void) {}
#endif
