#pragma once

#include <stdbool.h>
#include "esp_err.h"

/* Called after the audio driver has initialized the shared legacy I2C bus. */
esp_err_t tater_s3_box_touch_init(void);
esp_err_t tater_s3_box_touch_read_home(bool *pressed);
const char *tater_s3_box_touch_controller(void);
