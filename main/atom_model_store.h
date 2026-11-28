#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The Atom's 384 KB cache stores models in flash, never in malloc buffers. */
#define TATER_ATOM_MODEL_SLOT_BYTES 0x2f000
esp_err_t tater_atom_model_store_begin(void);
esp_err_t tater_atom_model_store_download(unsigned slot, const char *url,
    size_t expected_size, const char *expected_sha256, size_t *written);
esp_err_t tater_atom_model_store_map(size_t wake_bytes, size_t boundary_bytes,
    uint8_t **wake, uint8_t **boundary);
bool tater_atom_model_store_read(void *metadata, size_t metadata_size);
bool tater_atom_model_store_commit(const void *metadata, size_t metadata_size,
    size_t wake_bytes, size_t boundary_bytes);

#ifdef __cplusplus
}
#endif
