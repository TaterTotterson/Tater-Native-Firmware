#include "audio_i2s.h"
#include "board.h"

#if TATER_BOARD_ATOM_ECHO

#include <stdlib.h>
#include <string.h>
#include "driver/i2s_pdm.h"
#include "driver/i2s_std.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "native_settings.h"
#include "tater_protocol.h"
#include "wake_engine.h"

static const char *TAG = "tater_atom_audio";
static i2s_chan_handle_t s_rx;
static i2s_chan_handle_t s_tx;
static SemaphoreHandle_t s_bus_lock;
static SemaphoreHandle_t s_session_lock;
static TaskHandle_t s_audio_task;
static volatile bool s_playing;
static float s_speaker_level;

/* GPIO33 is both the PDM microphone clock and the amplifier's LRCLK.
 * Recreate I2S0 when changing direction so only one clock can drive it. */
static esp_err_t microphone_start(void)
{
    i2s_chan_config_t channel = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    channel.dma_desc_num = 6;
    channel.dma_frame_num = TATER_MIC_CHUNK_FRAMES;
    ESP_RETURN_ON_ERROR(i2s_new_channel(&channel, NULL, &s_rx), TAG, "PDM channel");
    i2s_pdm_rx_config_t config = {
        .clk_cfg = I2S_PDM_RX_CLK_DEFAULT_CONFIG(TATER_MIC_SAMPLE_RATE),
        .slot_cfg = I2S_PDM_RX_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO),
        .gpio_cfg = {
            .clk = TATER_MIC_I2S_WS,
            .din = TATER_MIC_I2S_DIN,
        },
    };
    esp_err_t err = i2s_channel_init_pdm_rx_mode(s_rx, &config);
    if (err == ESP_OK) err = i2s_channel_enable(s_rx);
    if (err != ESP_OK) {
        i2s_del_channel(s_rx);
        s_rx = NULL;
    }
    return err;
}

esp_err_t tater_audio_i2s_init(void)
{
    if (s_bus_lock) return ESP_OK;
    s_bus_lock = xSemaphoreCreateMutex();
    s_session_lock = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(s_bus_lock && s_session_lock, ESP_ERR_NO_MEM, TAG, "audio mutex");
    ESP_RETURN_ON_ERROR(microphone_start(), TAG, "microphone start");
    // Initialize the speaker driver's persistent interrupt/clock resources
    // before wake reserves the largest internal heap blocks.
    ESP_RETURN_ON_ERROR(tater_audio_speaker_begin(), TAG, "speaker initialize");
    ESP_RETURN_ON_ERROR(tater_audio_speaker_end(), TAG, "microphone restore");
    ESP_LOGI(TAG, "Atom Echo PDM mic ready: 16 kHz, clock=33 data=23; half-duplex speaker");
    return ESP_OK;
}

esp_err_t tater_audio_atom_suspend_microphone(void)
{
    xSemaphoreTake(s_bus_lock, portMAX_DELAY);
    if (s_rx) {
        i2s_channel_disable(s_rx);
        i2s_del_channel(s_rx);
        s_rx = NULL;
    }
    xSemaphoreGive(s_bus_lock);
    return ESP_OK;
}

esp_err_t tater_audio_atom_resume_microphone(void)
{
    xSemaphoreTake(s_bus_lock, portMAX_DELAY);
    esp_err_t err = s_rx ? ESP_OK : microphone_start();
    xSemaphoreGive(s_bus_lock);
    return err;
}

esp_err_t tater_audio_speaker_begin(void)
{
    ESP_RETURN_ON_FALSE(s_bus_lock && s_session_lock, ESP_ERR_INVALID_STATE, TAG, "audio not initialized");
    ESP_RETURN_ON_FALSE(xSemaphoreTake(s_session_lock, pdMS_TO_TICKS(5000)) == pdTRUE,
                        ESP_ERR_TIMEOUT, TAG, "speaker busy");
    xSemaphoreTake(s_bus_lock, portMAX_DELAY);
    if (s_rx) {
        i2s_channel_disable(s_rx);
        i2s_del_channel(s_rx);
        s_rx = NULL;
    }
    i2s_chan_config_t channel = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    channel.dma_desc_num = 4;
    channel.dma_frame_num = 160;
    channel.auto_clear = true;
    esp_err_t err = i2s_new_channel(&channel, &s_tx, NULL);
    i2s_std_config_t config = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(TATER_SPK_SAMPLE_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = TATER_SPK_I2S_BCLK,
            .ws = TATER_SPK_I2S_WS,
            .dout = TATER_SPK_I2S_DOUT,
            .din = I2S_GPIO_UNUSED,
        },
    };
    if (err == ESP_OK) err = i2s_channel_init_std_mode(s_tx, &config);
    if (err == ESP_OK) err = i2s_channel_enable(s_tx);
    s_playing = err == ESP_OK;
    if (err != ESP_OK) {
        if (s_tx) { i2s_del_channel(s_tx); s_tx = NULL; }
        ESP_ERROR_CHECK_WITHOUT_ABORT(microphone_start());
        xSemaphoreGive(s_session_lock);
    }
    xSemaphoreGive(s_bus_lock);
    return err;
}

esp_err_t tater_audio_write_speaker_frames(const int16_t *frames, size_t count)
{
    if (!frames || !count) return ESP_ERR_INVALID_ARG;
    if (!s_playing) return ESP_ERR_INVALID_STATE;
    uint64_t level = 0;
    for (size_t i = 0; i < count * 2; i++) level += abs((int)frames[i]);
    s_speaker_level = (float)level / (float)(count * 2 * 32768U);
    const uint8_t *cursor = (const uint8_t *)frames;
    size_t remaining = count * 2 * sizeof(int16_t);
    while (remaining) {
        size_t written = 0;
        esp_err_t err = i2s_channel_write(s_tx, cursor, remaining, &written, 1000);
        if (err != ESP_OK) return err;
        if (!written) return ESP_ERR_TIMEOUT;
        cursor += written;
        remaining -= written;
    }
    return ESP_OK;
}

esp_err_t tater_audio_speaker_end(void)
{
    if (!s_playing) return ESP_OK;
    /* Allow the last queued DMA frames to reach the amplifier. */
    vTaskDelay(pdMS_TO_TICKS(45));
    xSemaphoreTake(s_bus_lock, portMAX_DELAY);
    i2s_channel_disable(s_tx);
    i2s_del_channel(s_tx);
    s_tx = NULL;
    s_playing = false;
    s_speaker_level = 0;
    esp_err_t err = microphone_start();
    xSemaphoreGive(s_bus_lock);
    xSemaphoreGive(s_session_lock);
    return err;
}

static void microphone_task(void *arg)
{
    (void)arg;
    int16_t pcm[TATER_MIC_CHUNK_FRAMES];
    int32_t dc_q8 = 0;
    uint32_t chunks = 0;
    uint64_t processing_us = 0;
    int64_t started_us = esp_timer_get_time();
    while (true) {
        size_t bytes = 0;
        esp_err_t err = ESP_ERR_INVALID_STATE;
        xSemaphoreTake(s_bus_lock, portMAX_DELAY);
        if (s_rx) err = i2s_channel_read(s_rx, pcm, sizeof(pcm), &bytes, 30);
        xSemaphoreGive(s_bus_lock);
        if (err != ESP_OK || !bytes) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        size_t samples = bytes / sizeof(int16_t);
        int32_t peak = 0;
        for (size_t i = 0; i < samples; i++) {
            dc_q8 += (((int32_t)pcm[i] * 256) - dc_q8) / 1024;
            int32_t value = ((int32_t)pcm[i] - dc_q8 / 256) * 4;
            if (value > INT16_MAX) value = INT16_MAX;
            if (value < INT16_MIN) value = INT16_MIN;
            pcm[i] = (int16_t)value;
            if (abs((int)value) > peak) peak = abs((int)value);
        }
        int64_t process_start_us = esp_timer_get_time();
        tater_wake_engine_note_audio(pcm, samples);
        tater_wake_engine_process(pcm, samples);
        processing_us += esp_timer_get_time() - process_start_us;
        if (tater_protocol_voice_active()) tater_protocol_send_audio(pcm, samples);
        if (++chunks % 1500 == 0) {
            ESP_LOGI(TAG, "mic alive chunks=%lu peak=%ld heap=%lu processing_us=%lu audio_ms=%lu wall_ms=%lu",
                     (unsigned long)chunks, (long)peak, (unsigned long)esp_get_free_heap_size(),
                     (unsigned long)(processing_us / chunks), (unsigned long)(chunks * 10),
                     (unsigned long)((esp_timer_get_time() - started_us) / 1000));
        }
        // Inference can keep RX continuously backlogged on the original
        // ESP32. Give IDLE1 a scheduling slot without disabling its watchdog.
        vTaskDelay(1);
    }
}

void tater_audio_i2s_start_task(void)
{
    if (!s_audio_task && xTaskCreatePinnedToCore(microphone_task, "atom_mic", 6144, NULL,
                                               5, &s_audio_task, 1) != pdPASS) {
        ESP_LOGE(TAG, "microphone task allocation failed");
    }
}

bool tater_audio_speaker_ready(void) { return s_bus_lock != NULL; }
float tater_audio_speaker_level(void) { return s_speaker_level; }
bool tater_audio_speaker_render_clock_snapshot(tater_audio_render_clock_t *out) { (void)out; return false; }
bool tater_audio_doa_snapshot(tater_audio_doa_t *out) { (void)out; return false; }
bool tater_audio_xmos_status_snapshot(tater_audio_xmos_status_t *out) { (void)out; return false; }
bool tater_audio_power_status_snapshot(tater_audio_power_status_t *out) { (void)out; return false; }
esp_err_t tater_audio_sat1_set_output_mode(const char *mode) { (void)mode; return ESP_ERR_NOT_SUPPORTED; }
bool tater_audio_sat1_output_status_snapshot(tater_audio_output_status_t *out) { (void)out; return false; }
esp_err_t tater_audio_sat1_read_buttons(uint8_t *buttons) { (void)buttons; return ESP_ERR_NOT_SUPPORTED; }
esp_err_t tater_audio_xvf3800_control_init(void) { return ESP_ERR_NOT_SUPPORTED; }
esp_err_t tater_audio_xvf3800_set_led_ring(const uint8_t *rgb, size_t count) { (void)rgb; (void)count; return ESP_ERR_NOT_SUPPORTED; }
esp_err_t tater_audio_xvf3800_set_mute(bool muted) { (void)muted; return ESP_ERR_NOT_SUPPORTED; }
esp_err_t tater_audio_xvf3800_read_mute(bool *muted) { (void)muted; return ESP_ERR_NOT_SUPPORTED; }

#endif
