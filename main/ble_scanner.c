#include "ble_scanner.h"
#include "ble_proxy.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#if CONFIG_BT_ENABLED && CONFIG_BT_NIMBLE_ENABLED
#include "esp_bt.h"
#include "host/ble_gap.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#endif

static const char *TAG = "tater_ble";
static StaticSemaphore_t s_stack_lock_storage;
static SemaphoreHandle_t s_stack_lock;
static StaticSemaphore_t s_host_exited_storage;
static SemaphoreHandle_t s_host_exited;
static TaskHandle_t s_host_task;

#define TATER_BLE_DEDUPE_ENTRIES 48
#define TATER_BLE_RSSI_DELTA_DB 3
#define TATER_BLE_EMIT_MIN_MS 250
#define TATER_BLE_EMIT_MAX_MS 1000
#define TATER_BLE_BATCH_FLUSH_MS 500
#define TATER_BLE_SCAN_INTERVAL_UNITS 512 /* 320 ms in 0.625 ms units. */
#define TATER_BLE_SCAN_WINDOW_UNITS 48    /* 30 ms in 0.625 ms units. */
#define TATER_BLE_CONTROLLER_START_MIN (64 * 1024)
#define TATER_BLE_CONTROLLER_START_LARGEST (16 * 1024)
#define TATER_BLE_HOST_START_MIN (12 * 1024)

typedef struct {
    bool used;
    uint8_t address[6];
    uint8_t address_type;
    uint8_t event_type;
    uint32_t payload_hash;
    int8_t last_rssi;
    uint32_t last_emit_ms;
    uint32_t last_seen_ms;
} tater_ble_dedupe_entry_t;

static portMUX_TYPE s_ble_lock = portMUX_INITIALIZER_UNLOCKED;
static tater_ble_batch_callback_t s_batch_callback;
static volatile bool s_requested_enabled;
static volatile bool s_continuous_enabled;
static volatile bool s_initialized;
static volatile bool s_synced;
static volatile bool s_scanning;
static volatile bool s_paused_for_audio;
static volatile bool s_connection_hold;
static uint32_t s_scan_started_ms;
static uint32_t s_scan_duration_ms;
static tater_ble_advert_t s_batch[TATER_BLE_BATCH_MAX];
static size_t s_batch_count;
static uint32_t s_batch_id;
static uint32_t s_last_flush_ms;
static tater_ble_dedupe_entry_t s_dedupe[TATER_BLE_DEDUPE_ENTRIES];
static tater_ble_scanner_stats_t s_stats;
#if CONFIG_BT_ENABLED && CONFIG_BT_NIMBLE_ENABLED
static bool s_controller_ready;
// Bond persistence can write flash from the host task, so its stack must stay
// internal. Reserve it at link time instead of relying on the late heap.
static StackType_t s_host_stack[CONFIG_BT_NIMBLE_HOST_TASK_STACK_SIZE];
static StaticTask_t s_host_task_storage;

static esp_err_t prepare_controller(void)
{
    if (s_controller_ready) return ESP_OK;
    size_t before = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    size_t largest = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    if (before < TATER_BLE_CONTROLLER_START_MIN || largest < TATER_BLE_CONTROLLER_START_LARGEST) {
        s_stats.last_error = ESP_ERR_NO_MEM;
        ESP_LOGE(TAG, "Bluetooth controller setup skipped: dma_free=%u largest_dma=%u",
            (unsigned)before, (unsigned)largest);
        return ESP_ERR_NO_MEM;
    }
    // Match the old boot order, but do not enable the controller/PHY or host.
    // The SDK allocates internal DMA memory here and can assert if a late
    // request competes with the already-running voice/network workers.
    esp_bt_controller_config_t config = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    esp_err_t err = esp_bt_controller_init(&config);
    s_controller_ready = err == ESP_OK;
    s_stats.last_error = err;
    ESP_LOGI(TAG, "controller prepared=%d dma_before=%u after=%u (radio disabled)",
        s_controller_ready, (unsigned)before,
        (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA));
    return err;
}
#else
static esp_err_t prepare_controller(void) { return ESP_ERR_NOT_SUPPORTED; }
#endif

static uint32_t monotonic_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000ULL);
}

static uint32_t fnv1a_update(uint32_t hash, const uint8_t *data, size_t len)
{
    for (size_t i = 0; i < len; i++) {
        hash ^= data[i];
        hash *= 16777619u;
    }
    return hash;
}

static uint32_t advert_hash(
    const uint8_t address[6],
    uint8_t address_type,
    uint8_t event_type,
    const uint8_t *data,
    size_t data_len
)
{
    uint32_t hash = 2166136261u;
    hash = fnv1a_update(hash, address, 6);
    hash = fnv1a_update(hash, &address_type, 1);
    hash = fnv1a_update(hash, &event_type, 1);
    return fnv1a_update(hash, data, data_len);
}

static bool elapsed_at_least(uint32_t now_ms, uint32_t then_ms, uint32_t duration_ms)
{
    return (uint32_t)(now_ms - then_ms) >= duration_ms;
}

static bool advert_should_emit(
    const uint8_t address[6],
    uint8_t address_type,
    uint8_t event_type,
    const uint8_t *data,
    size_t data_len,
    int8_t rssi,
    uint32_t now_ms
)
{
    const uint32_t hash = advert_hash(address, address_type, event_type, data, data_len);
    tater_ble_dedupe_entry_t *entry = NULL;
    tater_ble_dedupe_entry_t *oldest = &s_dedupe[0];

    for (size_t i = 0; i < TATER_BLE_DEDUPE_ENTRIES; i++) {
        tater_ble_dedupe_entry_t *candidate = &s_dedupe[i];
        if (!candidate->used) {
            entry = candidate;
            break;
        }
        if (
            candidate->payload_hash == hash
            && candidate->address_type == address_type
            && candidate->event_type == event_type
            && memcmp(candidate->address, address, 6) == 0
        ) {
            entry = candidate;
            break;
        }
        if ((int32_t)(candidate->last_seen_ms - oldest->last_seen_ms) < 0) {
            oldest = candidate;
        }
    }

    if (!entry) {
        entry = oldest;
    }

    if (!entry->used || entry->payload_hash != hash
            || entry->address_type != address_type
            || entry->event_type != event_type
            || memcmp(entry->address, address, 6) != 0) {
        memset(entry, 0, sizeof(*entry));
        entry->used = true;
        memcpy(entry->address, address, 6);
        entry->address_type = address_type;
        entry->event_type = event_type;
        entry->payload_hash = hash;
        entry->last_rssi = rssi;
        entry->last_emit_ms = now_ms;
        entry->last_seen_ms = now_ms;
        return true;
    }

    bool emit = elapsed_at_least(now_ms, entry->last_emit_ms, TATER_BLE_EMIT_MAX_MS);
    int rssi_delta = abs((int)rssi - (int)entry->last_rssi);
    if (!emit && rssi_delta >= TATER_BLE_RSSI_DELTA_DB) {
        emit = elapsed_at_least(now_ms, entry->last_emit_ms, TATER_BLE_EMIT_MIN_MS);
    }

    entry->last_seen_ms = now_ms;
    if (emit) {
        entry->last_emit_ms = now_ms;
        entry->last_rssi = rssi;
    }
    return emit;
}

#if CONFIG_BT_ENABLED && CONFIG_BT_NIMBLE_ENABLED
static void start_scan(void);

static int gap_event(struct ble_gap_event *event, void *arg)
{
    (void)arg;
    if (!event) {
        return 0;
    }

    if (event->type == BLE_GAP_EVENT_DISC_COMPLETE) {
        portENTER_CRITICAL(&s_ble_lock);
        s_scanning = false;
        portEXIT_CRITICAL(&s_ble_lock);
        return 0;
    }
    if (event->type != BLE_GAP_EVENT_DISC || !tater_ble_scanner_requested() || s_paused_for_audio) {
        return 0;
    }

    const struct ble_gap_disc_desc *disc = &event->disc;
    uint32_t now_ms = monotonic_ms();
    size_t data_len = disc->length_data;
    if (!disc->data) {
        data_len = 0;
    }
    if (data_len > TATER_BLE_ADV_DATA_MAX) {
        data_len = TATER_BLE_ADV_DATA_MAX;
    }

    portENTER_CRITICAL(&s_ble_lock);
    s_stats.adverts_seen++;
    bool emit = advert_should_emit(
        disc->addr.val,
        disc->addr.type,
        disc->event_type,
        disc->data,
        data_len,
        disc->rssi,
        now_ms
    );
    if (!emit) {
        s_stats.adverts_filtered++;
        portEXIT_CRITICAL(&s_ble_lock);
        return 0;
    }
    if (s_batch_count >= TATER_BLE_BATCH_MAX) {
        s_stats.adverts_dropped++;
        portEXIT_CRITICAL(&s_ble_lock);
        return 0;
    }

    tater_ble_advert_t *advert = &s_batch[s_batch_count++];
    memset(advert, 0, sizeof(*advert));
    memcpy(advert->address, disc->addr.val, sizeof(advert->address));
    advert->address_type = disc->addr.type;
    advert->rssi = disc->rssi;
    advert->event_type = disc->event_type;
    advert->data_len = (uint8_t)data_len;
    if (data_len > 0 && disc->data) {
        memcpy(advert->data, disc->data, data_len);
    }
    advert->observed_ms = now_ms;
    portEXIT_CRITICAL(&s_ble_lock);
    return 0;
}

static void on_reset(int reason)
{
    portENTER_CRITICAL(&s_ble_lock);
    s_synced = false;
    s_scanning = false;
    s_stats.controller_resets++;
    s_stats.last_error = reason;
    portEXIT_CRITICAL(&s_ble_lock);
    tater_ble_proxy_host_reset();
    ESP_LOGW(TAG, "NimBLE host reset reason=%d", reason);
}

static void on_sync(void)
{
    int rc = ble_hs_util_ensure_addr(0);
    portENTER_CRITICAL(&s_ble_lock);
    s_synced = rc == 0;
    s_stats.last_error = rc;
    portEXIT_CRITICAL(&s_ble_lock);
    if (rc != 0) {
        ESP_LOGE(TAG, "BLE identity address unavailable rc=%d", rc);
        return;
    }
    ESP_LOGI(TAG, "NimBLE observer ready");
}

static void host_task(void *param)
{
    (void)param;
    nimble_port_run();
    xSemaphoreGive(s_host_exited);
    vTaskSuspend(NULL);
}

static esp_err_t start_stack(void)
{
    if (s_initialized) {
        return ESP_OK;
    }
    uint32_t before = (uint32_t)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    esp_err_t err = s_controller_ready && before >= TATER_BLE_HOST_START_MIN
        ? ESP_OK : ESP_ERR_NO_MEM;
    if (err == ESP_OK) err = esp_bt_controller_enable(ESP_BT_MODE_BLE);
    if (err == ESP_OK) {
        err = esp_nimble_init();
        if (err != ESP_OK) esp_bt_controller_disable();
    }
    if (err != ESP_OK) {
        portENTER_CRITICAL(&s_ble_lock);
        /*
         * Controller initialization needs internal DMA-capable memory even
         * when NimBLE host allocations live in PSRAM.  Some satellites run
         * with very little internal heap after audio and Wi-Fi start.  Do not
         * retry every poll in that condition: repeated controller setup can
         * starve the WebSocket task and disconnect the satellite.
         * A later explicit operation can retry the host; an unsafe controller
         * setup is never retried after voice/network workers have started.
         */
        s_requested_enabled = false;
        s_continuous_enabled = false;
        s_stats.last_error = err;
        portEXIT_CRITICAL(&s_ble_lock);
        ESP_LOGE(TAG, "NimBLE init failed: %s", esp_err_to_name(err));
        return err;
    }
    ble_hs_cfg.reset_cb = on_reset;
    ble_hs_cfg.sync_cb = on_sync;
    tater_ble_proxy_host_config();
    while (xSemaphoreTake(s_host_exited, 0) == pdTRUE) {}
    s_host_task = xTaskCreateStaticPinnedToCore(host_task, "nimble_host",
        CONFIG_BT_NIMBLE_HOST_TASK_STACK_SIZE, NULL, configMAX_PRIORITIES - 4,
        s_host_stack, &s_host_task_storage, 0);
    if (!s_host_task) {
        esp_nimble_deinit();
        esp_bt_controller_disable();
        s_requested_enabled = false;
        s_continuous_enabled = false;
        s_stats.last_error = ESP_ERR_NO_MEM;
        return ESP_ERR_NO_MEM;
    }
    s_initialized = true;
    s_stats.last_error = ESP_OK;
    uint32_t after = (uint32_t)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    ESP_LOGI(TAG, "NimBLE started internal_heap_before=%u after=%u delta=%d",
        (unsigned)before,
        (unsigned)after,
        (int)before - (int)after);
    return ESP_OK;
}

static void start_scan(void)
{
    if (!s_synced || !tater_ble_scanner_requested() || s_paused_for_audio || ble_gap_disc_active()) {
        return;
    }
    uint8_t own_addr_type = 0;
    int rc = ble_hs_id_infer_auto(0, &own_addr_type);
    if (rc != 0) {
        portENTER_CRITICAL(&s_ble_lock);
        s_stats.last_error = rc;
        portEXIT_CRITICAL(&s_ble_lock);
        return;
    }

    struct ble_gap_disc_params params = {0};
    params.passive = 1;
    params.filter_duplicates = 0;
    params.itvl = TATER_BLE_SCAN_INTERVAL_UNITS;
    params.window = TATER_BLE_SCAN_WINDOW_UNITS;
    params.filter_policy = 0;
    params.limited = 0;
    rc = ble_gap_disc(own_addr_type, BLE_HS_FOREVER, &params, gap_event, NULL);
    portENTER_CRITICAL(&s_ble_lock);
    s_scanning = rc == 0;
    s_stats.last_error = rc;
    portEXIT_CRITICAL(&s_ble_lock);
    if (rc != 0) {
        ESP_LOGW(TAG, "BLE passive scan start failed rc=%d", rc);
    }
}

static void stop_scan(void)
{
    if (!s_initialized || !ble_gap_disc_active()) {
        portENTER_CRITICAL(&s_ble_lock);
        s_scanning = false;
        portEXIT_CRITICAL(&s_ble_lock);
        return;
    }
    int rc = ble_gap_disc_cancel();
    if (rc != 0 && rc != BLE_HS_EALREADY) {
        portENTER_CRITICAL(&s_ble_lock);
        s_stats.last_error = rc;
        portEXIT_CRITICAL(&s_ble_lock);
        ESP_LOGW(TAG, "BLE passive scan stop failed rc=%d", rc);
    }
}
#endif

bool tater_ble_scanner_supported(void)
{
#if CONFIG_BT_ENABLED && CONFIG_BT_NIMBLE_ENABLED
    return true;
#else
    return false;
#endif
}

void tater_ble_scanner_init(tater_ble_batch_callback_t batch_callback)
{
    bool supported = tater_ble_scanner_supported();
    s_stack_lock = xSemaphoreCreateMutexStatic(&s_stack_lock_storage);
    s_host_exited = xSemaphoreCreateBinaryStatic(&s_host_exited_storage);
    portENTER_CRITICAL(&s_ble_lock);
    s_batch_callback = batch_callback;
    s_last_flush_ms = monotonic_ms();
    memset(&s_stats, 0, sizeof(s_stats));
    s_stats.supported = supported;
    s_requested_enabled = false;
    s_continuous_enabled = false;
    portEXIT_CRITICAL(&s_ble_lock);
    prepare_controller();
}

void tater_ble_scanner_poll(bool audio_busy)
{
    uint32_t now_ms = monotonic_ms();
    if (s_requested_enabled && elapsed_at_least(now_ms, s_scan_started_ms, s_scan_duration_ms)) {
        s_requested_enabled = false;
    }
    bool requested = s_continuous_enabled || s_requested_enabled;
    s_paused_for_audio = requested && (audio_busy || s_connection_hold);

#if CONFIG_BT_ENABLED && CONFIG_BT_NIMBLE_ENABLED
    if (xSemaphoreTake(s_stack_lock, 0) != pdTRUE) return;
    bool want_scan = s_initialized && requested && s_synced && !audio_busy && !s_connection_hold;
    if (want_scan) {
        start_scan();
    } else if (s_scanning || (s_initialized && ble_gap_disc_active())) {
        stop_scan();
    }
    xSemaphoreGive(s_stack_lock);
#endif

    if (audio_busy || !elapsed_at_least(now_ms, s_last_flush_ms, TATER_BLE_BATCH_FLUSH_MS)) {
        return;
    }
    s_last_flush_ms = now_ms;

    tater_ble_advert_t local_batch[TATER_BLE_BATCH_MAX];
    size_t local_count = 0;
    uint32_t batch_id = 0;
    tater_ble_batch_callback_t callback = NULL;
    portENTER_CRITICAL(&s_ble_lock);
    if (s_batch_count > 0) {
        local_count = s_batch_count;
        memcpy(local_batch, s_batch, local_count * sizeof(local_batch[0]));
        s_batch_count = 0;
        batch_id = ++s_batch_id;
        callback = s_batch_callback;
    }
    portEXIT_CRITICAL(&s_ble_lock);

    if (local_count == 0) {
        return;
    }
    bool sent = callback && callback(local_batch, local_count, batch_id);
    portENTER_CRITICAL(&s_ble_lock);
    if (sent) {
        s_stats.adverts_sent += (uint32_t)local_count;
        s_stats.batches_sent++;
    } else {
        s_stats.adverts_dropped += (uint32_t)local_count;
    }
    portEXIT_CRITICAL(&s_ble_lock);
}

void tater_ble_scanner_get_stats(tater_ble_scanner_stats_t *stats)
{
    if (!stats) {
        return;
    }
    portENTER_CRITICAL(&s_ble_lock);
    *stats = s_stats;
    stats->supported = tater_ble_scanner_supported();
    stats->enabled = s_continuous_enabled || s_requested_enabled;
    stats->initialized = s_initialized;
    stats->synced = s_synced;
    stats->scanning = s_scanning;
    stats->paused_for_audio = s_paused_for_audio;
    portEXIT_CRITICAL(&s_ble_lock);
    stats->internal_heap_free = (uint32_t)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    stats->internal_heap_min = (uint32_t)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
}

esp_err_t tater_ble_stack_start(void)
{
#if CONFIG_BT_ENABLED && CONFIG_BT_NIMBLE_ENABLED
    xSemaphoreTake(s_stack_lock, portMAX_DELAY);
    esp_err_t result = start_stack();
    xSemaphoreGive(s_stack_lock);
    return result;
#else
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

esp_err_t tater_ble_stack_stop(void)
{
#if CONFIG_BT_ENABLED && CONFIG_BT_NIMBLE_ENABLED
    xSemaphoreTake(s_stack_lock, portMAX_DELAY);
    if (!s_initialized) { xSemaphoreGive(s_stack_lock); return ESP_OK; }
    s_requested_enabled = false;
    stop_scan();
    if (nimble_port_stop() != 0) { xSemaphoreGive(s_stack_lock); return ESP_FAIL; }
    if (xSemaphoreTake(s_host_exited, pdMS_TO_TICKS(2000)) != pdTRUE) {
        xSemaphoreGive(s_stack_lock);
        return ESP_ERR_TIMEOUT;
    }
    vTaskDelete(s_host_task);
    s_host_task = NULL;
    esp_err_t err = esp_nimble_deinit();
    if (err == ESP_OK) err = esp_bt_controller_disable();
    if (err == ESP_OK) {
        s_initialized = false;
        s_synced = false;
        s_scanning = false;
    }
    xSemaphoreGive(s_stack_lock);
    return err;
#else
    return ESP_OK;
#endif
}

void tater_ble_scanner_discover(uint32_t duration_ms)
{
    portENTER_CRITICAL(&s_ble_lock);
    s_scan_started_ms = monotonic_ms();
    s_scan_duration_ms = duration_ms <= 60000 ? duration_ms : 60000;
    s_requested_enabled = duration_ms > 0;
    if (!duration_ms) s_batch_count = 0;
    portEXIT_CRITICAL(&s_ble_lock);
}

void tater_ble_scanner_hold(bool hold) { s_connection_hold = hold; }
void tater_ble_scanner_set_continuous(bool enabled) { s_continuous_enabled = enabled; }
bool tater_ble_scanner_requested(void) { return s_continuous_enabled || s_requested_enabled; }
