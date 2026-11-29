#include "audio_i2s.h"
#include "board.h"
#include "button.h"
#include "ble_scanner.h"
#include "ble_proxy.h"
#include "cache_storage.h"
#include "driver/gpio.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"
#include "leds.h"
#include "ota_update.h"
#include "playback.h"
#include "provisioning.h"
#include "sendspin_player.h"
#include "task_cleanup.h"
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include "tater_config.h"
#include "tater_protocol.h"
#include "wake_engine.h"
#include "wifi_station.h"
#include "network_manager.h"
#include "native_settings.h"
#include "usb_ethernet.h"

#include <inttypes.h>

static const char *TAG = "tater_app";
static tater_config_t s_config;

static void set_speaker_amp(bool enabled)
{
#ifdef TATER_SPK_AMP_EN
    gpio_config_t cfg = {
        .pin_bit_mask = 1ULL << TATER_SPK_AMP_EN,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&cfg));
    gpio_set_level(TATER_SPK_AMP_EN, enabled ? 1 : 0);
#else
    (void)enabled;
#endif
}

static void on_tater_state(tater_state_t state, const char *detail)
{
    ESP_LOGI(TAG, "state=%d detail=%s", (int)state, detail ? detail : "");
    tater_leds_set_state(state);
}

static void on_tater_play_url(const char *url, tater_state_t visual_state)
{
    ESP_LOGI(TAG, "play.url received: %s", url ? url : "");
    tater_leds_set_state(visual_state);
    esp_err_t err = tater_playback_play_url(url);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "playback start failed: %s", esp_err_to_name(err));
        char detail[96];
        snprintf(detail, sizeof(detail), "playback start failed: %s", esp_err_to_name(err));
        tater_protocol_send_log("error", detail);
        tater_protocol_send_playback_finished_status(false, false);
    }
}

static void on_tater_play_tone(uint32_t frequency_hz, uint32_t duration_ms, uint8_t volume_percent)
{
    ESP_LOGI(
        TAG,
        "play.tone received: frequency=%" PRIu32 " duration_ms=%" PRIu32 " volume_percent=%u",
        frequency_hz,
        duration_ms,
        volume_percent
    );
    tater_leds_set_state(TATER_STATE_SPEAKING);
    esp_err_t err = tater_playback_play_tone(frequency_hz, duration_ms, volume_percent);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "tone start failed: %s", esp_err_to_name(err));
        tater_protocol_send_log("error", "tone start failed");
    }
}

static void restore_leds_after_ota_failure(esp_err_t error)
{
    (void)error;
    tater_sendspin_release_native_audio();
    tater_state_t state = TATER_STATE_IDLE;
    if (!tater_protocol_is_connected()) {
        state = TATER_STATE_DISCONNECTED;
    } else if (tater_protocol_timer_is_active()) {
        state = TATER_STATE_TIMER;
    } else if (tater_protocol_voice_active()) {
        state = TATER_STATE_LISTENING;
    }
    tater_leds_set_state(state);
}

static void on_tater_ota_url(const char *url)
{
    ESP_LOGW(TAG, "ota.url received: %s", url ? url : "");
    tater_playback_stop();
    if (!tater_sendspin_claim_native_audio(3000)) {
        ESP_LOGW(TAG, "Sendspin did not release the speaker before OTA");
    }
    tater_leds_set_state(TATER_STATE_OTA);
    esp_err_t err = tater_ota_start_url(url, restore_leds_after_ota_failure);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "OTA start failed: %s", esp_err_to_name(err));
        if (!tater_ota_is_running()) {
            restore_leds_after_ota_failure(err);
        }
        return;
    }
}

void app_main(void)
{
    tater_protocol_record_boot_heap("entry");
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);
    // Reserve cleanup resources before audio/network workers consume the heap.
    ESP_ERROR_CHECK(tater_task_cleanup_init());
    ESP_ERROR_CHECK_WITHOUT_ABORT(tater_cache_init());

    ESP_ERROR_CHECK(tater_config_load(&s_config));
    tater_protocol_record_boot_heap("config");
    // Protect controller memory before USB, Wi-Fi and Sendspin start workers.
    // Its radio and host remain disabled until an explicit Bluetooth request.
    if (tater_config_has_network(&s_config)) {
        tater_ble_scanner_init(tater_protocol_send_ble_adverts);
    }
    tater_protocol_record_boot_heap("ble");
    ESP_ERROR_CHECK(tater_leds_init());
    ESP_ERROR_CHECK(tater_button_init());
#if TATER_BOARD_ATOM_ECHO
    tater_live_settings_init_defaults();
#endif

    ESP_ERROR_CHECK(tater_network_init());
    esp_err_t usb_err = tater_usb_ethernet_start();
    tater_protocol_record_boot_heap("usb");
    ESP_ERROR_CHECK_WITHOUT_ABORT(usb_err);
    bool wired_setup_unavailable = !tater_config_has_wifi(&s_config)
        && (usb_err != ESP_OK || strcmp(tater_usb_ethernet_status(), "console_preserved") == 0);

    if (!tater_config_has_network(&s_config) || wired_setup_unavailable) {
        ESP_LOGW(TAG, "network setup required; starting provisioning (usb=%s)", tater_usb_ethernet_status());
        tater_leds_set_state(TATER_STATE_PROVISIONING);
        ESP_ERROR_CHECK(tater_provisioning_start(&s_config));
#if TATER_BOARD_ATOM_ECHO
        ESP_ERROR_CHECK(tater_audio_i2s_init());
        ESP_ERROR_CHECK(tater_playback_init());
        tater_wake_engine_set_setup_diagnostics(true);
        ESP_ERROR_CHECK_WITHOUT_ABORT(tater_wake_engine_init());
        tater_audio_i2s_start_task();
        ESP_LOGI(TAG, "USB wake diagnostics active during setup; say Hey Tater to test wake and boundary models");
#endif
        int tick = 0;
        while (true) {
            vTaskDelay(pdMS_TO_TICKS(1000));
#if TATER_BOARD_ATOM_ECHO
            tater_wake_engine_poll();
#endif
            if (++tick >= 10) {
                ESP_LOGI(
                    TAG,
                    "provisioning active; connect to %s then open http://192.168.4.1",
                    tater_provisioning_ssid()
                );
                tick = 0;
            }
        }
    }

    set_speaker_amp(true);
    ESP_ERROR_CHECK(tater_audio_i2s_init());
    ESP_ERROR_CHECK(tater_playback_init());
    tater_protocol_record_boot_heap("audio");

    err = tater_config_has_wifi(&s_config) ? tater_wifi_connect(&s_config) : ESP_OK;
    if (err != ESP_OK) {
        ESP_LOGW(
            TAG,
            "initial Wi-Fi connection unavailable (%s); preserving credentials and continuing background recovery",
            esp_err_to_name(err)
        );
        tater_leds_set_state(TATER_STATE_DISCONNECTED);
    }
    tater_protocol_record_boot_heap("wifi");
    tater_protocol_init(&s_config, on_tater_state, on_tater_play_url, on_tater_play_tone, on_tater_ota_url);
    tater_protocol_record_boot_heap("proto");
    ESP_ERROR_CHECK_WITHOUT_ABORT(tater_sendspin_init(&s_config));
    tater_protocol_start();
    ESP_ERROR_CHECK_WITHOUT_ABORT(tater_wake_engine_init());
    tater_protocol_record_boot_heap("wake");

    tater_audio_i2s_start_task();
    tater_button_start_task();
    tater_protocol_record_boot_heap("workers");

    unsigned service_ticks = 0;
    unsigned heartbeat_ticks = 0;
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(10));
        tater_wake_engine_poll();
        // Preserve the 250 ms Bluetooth poll and five-second heartbeat cadence.
        if (++service_ticks < 25) {
            continue;
        }
        service_ticks = 0;
        tater_ble_proxy_poll();
        tater_ble_scanner_poll(tater_protocol_audio_busy());
        if (++heartbeat_ticks < 20) {
            continue;
        }
        heartbeat_ticks = 0;
        ESP_LOGI(
            TAG,
            "heartbeat connected=%d voice_active=%d free_heap=%lu",
            tater_protocol_is_connected(),
            tater_protocol_voice_active(),
            (unsigned long)esp_get_free_heap_size()
        );
        const char *status_state = tater_protocol_timer_is_active()
            ? "timer"
            : (tater_protocol_voice_active() ? "listening" : "idle");
        tater_protocol_send_status(status_state);
    }
}
