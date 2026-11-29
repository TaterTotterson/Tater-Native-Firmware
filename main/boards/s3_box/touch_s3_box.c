#include "board.h"

#if TATER_BOARD_S3_BOX
#include "touch_s3_box.h"

#include <stddef.h>
#include <stdint.h>
#include "driver/i2c.h"
#include "freertos/FreeRTOS.h"

/* Home-key report formats follow Espressif's TT21100 driver and ESPHome GT911:
 * https://github.com/espressif/esp-bsp/tree/master/components/lcd_touch
 * https://github.com/esphome/esphome/tree/dev/esphome/components/gt911
 * Use the audio driver's existing bus; no additional driver or task is needed. */
#define TOUCH_PORT I2C_NUM_0
#define TOUCH_TIMEOUT pdMS_TO_TICKS(50)
#define GT911_STATUS 0x814e
#define GT911_CONTACTS 0x814f

typedef enum { TOUCH_NONE, TOUCH_GT911, TOUCH_TT21100 } touch_kind_t;
static touch_kind_t s_kind;
static uint8_t s_address;
static bool s_pressed;

static esp_err_t probe(uint8_t address)
{
    i2c_cmd_handle_t cmd = i2c_cmd_link_create();
    if (!cmd) return ESP_ERR_NO_MEM;
    esp_err_t err = i2c_master_start(cmd);
    if (err == ESP_OK) err = i2c_master_write_byte(cmd, address << 1, true);
    if (err == ESP_OK) err = i2c_master_stop(cmd);
    if (err == ESP_OK) err = i2c_master_cmd_begin(TOUCH_PORT, cmd, TOUCH_TIMEOUT);
    i2c_cmd_link_delete(cmd);
    return err;
}

esp_err_t tater_s3_box_touch_init(void)
{
    s_kind = TOUCH_NONE;
    s_pressed = false;
    const uint8_t addresses[] = {0x5d, 0x14, 0x24};
    for (size_t i = 0; i < sizeof(addresses); ++i) {
        if (probe(addresses[i]) == ESP_OK) {
            s_address = addresses[i];
            s_kind = i == 2 ? TOUCH_TT21100 : TOUCH_GT911;
            return ESP_OK;
        }
    }
    return ESP_ERR_NOT_FOUND;
}

const char *tater_s3_box_touch_controller(void)
{
    return s_kind == TOUCH_GT911 ? "GT911" :
        (s_kind == TOUCH_TT21100 ? "TT21100" : "unavailable");
}

static esp_err_t read_register(uint16_t reg, uint8_t *data, size_t size)
{
    const uint8_t command[] = {(uint8_t)(reg >> 8), (uint8_t)reg};
    return i2c_master_write_read_device(TOUCH_PORT, s_address,
        command, sizeof(command), data, size, TOUCH_TIMEOUT);
}

static esp_err_t read_gt911(void)
{
    uint8_t status;
    esp_err_t err = read_register(GT911_STATUS, &status, 1);
    if (err != ESP_OK || !(status & 0x80)) return err;

    const uint8_t contacts = status & 0x0f;
    if (contacts > 5) return ESP_ERR_INVALID_RESPONSE;
    bool pressed = false;
    if (status & 0x10) {
        uint8_t key;
        /* Live key bits follow the eight-byte coordinate records. */
        err = read_register(GT911_CONTACTS + contacts * 8, &key, 1);
        if (err != ESP_OK) return err;
        pressed = (key & 1) != 0;
    }
    /* Coordinate-only reports release Home; touching the LCD cannot key it. */
    const uint8_t clear[] = {0x81, 0x4e, 0};
    err = i2c_master_write_to_device(TOUCH_PORT, s_address,
        clear, sizeof(clear), TOUCH_TIMEOUT);
    if (err == ESP_OK) s_pressed = pressed;
    return err;
}

static esp_err_t read_tt21100(void)
{
    uint8_t length[2];
    esp_err_t err = i2c_master_read_from_device(TOUCH_PORT, s_address,
        length, sizeof(length), TOUCH_TIMEOUT);
    if (err != ESP_OK) return err;
    const size_t size = (size_t)length[0] | ((size_t)length[1] << 8);
    if (!size) return ESP_OK;
    uint8_t packet[256];
    if (size < 2 || size > sizeof(packet)) return ESP_ERR_INVALID_SIZE;
    err = i2c_master_read_from_device(TOUCH_PORT, s_address,
        packet, size, TOUCH_TIMEOUT);
    if (err != ESP_OK) return err;
    if (((size_t)packet[0] | ((size_t)packet[1] << 8)) != size)
        return ESP_ERR_INVALID_RESPONSE;
    if (size == 14 && packet[2] == 3) {
        /* The first 16-bit button signal is the front Home circle. */
        s_pressed = packet[6] != 0 || packet[7] != 0;
    }
    return ESP_OK;
}

esp_err_t tater_s3_box_touch_read_home(bool *pressed)
{
    if (!pressed) return ESP_ERR_INVALID_ARG;
    *pressed = false;
    if (s_kind == TOUCH_NONE) return ESP_ERR_INVALID_STATE;
    esp_err_t err = s_kind == TOUCH_GT911 ? read_gt911() : read_tt21100();
    if (err == ESP_OK) *pressed = s_pressed;
    return err;
}
#endif
