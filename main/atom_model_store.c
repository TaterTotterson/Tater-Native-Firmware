#include "board.h"
#if TATER_BOARD_ATOM_ECHO
#include "atom_model_store.h"
#include <string.h>
#include <strings.h>
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_partition.h"
#include "esp_rom_crc.h"
#include "mbedtls/sha256.h"

#define MODEL_META_BYTES 0x2000
#define MODEL_MAGIC 0x54414d57
typedef struct {
    uint32_t magic, version, metadata_size, metadata_crc, wake_bytes, boundary_bytes;
} model_header_t;

static const esp_partition_t *s_partition;
static esp_partition_mmap_handle_t s_mapping;
static const void *s_mapped;

static const esp_partition_t *partition(void)
{
    if (!s_partition) s_partition = esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
        ESP_PARTITION_SUBTYPE_ANY, "storage");
    return s_partition && s_partition->size >= MODEL_META_BYTES + 2 * TATER_ATOM_MODEL_SLOT_BYTES
        ? s_partition : NULL;
}

esp_err_t tater_atom_model_store_begin(void)
{
    if (!partition()) return ESP_ERR_NOT_FOUND;
    if (s_mapped) {
        esp_partition_munmap(s_mapping);
        s_mapped = NULL;
    }
    // Invalidate before changing either model. A power loss falls back to
    // the embedded pair rather than accepting mismatched cached models.
    return esp_partition_erase_range(s_partition, 0, MODEL_META_BYTES);
}

esp_err_t tater_atom_model_store_download(unsigned slot, const char *url,
    size_t expected_size, const char *expected_sha256, size_t *written)
{
    if (!partition() || slot > 1 || !url || !written
            || expected_size > TATER_ATOM_MODEL_SLOT_BYTES) return ESP_ERR_INVALID_ARG;
    *written = 0;
    esp_http_client_config_t cfg = {
        .url = url, .timeout_ms = 20000, .buffer_size = 1024, .buffer_size_tx = 1024,
        .crt_bundle_attach = strncmp(url, "https://", 8) == 0 ? esp_crt_bundle_attach : NULL,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) return ESP_ERR_NO_MEM;
    esp_err_t err = ESP_FAIL;
    int64_t content_length = -1;
    for (unsigned redirect = 0; redirect < 5; redirect++) {
        err = esp_http_client_open(client, 0);
        if (err != ESP_OK) goto done;
        content_length = esp_http_client_fetch_headers(client);
        int status = esp_http_client_get_status_code(client);
        if (status >= 200 && status < 300) break;
        err = ESP_FAIL;
        if (status < 300 || status >= 400 || esp_http_client_set_redirection(client) != ESP_OK) goto done;
        esp_http_client_close(client);
    }
    if (esp_http_client_get_status_code(client) < 200 || esp_http_client_get_status_code(client) >= 300) goto done;
    if (content_length > TATER_ATOM_MODEL_SLOT_BYTES
            || (expected_size && content_length > 0 && (uint64_t)content_length != expected_size)) {
        err = ESP_ERR_INVALID_SIZE;
        goto done;
    }
    size_t offset = MODEL_META_BYTES + slot * TATER_ATOM_MODEL_SLOT_BYTES;
    err = esp_partition_erase_range(s_partition, offset, TATER_ATOM_MODEL_SLOT_BYTES);
    if (err != ESP_OK) goto done;
    mbedtls_sha256_context sha;
    mbedtls_sha256_init(&sha);
    mbedtls_sha256_starts(&sha, 0);
    uint8_t buffer[1024];
    while (true) {
        int got = esp_http_client_read(client, (char *)buffer, sizeof(buffer));
        if (got < 0) { err = ESP_FAIL; break; }
        if (got == 0) {
            if (!esp_http_client_is_complete_data_received(client)) err = ESP_FAIL;
            break;
        }
        if (*written + got > TATER_ATOM_MODEL_SLOT_BYTES) { err = ESP_ERR_INVALID_SIZE; break; }
        err = esp_partition_write(s_partition, offset + *written, buffer, got);
        if (err != ESP_OK) break;
        mbedtls_sha256_update(&sha, buffer, got);
        *written += got;
    }
    uint8_t digest[32];
    mbedtls_sha256_finish(&sha, digest);
    mbedtls_sha256_free(&sha);
    if (err == ESP_OK && (!*written || (expected_size && *written != expected_size))) err = ESP_ERR_INVALID_SIZE;
    if (err == ESP_OK && expected_sha256 && *expected_sha256) {
        static const char hex[] = "0123456789abcdef";
        char actual[65];
        for (unsigned i = 0; i < 32; i++) { actual[2*i] = hex[digest[i] >> 4]; actual[2*i+1] = hex[digest[i] & 15]; }
        actual[64] = 0;
        if (strcasecmp(actual, expected_sha256) != 0) err = ESP_ERR_INVALID_CRC;
    }
done:
    esp_http_client_cleanup(client);
    return err;
}

esp_err_t tater_atom_model_store_map(size_t wake_bytes, size_t boundary_bytes,
    uint8_t **wake, uint8_t **boundary)
{
    if (!partition() || !wake || !boundary || !wake_bytes || wake_bytes > TATER_ATOM_MODEL_SLOT_BYTES
            || boundary_bytes > TATER_ATOM_MODEL_SLOT_BYTES) return ESP_ERR_INVALID_SIZE;
    if (!s_mapped) {
        esp_err_t err = esp_partition_mmap(s_partition, MODEL_META_BYTES,
            2 * TATER_ATOM_MODEL_SLOT_BYTES, ESP_PARTITION_MMAP_DATA, &s_mapped, &s_mapping);
        if (err != ESP_OK) return err;
    }
    *wake = (uint8_t *)s_mapped;
    *boundary = boundary_bytes ? (uint8_t *)s_mapped + TATER_ATOM_MODEL_SLOT_BYTES : NULL;
    return ESP_OK;
}

bool tater_atom_model_store_read(void *metadata, size_t metadata_size)
{
    model_header_t header;
    return metadata && partition() && metadata_size + sizeof(header) <= MODEL_META_BYTES
        && esp_partition_read(s_partition, 0, &header, sizeof(header)) == ESP_OK
        && header.magic == MODEL_MAGIC && header.version == 1 && header.metadata_size == metadata_size
        && esp_partition_read(s_partition, sizeof(header), metadata, metadata_size) == ESP_OK
        && header.metadata_crc == esp_rom_crc32_le(0, metadata, metadata_size);
}

bool tater_atom_model_store_commit(const void *metadata, size_t metadata_size,
    size_t wake_bytes, size_t boundary_bytes)
{
    if (!metadata || !partition() || metadata_size > MODEL_META_BYTES - sizeof(model_header_t)) return false;
    model_header_t header = {MODEL_MAGIC, 1, metadata_size,
        esp_rom_crc32_le(0, metadata, metadata_size), wake_bytes, boundary_bytes};
    return esp_partition_write(s_partition, sizeof(header), metadata, metadata_size) == ESP_OK
        && esp_partition_write(s_partition, 0, &header, sizeof(header)) == ESP_OK;
}
#endif
