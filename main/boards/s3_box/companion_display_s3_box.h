#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cJSON.h"
#include "esp_err.h"
#include "companion_display_protocol.h"

typedef esp_err_t (*tater_companion_notice_callback_t)(
    const tater_companion_notice_t *notice,
    const uint8_t *image,
    size_t image_size,
    bool *image_shown
);

esp_err_t tater_s3_box_companion_start(tater_companion_notice_callback_t callback);
void tater_s3_box_companion_append_status(cJSON *status);
