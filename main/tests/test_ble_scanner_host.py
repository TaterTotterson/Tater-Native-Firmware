#!/usr/bin/env python3
"""Exercise the production BLE scanner with low-memory and radio stubs."""
from pathlib import Path
import shutil
import subprocess
import tempfile

MAIN = Path(__file__).resolve().parents[1]

PLATFORM = r'''
#pragma once
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#define CONFIG_BT_ENABLED 1
#define CONFIG_BT_NIMBLE_ENABLED 1
#define CONFIG_BT_NIMBLE_HOST_TASK_STACK_SIZE 6144
#define MALLOC_CAP_INTERNAL 1
#define MALLOC_CAP_8BIT 2
#define MALLOC_CAP_DMA 4
#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_ERR_NO_MEM 257
#define ESP_ERR_TIMEOUT 258
#define ESP_ERR_NOT_SUPPORTED 259
#define ESP_LOGI(tag, fmt, ...) do { (void)(tag); if (0) printf(fmt, ##__VA_ARGS__); } while (0)
#define ESP_LOGW ESP_LOGI
#define ESP_LOGE ESP_LOGI
#define pdTRUE 1
#define pdPASS 1
#define portMAX_DELAY -1
#define configMAX_PRIORITIES 25
#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(lock) ((void)(lock))
#define portEXIT_CRITICAL(lock) ((void)(lock))
#define pdMS_TO_TICKS(value) (value)
#define BLE_GAP_EVENT_DISC 1
#define BLE_GAP_EVENT_DISC_COMPLETE 2
#define BLE_HS_FOREVER -1
#define BLE_HS_EALREADY 3
typedef int esp_err_t;
typedef int portMUX_TYPE;
typedef int StaticSemaphore_t;
typedef uint8_t StackType_t;
typedef int StaticTask_t;
typedef int esp_bt_controller_config_t;
#define BT_CONTROLLER_INIT_CONFIG_DEFAULT() 0
#define ESP_BT_MODE_BLE 1
typedef StaticSemaphore_t *SemaphoreHandle_t;
typedef void *TaskHandle_t;
struct ble_gap_disc_desc {
    struct { uint8_t val[6]; uint8_t type; } addr;
    uint8_t event_type;
    const uint8_t *data;
    uint8_t length_data;
    int8_t rssi;
};
struct ble_gap_event { int type; struct ble_gap_disc_desc disc; };
struct ble_gap_disc_params { int passive, filter_duplicates, itvl, window, filter_policy, limited; };
static struct { void (*reset_cb)(int); void (*sync_cb)(void); } ble_hs_cfg;
static size_t internal_free = 200 * 1024, largest_limit = SIZE_MAX;
static struct { void *pointer; size_t size; } allocations[64];
static int init_calls, enable_calls, host_error, scan_calls, stop_calls;
static bool radio_enabled;
static bool radio_scanning;
static uint32_t milliseconds;
static void *controller;
static int64_t esp_timer_get_time(void) { return (int64_t)milliseconds * 1000; }
static size_t heap_caps_get_free_size(unsigned caps) { (void)caps; return internal_free; }
static size_t heap_caps_get_largest_free_block(unsigned caps) {
    (void)caps; return internal_free < largest_limit ? internal_free : largest_limit;
}
static size_t heap_caps_get_minimum_free_size(unsigned caps) { return heap_caps_get_free_size(caps); }
static void *heap_caps_malloc(size_t size, unsigned caps) {
    assert(caps & MALLOC_CAP_INTERNAL);
    if (size > internal_free || size > largest_limit) return NULL;
    for (size_t i = 0; i < 64; ++i) if (!allocations[i].pointer) {
        void *result = calloc(1, size); assert(result);
        allocations[i].pointer = result; allocations[i].size = size;
        internal_free -= size; return result;
    }
    abort();
}
static void heap_caps_free(void *pointer) {
    if (!pointer) return;
    for (size_t i = 0; i < 64; ++i) if (allocations[i].pointer == pointer) {
        internal_free += allocations[i].size; allocations[i].pointer = NULL; free(pointer); return;
    }
    abort();
}
static SemaphoreHandle_t xSemaphoreCreateMutexStatic(StaticSemaphore_t *value) { *value = 1; return value; }
static SemaphoreHandle_t xSemaphoreCreateBinaryStatic(StaticSemaphore_t *value) { *value = 0; return value; }
static int xSemaphoreTake(SemaphoreHandle_t semaphore, int timeout) {
    (void)timeout; if (!*semaphore) return 0; --*semaphore; return pdTRUE;
}
static int xSemaphoreGive(SemaphoreHandle_t semaphore) { ++*semaphore; return pdTRUE; }
static TaskHandle_t xTaskCreateStaticPinnedToCore(void (*fn)(void *), const char *name, int bytes,
        void *arg, int priority, StackType_t *stack, StaticTask_t *storage, int core) {
    (void)fn; (void)name; (void)bytes; (void)arg; (void)priority; (void)storage; (void)core;
    return stack;
}
static void vTaskDelete(TaskHandle_t task) { (void)task; }
static void vTaskSuspend(TaskHandle_t task) { (void)task; }
static int ble_hs_util_ensure_addr(int value) { (void)value; return 0; }
static int ble_hs_id_infer_auto(int value, uint8_t *type) { (void)value; *type = 0; return 0; }
static int ble_gap_disc_active(void) { return radio_scanning; }
static int ble_gap_disc(uint8_t type, int duration, struct ble_gap_disc_params *params,
                        int (*callback)(struct ble_gap_event *, void *), void *arg) {
    (void)type; (void)duration; (void)callback; (void)arg;
    assert(params->passive == 1); ++scan_calls; radio_scanning = true; return 0;
}
static int ble_gap_disc_cancel(void) { ++stop_calls; radio_scanning = false; return 0; }
static esp_err_t esp_bt_controller_init(esp_bt_controller_config_t *config) {
    (void)config; ++init_calls;
    controller = heap_caps_malloc(40 * 1024, MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA);
    assert(controller); return ESP_OK;
}
static esp_err_t esp_bt_controller_enable(int mode) {
    (void)mode; assert(controller && !radio_enabled); ++enable_calls; radio_enabled = true; return ESP_OK;
}
static esp_err_t esp_bt_controller_disable(void) { radio_enabled = false; return ESP_OK; }
static esp_err_t esp_nimble_init(void) { return host_error; }
static esp_err_t esp_nimble_deinit(void) { return ESP_OK; }
static void nimble_port_run(void) {}
static const char *esp_err_to_name(int error) { (void)error; return "injected error"; }
void tater_ble_proxy_host_reset(void) {}
void tater_ble_proxy_host_config(void) {}
static int nimble_port_stop(void);
'''

TESTS = r'''
static int nimble_port_stop(void) { xSemaphoreGive(s_host_exited); return 0; }
static unsigned forwarded;
static bool forward(const tater_ble_advert_t *adverts, size_t count, uint32_t batch) {
    assert(adverts && count == 1 && batch > 0); forwarded += (unsigned)count; return true;
}
int main(void) {
    tater_ble_scanner_init(forward);
    assert(!tater_ble_scanner_requested() && init_calls == 1 && !radio_enabled && enable_calls == 0);
    assert(internal_free == 160 * 1024); // Budget reserved, radio stays off.
    internal_free -= 90 * 1024; // Other voice/network workers prefer PSRAM.
    tater_ble_scanner_set_continuous(true);
    assert(tater_ble_stack_start() == ESP_OK && init_calls == 1 && radio_enabled);
    on_sync();
    milliseconds = 1000;
    tater_ble_scanner_poll(false);
    assert(radio_scanning && scan_calls == 1 && !s_requested_enabled);
    uint8_t payload[] = {2, 1, 6};
    struct ble_gap_event advert = {.type = BLE_GAP_EVENT_DISC,
        .disc = {.addr = {.val = {1,2,3,4,5,6}}, .data = payload, .length_data = 3, .rssi = -45}};
    gap_event(&advert, NULL);
    milliseconds += 500; tater_ble_scanner_poll(false);
    assert(forwarded == 1); // Continuous mode forwards without a manual lease.
    tater_ble_scanner_poll(true); assert(!radio_scanning && stop_calls == 1);
    gap_event(&advert, NULL); assert(!s_batch_count);
    milliseconds += 500; tater_ble_scanner_poll(false); assert(radio_scanning);
    tater_ble_scanner_discover(5000);
    milliseconds += 6000; tater_ble_scanner_poll(false);
    assert(radio_scanning && !s_requested_enabled && tater_ble_scanner_requested());
    tater_ble_scanner_discover(0); tater_ble_scanner_poll(false); assert(radio_scanning);
    tater_ble_scanner_set_continuous(false); tater_ble_scanner_poll(false); assert(!radio_scanning);
    assert(tater_ble_stack_stop() == ESP_OK);
    assert(!radio_enabled && s_controller_ready); // Radio off; DMA allocations stay protected.
    internal_free = 21 * 1024;
    tater_ble_scanner_discover(5000);
    assert(tater_ble_stack_start() == ESP_OK && init_calls == 1); // No late controller allocation.
    assert(tater_ble_stack_stop() == ESP_OK && !radio_enabled);
    internal_free = 8 * 1024;
    int enabled_before = enable_calls;
    tater_ble_scanner_set_continuous(true);
    assert(tater_ble_stack_start() == ESP_ERR_NO_MEM && enable_calls == enabled_before);
    assert(!tater_ble_scanner_requested() && !radio_enabled);
    internal_free = 21 * 1024;
    host_error = ESP_FAIL;
    tater_ble_scanner_set_continuous(true);
    assert(tater_ble_stack_start() == ESP_FAIL && !tater_ble_scanner_requested() && !radio_enabled);
    host_error = ESP_OK;
    heap_caps_free(controller); controller = NULL; s_controller_ready = false;
    internal_free = 21 * 1024; largest_limit = 4096;
    assert(prepare_controller() == ESP_ERR_NO_MEM && init_calls == 1);
    tater_ble_scanner_set_continuous(true);
    assert(tater_ble_stack_start() == ESP_ERR_NO_MEM && init_calls == 1);
    assert(!tater_ble_scanner_requested()); // Failure cannot trigger a retry loop.
    internal_free = 96 * 1024; largest_limit = 4096;
    assert(prepare_controller() == ESP_ERR_NO_MEM && init_calls == 1);
    tater_ble_scanner_discover(15000);
    assert(tater_ble_stack_start() == ESP_ERR_NO_MEM && init_calls == 1);
    assert(!tater_ble_scanner_requested());
    puts("PASS: early controller allocation with radio off, late enable, safe failures, continuous adverts, voice pause, discovery expiry");
}
'''

with tempfile.TemporaryDirectory(prefix="tater-ble-scanner-") as directory:
    root = Path(directory)
    (root / "test_platform.h").write_text(PLATFORM)
    headers = (
        "esp_err.h", "esp_bt.h", "esp_heap_caps.h", "esp_log.h", "esp_timer.h",
        "freertos/FreeRTOS.h", "freertos/semphr.h", "freertos/task.h",
        "host/ble_gap.h", "host/ble_hs.h", "host/util/util.h",
        "nimble/nimble_port.h", "nimble/nimble_port_freertos.h", "cJSON.h",
    )
    for name in headers:
        path = root / name; path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text('#include "test_platform.h"\n' + ('typedef struct cJSON cJSON;\n' if name == "cJSON.h" else ''))
    source = root / "scanner_test.c"
    source.write_text((MAIN / "ble_scanner.c").read_text() + TESTS)
    binary = root / "scanner_test"
    subprocess.run([shutil.which("cc") or "cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined", "-I", str(root), "-I", str(MAIN),
                    str(source), "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
