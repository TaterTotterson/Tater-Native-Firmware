"""Exercise the real Home controller reader and shared button task."""
import os
from pathlib import Path
import re
import subprocess
import tempfile

MAIN = Path(__file__).resolve().parents[1]
with tempfile.TemporaryDirectory(prefix="tater-s3-home-") as directory:
    root = Path(directory)
    common = r'''
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#define TATER_BOARD_S3_BOX 1
#define TATER_BOARD_VOICE_PE 0
#define TATER_BOARD_SAT1 0
#define TATER_BOARD_RESPEAKER_XVF3800 0
#define TATER_BOARD_ATOM_ECHO 0
#define TATER_HAS_CENTER_BUTTON 0
#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_ERR_NO_MEM 0x101
#define ESP_ERR_INVALID_ARG 0x102
#define ESP_ERR_INVALID_STATE 0x103
#define ESP_ERR_INVALID_SIZE 0x104
#define ESP_ERR_NOT_FOUND 0x105
#define ESP_ERR_INVALID_RESPONSE 0x108
#define ESP_ERR_TIMEOUT 0x107
#define I2C_NUM_0 0
#define pdMS_TO_TICKS(x) (x)
typedef int esp_err_t;
typedef void *i2c_cmd_handle_t;
i2c_cmd_handle_t i2c_cmd_link_create(void);
void i2c_cmd_link_delete(i2c_cmd_handle_t);
esp_err_t i2c_master_start(i2c_cmd_handle_t);
esp_err_t i2c_master_write_byte(i2c_cmd_handle_t, uint8_t, bool);
esp_err_t i2c_master_stop(i2c_cmd_handle_t);
esp_err_t i2c_master_cmd_begin(int, i2c_cmd_handle_t, unsigned);
esp_err_t i2c_master_write_read_device(int,uint8_t,const uint8_t *,size_t,uint8_t *,size_t,unsigned);
esp_err_t i2c_master_read_from_device(int,uint8_t,uint8_t *,size_t,unsigned);
esp_err_t i2c_master_write_to_device(int,uint8_t,const uint8_t *,size_t,unsigned);
'''
    (root / "fake.h").write_text(common)
    for name in ("board.h", "esp_err.h", "driver/i2c.h", "freertos/FreeRTOS.h"):
        p = root / name
        p.parent.mkdir(exist_ok=True, parents=True)
        p.write_text('#include "fake.h"\n')
    flags = [os.environ.get("CC", "cc"), "-std=c11", "-Wall", "-Wextra", "-Werror",
             "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-I", str(root),
             "-I", str(MAIN / "boards/s3_box")]
    target = root / "touch"
    subprocess.run(flags + [str(MAIN / "boards/s3_box/touch_s3_box.c"),
                           str(MAIN / "tests/test_s3_box_touch_host.c"), "-o", str(target)], check=True)
    subprocess.run([str(target)], check=True)

    button = (MAIN / "boards/voice_pe/button_voice_pe.c").read_text()
    button = re.sub(r'^#include[^\n]*\n', '', button, flags=re.M)
    (root / "button_under_test.c").write_text(button)
    target = root / "button"
    subprocess.run(flags + ["-Wno-unused-parameter", str(MAIN / "tests/test_s3_box_home_button_host.c"),
                           "-o", str(target)], check=True)
    subprocess.run([str(target)], check=True)
