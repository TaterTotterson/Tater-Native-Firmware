#include "ota_update.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "board.h"
#include "esp_attr.h"
#include "esp_check.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "ota_family.h"
#include "tater_protocol.h"
#include "wake_engine.h"

static const char *TAG = "tater_ota";
static volatile bool s_running;

#define OTA_HTTP_BUFFER_SIZE 1024
#define OTA_READ_BUFFER_SIZE 1024
#define OTA_TASK_STACK_SIZE 6144
#define OTA_BACKGROUND_DOWNLOAD_DRAIN_TIMEOUT_MS 25000

static const char s_ota_family_marker[] =
    TATER_OTA_FAMILY_MARKER_PREFIX TATER_OTA_FAMILY TATER_OTA_FAMILY_MARKER_SUFFIX;

typedef struct {
    tater_ota_failure_callback_t failure_callback;
    char url[];
} ota_task_context_t;

/*
 * Audio, wake-word, and display workloads can leave plenty of PSRAM available
 * while fragmenting nearly all remaining internal RAM. OTA flash writes
 * require an internal-RAM task stack, so reserve the small amount OTA needs
 * at link time for every native ESP32-S3 target rather than trying to allocate
 * it from a fragmented heap when an update begins.
 */
static DRAM_ATTR StackType_t s_ota_task_stack[OTA_TASK_STACK_SIZE];
static DRAM_ATTR StaticTask_t s_ota_task_buffer;
static DRAM_ATTR uint8_t s_ota_read_buffer[OTA_READ_BUFFER_SIZE];
static TaskHandle_t s_ota_task_handle;
static ota_task_context_t *s_ota_pending_context;

static void ota_send_logf(const char *level, const char *fmt, ...)
{
    char msg[192];
    va_list args;
    va_start(args, fmt);
    vsnprintf(msg, sizeof(msg), fmt, args);
    va_end(args);
    tater_protocol_send_log(level, msg);
}

static void ota_log_heap(const char *stage)
{
    ota_send_logf(
        "debug",
        "OTA %s heap free=%u internal=%u largest_internal=%u",
        stage ? stage : "stage",
        (unsigned)esp_get_free_heap_size(),
        (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
        (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)
    );
}

static esp_err_t ota_start_failed(const char *stage, esp_err_t err)
{
    char message[192];
    snprintf(
        message,
        sizeof(message),
        "OTA could not start during %s: %s internal=%u largest_internal=%u psram=%u",
        stage ? stage : "startup",
        esp_err_to_name(err),
        (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
        (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
        (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM)
    );
    ESP_LOGE(TAG, "%s", message);
    tater_protocol_send_log("error", message);
    tater_protocol_send_ota_status("error", 0, message);
    return err;
}

static ota_task_context_t *ota_task_context_create(
    const char *url,
    tater_ota_failure_callback_t failure_callback
)
{
    size_t url_size = strlen(url) + 1;
    size_t allocation_size = sizeof(ota_task_context_t) + url_size;
    ota_task_context_t *context = heap_caps_malloc(
        allocation_size,
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT
    );
    if (!context) {
        context = heap_caps_malloc(allocation_size, MALLOC_CAP_8BIT);
    }
    if (!context) {
        return NULL;
    }
    context->failure_callback = failure_callback;
    memcpy(context->url, url, url_size);
    return context;
}

static void ota_run(ota_task_context_t *context)
{
    char *url = context->url;
    tater_ota_failure_callback_t failure_callback = context->failure_callback;
    esp_ota_handle_t ota = 0;
    esp_http_client_handle_t client = NULL;
    const esp_partition_t *partition = NULL;
    uint8_t *buf = NULL;
    int last_progress = -1;
    const char *stage = "starting";
    esp_err_t err = ESP_OK;
    tater_ota_family_scan_t family_scan;
    tater_ota_family_scan_init(&family_scan);

    s_running = true;
#if TATER_BOARD_ATOM_ECHO
    // The original ESP32 cannot hold inference and HTTP/flash work at once.
    // Stop inference before allocating the client or serializing diagnostics.
    if (!tater_wake_engine_prepare_playback()) {
        err = ESP_ERR_TIMEOUT;
        stage = "wake inference drain";
        goto done;
    }
#endif
    tater_protocol_send_ota_status("starting", 0, "OTA starting");
    tater_protocol_send_log("info", "OTA download starting");
    ota_log_heap("starting");

    if (tater_wake_engine_background_download_active()) {
        stage = "background download drain";
        tater_protocol_send_log("info", "OTA waiting for wake downloads to stop");
        int waited_ms = 0;
        while (tater_wake_engine_background_download_active()
                && waited_ms < OTA_BACKGROUND_DOWNLOAD_DRAIN_TIMEOUT_MS) {
            vTaskDelay(pdMS_TO_TICKS(20));
            waited_ms += 20;
        }
        if (tater_wake_engine_background_download_active()) {
            err = ESP_ERR_TIMEOUT;
            goto done;
        }
        tater_protocol_send_log("info", "OTA wake downloads stopped");
    }

    esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = 20000,
        .buffer_size = OTA_HTTP_BUFFER_SIZE,
    };
    if (strncmp(url, "https://", 8) == 0) {
        cfg.crt_bundle_attach = esp_crt_bundle_attach;
    }
    stage = "http client init";
    client = esp_http_client_init(&cfg);
    if (!client) {
        err = ESP_ERR_NO_MEM;
        goto done;
    }

    stage = "http open";
    err = esp_http_client_open(client, 0);
    if (err != ESP_OK) {
        goto done;
    }

    stage = "http headers";
    int64_t content_len = esp_http_client_fetch_headers(client);
    int status_code = esp_http_client_get_status_code(client);
    if (status_code < 200 || status_code >= 300) {
        ota_send_logf("error", "OTA HTTP status %d", status_code);
        err = ESP_FAIL;
        stage = "http status";
        goto done;
    }

    stage = "partition select";
    partition = esp_ota_get_next_update_partition(NULL);
    if (!partition) {
        err = ESP_ERR_NOT_FOUND;
        goto done;
    }
    if (content_len > 0 && content_len > partition->size) {
        ota_send_logf(
            "error",
            "OTA image too large: %lld > %u",
            (long long)content_len,
            (unsigned)partition->size
        );
        err = ESP_ERR_INVALID_SIZE;
        goto done;
    }

    ESP_LOGI(
        TAG,
        "writing %s to partition %s at 0x%lx size=%lld",
        url,
        partition->label,
        (unsigned long)partition->address,
        (long long)content_len
    );
    ota_send_logf("info", "OTA writing to %s", partition->label);
    stage = "ota begin";
    err = esp_ota_begin(partition, content_len > 0 ? content_len : OTA_SIZE_UNKNOWN, &ota);
    if (err != ESP_OK) {
        goto done;
    }

    stage = "read buffer select";
    buf = s_ota_read_buffer;

    int64_t written = 0;
    while (true) {
        stage = "http read";
        int got = esp_http_client_read(client, (char *)buf, OTA_READ_BUFFER_SIZE);
        if (got < 0) {
            err = ESP_FAIL;
            goto done;
        }
        if (got == 0) {
            break;
        }
        tater_ota_family_scan_feed(&family_scan, s_ota_family_marker, buf, (size_t)got);
        stage = "ota write";
        err = esp_ota_write(ota, buf, got);
        if (err != ESP_OK) {
            goto done;
        }
        written += got;
        if (content_len > 0) {
            int progress = (int)((written * 100) / content_len);
            if (progress != last_progress && (progress == 100 || progress % 5 == 0)) {
                last_progress = progress;
                tater_protocol_send_ota_status("writing", progress, "OTA writing");
            }
        }
    }

    if (!tater_ota_family_scan_found(&family_scan)) {
        stage = "OTA family validation";
        ota_send_logf("error", "OTA image is not for %s", TATER_OTA_FAMILY);
        err = ESP_ERR_INVALID_RESPONSE;
        goto done;
    }

    stage = "ota end";
    err = esp_ota_end(ota);
    ota = 0;
    if (err != ESP_OK) {
        goto done;
    }
    stage = "set boot partition";
    err = esp_ota_set_boot_partition(partition);
    if (err != ESP_OK) {
        goto done;
    }

    tater_protocol_send_ota_status("rebooting", 100, "OTA complete; rebooting");
    tater_protocol_send_log("info", "OTA complete; rebooting");
    vTaskDelay(pdMS_TO_TICKS(1000));
    esp_restart();

done:
    if (ota) {
        esp_ota_abort(ota);
    }
    if (client) {
        esp_http_client_cleanup(client);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "OTA failed: %s", esp_err_to_name(err));
        ota_send_logf(
            "error",
            "OTA failed during %s: %s heap=%u internal=%u largest_internal=%u",
            stage,
            esp_err_to_name(err),
            (unsigned)esp_get_free_heap_size(),
            (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
            (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL)
        );
        char status_msg[128];
        snprintf(status_msg, sizeof(status_msg), "OTA failed during %s: %s", stage, esp_err_to_name(err));
        tater_protocol_send_ota_status("error", last_progress > 0 ? last_progress : 0, status_msg);
    }
    free(context);
#if TATER_BOARD_ATOM_ECHO
    tater_wake_engine_finish_playback();
#endif
    s_running = false;
    if (err != ESP_OK && failure_callback) {
        failure_callback(err);
    }
}

static void ota_task(void *arg)
{
    (void)arg;
    while (true) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        ota_task_context_t *context = s_ota_pending_context;
        s_ota_pending_context = NULL;
        if (context) {
            ota_run(context);
        }
    }
}

esp_err_t tater_ota_start_url(const char *url, tater_ota_failure_callback_t failure_callback)
{
    if (s_running) {
        return ota_start_failed("state check", ESP_ERR_INVALID_STATE);
    }
    if (!url || strlen(url) == 0) {
        return ota_start_failed("URL validation", ESP_ERR_INVALID_ARG);
    }
    s_running = true;
    ota_task_context_t *context = ota_task_context_create(url, failure_callback);
    if (!context) {
        s_running = false;
        return ota_start_failed("request allocation", ESP_ERR_NO_MEM);
    }

    /*
     * The OTA task stack must remain in internal RAM. esp_ota_write() and
     * esp_ota_end() temporarily disable the external-memory cache while
     * programming flash, so a PSRAM-backed stack can panic inside the cache
     * freeze path. The request context may use PSRAM, but never the task stack.
     */
    s_ota_pending_context = context;
    if (!s_ota_task_handle) {
        s_ota_task_handle = xTaskCreateStaticPinnedToCore(
            ota_task,
            "tater_ota",
            OTA_TASK_STACK_SIZE,
            NULL,
            7,
            s_ota_task_stack,
            &s_ota_task_buffer,
            1
        );
        if (!s_ota_task_handle) {
            s_ota_pending_context = NULL;
            free(context);
            s_running = false;
            return ota_start_failed("reserved OTA task creation", ESP_ERR_NO_MEM);
        }
    }
    xTaskNotifyGive(s_ota_task_handle);
    return ESP_OK;
}

bool tater_ota_is_running(void)
{
    return s_running;
}
