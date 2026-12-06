#include "assets.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "esp_spiffs.h"
#include "mbedtls/sha256.h"

#include "profile.h"
#include "verifier_api.h"

extern "C" {
#include "cache_storage.h"
#include "ota_update.h"
}

namespace tater_room_verifier {
namespace {

constexpr char kTag[] = "room_verifier";
constexpr char kCachePath[] = "/spiffs/room_verifier.bin";
constexpr char kTemporaryPath[] = "/spiffs/room_verifier.tmp";
constexpr size_t kAssetBytes = kAcousticModelBytes + tater_verifier::kAdaptationBlobBytes;
constexpr char kAcousticUrl[] = "https://raw.githubusercontent.com/TaterTotterson/"
    "microWakeWord-Trainer-AppleSilicon/b04ed60b7860e4554b9b705bf5f73ec832e7648e/room_verifier_assets/acoustic.tflite";
constexpr char kAdapterUrl[] = "https://raw.githubusercontent.com/TaterTotterson/"
    "microWakeWord-Trainer-AppleSilicon/b04ed60b7860e4554b9b705bf5f73ec832e7648e/room_verifier_assets/adapter.bin";

bool verified(const uint8_t *data)
{
    uint8_t digest[32];
    if (mbedtls_sha256(data, kAssetBytes, digest, 0) != 0) return false;
    constexpr char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < sizeof(digest); ++i) {
        if (tater_verifier::kAcousticSha256[2*i] != hex[digest[i] >> 4]
            || tater_verifier::kAcousticSha256[2*i + 1] != hex[digest[i] & 15]) {
            return false;
        }
    }
    return true;
}

struct Download {
    uint8_t *target;
    size_t expected;
    size_t received;
    bool rejected;
};

esp_err_t receive(esp_http_client_event_t *event)
{
    auto &download = *static_cast<Download *>(event->user_data);
    if (tater_ota_is_running()) {
        download.rejected = true;
        return ESP_ERR_INVALID_STATE;
    }
    if (event->event_id == HTTP_EVENT_ON_DATA && esp_http_client_get_status_code(event->client) == 200) {
        size_t size = event->data_len;
        if (size > download.expected - download.received) {
            download.rejected = true;
            return ESP_ERR_INVALID_SIZE;
        }
        std::memcpy(download.target + download.received, event->data, size);
        download.received += size;
    }
    return ESP_OK;
}

bool fetch(const char *url, uint8_t *target, size_t size)
{
    Download download{target, size, 0, false};
    esp_http_client_config_t config{};
    config.url = url;
    config.timeout_ms = 12000;
    config.buffer_size = 4096;
    config.crt_bundle_attach = esp_crt_bundle_attach;
    config.event_handler = receive;
    config.user_data = &download;
    config.max_redirection_count = 4;
    auto client = esp_http_client_init(&config);
    if (!client) return false;
    bool ok = esp_http_client_perform(client) == ESP_OK && esp_http_client_get_status_code(client) == 200
        && !download.rejected && download.received == size && !tater_ota_is_running();
    esp_http_client_cleanup(client);
    return ok;
}

void save_cache(const uint8_t *buffer)
{
    // Keep SPIFFS headroom for the detector and its boundary. The asset is also
    // usable in RAM when space is occupied by custom models or sounds.
    size_t total = 0;
    size_t used = 0;
    if (!tater_cache_ready() || tater_ota_is_running()
        || esp_spiffs_info("storage", &total, &used) != ESP_OK
        || total * 3 / 4 < used + kAssetBytes + 128 * 1024) return;
    std::remove(kTemporaryPath);
    FILE *file = std::fopen(kTemporaryPath, "wb");
    if (!file) return;
    size_t written = 0;
    while (written < kAssetBytes && !tater_ota_is_running()) {
        size_t chunk = std::min(kAssetBytes - written, size_t{4096});
        if (std::fwrite(buffer + written, 1, chunk, file) != chunk) break;
        written += chunk;
    }
    bool closed = std::fclose(file) == 0;
    if (closed && written == kAssetBytes) {
        std::remove(kCachePath);
        (void)std::rename(kTemporaryPath, kCachePath);
    }
    std::remove(kTemporaryPath);
}

}  // namespace

const uint8_t *map_test_assets()
{
    const esp_partition_t *partition = esp_partition_find_first(
        ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_ANY, "room_verifier");
    if (!partition || partition->size < kAssetBytes) return nullptr;
    esp_partition_mmap_handle_t handle;
    const void *mapped = nullptr;
    if (esp_partition_mmap(partition, 0, kAssetBytes, ESP_PARTITION_MMAP_DATA, &mapped, &handle) != ESP_OK) {
        return nullptr;
    }
    const auto *data = static_cast<const uint8_t *>(mapped);
    if (verified(data)) return data;
    esp_partition_munmap(handle);
    ESP_LOGW(kTag, "test acoustic asset checksum mismatch");
    return nullptr;
}

const uint8_t *load_cached_assets(uint8_t *buffer)
{
    if (!tater_cache_ready()) return nullptr;
    FILE *file = std::fopen(kCachePath, "rb");
    if (!file) return nullptr;
    bool complete = std::fread(buffer, 1, kAssetBytes, file) == kAssetBytes && std::fgetc(file) == EOF;
    std::fclose(file);
    if (complete && verified(buffer)) return buffer;
    (void)evict_cached_assets();
    return nullptr;
}

bool download_assets(uint8_t *buffer)
{
    if (!fetch(kAcousticUrl, buffer, kAcousticModelBytes)
        || !fetch(kAdapterUrl, buffer + kAcousticModelBytes, tater_verifier::kAdaptationBlobBytes)
        || !verified(buffer)) {
        ESP_LOGW(kTag, "shared acoustic assets unavailable or failed verification");
        return false;
    }
    save_cache(buffer);
    return true;
}

bool evict_cached_assets()
{
    return std::remove(kCachePath) == 0;
}

}  // namespace tater_room_verifier
