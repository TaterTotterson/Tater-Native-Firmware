#!/usr/bin/env python3
"""Exercise Atom activation, NVS reloads, and unsupported server settings."""
from pathlib import Path
import os
import shutil
import subprocess
import tempfile

MAIN = Path(__file__).resolve().parents[1]
IDF = Path(os.environ.get("IDF_PATH", Path.home() / ".platformio/packages/framework-espidf"))
JSON = IDF / "components/json/cJSON"
STUBS = {
    "driver/gpio.h": "#pragma once\n",
    "sdkconfig.h": "#pragma once\n",
    "esp_err.h": """#pragma once
#include <assert.h>
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_ERROR_CHECK_WITHOUT_ABORT(err) assert((err) == ESP_OK)
""",
    "esp_log.h": "#pragma once\n#define ESP_LOGI(...) ((void)0)\n#define ESP_LOGW(...) ((void)0)\n",
    "esp_timer.h": "#pragma once\n#include <stdint.h>\nint64_t esp_timer_get_time(void);\n",
    "nvs.h": """#pragma once
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
typedef int nvs_handle_t;
#define NVS_READONLY 0
#define NVS_READWRITE 1
int nvs_open(const char *, int, nvs_handle_t *);
void nvs_close(nvs_handle_t);
int nvs_get_str(nvs_handle_t, const char *, char *, size_t *);
int nvs_set_str(nvs_handle_t, const char *, const char *);
int nvs_get_u8(nvs_handle_t, const char *, uint8_t *);
int nvs_set_u8(nvs_handle_t, const char *, uint8_t);
int nvs_commit(nvs_handle_t);
""",
}
HARNESS = r'''
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "native_settings.h"
#include "nvs.h"
static char saved_mode[16];
static uint8_t saved_boundary = 1;
static unsigned commits;
int64_t esp_timer_get_time(void) { return 1000000; }
static bool continuous;
bool tater_ble_proxy_set_continuous(bool enabled) { continuous = enabled; return true; }
void tater_leds_set_brightness(uint8_t value) { (void)value; }
void tater_sendspin_set_volume(uint8_t value) { (void)value; }
bool tater_sendspin_set_output_channel_mode(const char *value) { (void)value; return false; }
const char *tater_sendspin_output_channel_mode(void) { return "mono"; }
int nvs_open(const char *name, int mode, nvs_handle_t *h) { assert(!strcmp(name,"atom_voice")); (void)mode; *h=1; return 0; }
void nvs_close(nvs_handle_t h) { (void)h; }
int nvs_get_str(nvs_handle_t h, const char *key, char *out, size_t *size) {
    (void)h; assert(!strcmp(key,"activation"));
    if (!saved_mode[0]) return 1;
    assert(*size > strlen(saved_mode)); strcpy(out,saved_mode); return 0;
}
int nvs_set_str(nvs_handle_t h,const char *key,const char *value) { (void)h; assert(!strcmp(key,"activation")); strcpy(saved_mode,value); return 0; }
int nvs_get_u8(nvs_handle_t h,const char *key,uint8_t *value) { (void)h; assert(!strcmp(key,"boundary")); if(!saved_mode[0]) return 1; *value=saved_boundary; return 0; }
int nvs_set_u8(nvs_handle_t h,const char *key,uint8_t value) { (void)h; assert(!strcmp(key,"boundary")); saved_boundary=value; return 0; }
int nvs_commit(nvs_handle_t h) { (void)h; ++commits; return 0; }
static void apply(const char *json) {
    cJSON *settings=cJSON_Parse(json); assert(settings);
    assert(tater_live_settings_apply_json(settings)); cJSON_Delete(settings);
}
int main(void) {
    tater_live_settings_init_defaults();
    assert(tater_live_settings_wake_enabled() && tater_live_settings_push_to_talk_enabled());
    apply("{\"activation_mode\":\"push_to_talk\",\"wake_boundary_enabled\":false}");
    assert(!tater_live_settings_wake_enabled() && tater_live_settings_push_to_talk_enabled());
    assert(commits==1);
    tater_live_settings_init_defaults();
    assert(!tater_live_settings_wake_enabled());
    apply("{\"activation_mode\":\"invalid\"}"); assert(commits==1);
    apply("{\"activation_mode\":\"wake_word\",\"wake_boundary_enabled\":true}");
    assert(tater_live_settings_wake_enabled() && !tater_live_settings_push_to_talk_enabled());
    apply("{\"activation_mode\":\"both\",\"barge_in_enabled\":true,\"aec_enabled\":true,\"capture_wake_audio\":true,\"capture_close_misses\":true,\"wake_word\":\"custom\",\"wake_word_url\":\"https://example.test/model.json\"}");
    const tater_live_settings_t *s=tater_live_settings_get();
    assert(!s->barge_in_enabled && !s->aec_enabled && !s->capture_wake_audio && !s->capture_close_misses);
    assert(!strcmp(s->wake_word,"custom") && !strcmp(s->wake_word_url,"https://example.test/model.json"));
    apply("{\"wake_audio_streaming\":true,\"capture_wake_audio\":true,\"capture_close_misses\":true,\"wake_verifier_mode\":\"enforce\",\"wake_verifier_window_ms\":2000}");
    assert(s->wake_audio_streaming && s->capture_wake_audio && s->capture_close_misses);
    assert(!strcmp(s->wake_verifier_mode,"enforce") && s->wake_verifier_window_ms==1500);
    apply("{\"wake_verifier_window_ms\":500}"); assert(s->wake_verifier_window_ms==1500);
    apply("{\"wake_verifier_window_ms\":1000}"); assert(s->wake_verifier_window_ms==1500);
    tater_live_settings_reset_wake_audio_streaming();
    assert(!s->wake_audio_streaming && !s->capture_wake_audio && !s->capture_close_misses && !strcmp(s->wake_verifier_mode,"off"));
    tater_live_settings_init_defaults();
    assert(tater_live_settings_wake_enabled() && tater_live_settings_push_to_talk_enabled());
    cJSON *status=cJSON_CreateObject(); tater_live_settings_add_status(status);
    cJSON *settings=cJSON_GetObjectItem(status,"live_settings");
    assert(!strcmp(cJSON_GetObjectItem(settings,"activation_mode")->valuestring,"both"));
    assert(!cJSON_GetObjectItem(settings,"wake_boundary_enabled"));
    cJSON_Delete(status);
    puts("Atom Echo activation persistence, ignored legacy boundary overrides, and capability constraints passed");
}
'''

with tempfile.TemporaryDirectory(prefix="tater-atom-settings-") as directory:
    root = Path(directory)
    for name, contents in STUBS.items():
        file = root / name
        file.parent.mkdir(parents=True, exist_ok=True)
        file.write_text(contents)
    source = root / "test.c"
    source.write_text(HARNESS)
    binary = root / "test"
    subprocess.run([shutil.which("cc") or "cc", "-std=c11", "-Wno-deprecated-declarations", "-fsanitize=address,undefined",
                    "-DTATER_BOARD_ATOM_ECHO=1", "-DTATER_BOARD_VOICE_PE=0",
                    "-I", str(root), "-I", str(MAIN), "-I", str(JSON),
                    str(source), str(MAIN / "native_settings.c"),
                    str(MAIN / "wake_model_policy.c"), str(JSON / "cJSON.c"), "-lm", "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)

# The same production parser must preserve larger-board settings and remain on
# the legacy transport until version 2 is explicitly negotiated.
NATIVE_TEST = r'''
int main(void) {
    tater_live_settings_init_defaults();
    const tater_live_settings_t *s=tater_live_settings_get();
    assert(!s->ble_continuous_scan && !continuous);
    apply("{\"ble_continuous_scan\":true}"); assert(s->ble_continuous_scan && continuous);
    apply("{\"volume_percent\":42}"); assert(s->ble_continuous_scan && continuous);
    apply("{\"ble_continuous_scan\":false}"); assert(!s->ble_continuous_scan && !continuous);
    cJSON *bad=cJSON_Parse("{\"ble_continuous_scan\":\"true\"}");
    assert(!tater_live_settings_apply_json(bad)); cJSON_Delete(bad);
    assert(!s->wake_audio_streaming && !s->wake_audio_streaming_version);
    apply("{\"capture_wake_audio\":true,\"capture_close_misses\":true,\"wake_verifier_mode\":\"enforce\",\"wake_verifier_window_ms\":2000,\"aec_enabled\":true,\"barge_in_enabled\":true}");
    assert(s->capture_wake_audio && s->capture_close_misses && s->aec_enabled && s->barge_in_enabled);
    assert(s->wake_verifier_window_ms==2000 && !strcmp(s->wake_verifier_mode,"enforce"));
    apply("{\"wake_audio_streaming\":true}");assert(!s->wake_audio_streaming_version);
    apply("{\"wake_audio_streaming_version\":2}");assert(s->wake_audio_streaming && s->wake_audio_streaming_version==2);
    apply("{\"wake_verifier_window_ms\":500}");assert(s->wake_verifier_window_ms==500);
    apply("{\"wake_verifier_window_ms\":1000}");assert(s->wake_verifier_window_ms==1000);
    tater_live_settings_reset_wake_audio_streaming();
    assert(!s->wake_audio_streaming && !s->wake_audio_streaming_version);
    assert(s->capture_wake_audio && s->capture_close_misses && s->aec_enabled && s->barge_in_enabled);
    assert(!strcmp(s->wake_verifier_mode,"enforce") && s->wake_verifier_window_ms==1000);
    apply("{\"wake_audio_streaming\":true,\"wake_audio_streaming_version\":2}");
    apply("{\"wake_audio_streaming\":false}");assert(!s->wake_audio_streaming_version);
    puts("Native stream negotiation: explicit v2, unchanged STT windows/audio features, and legacy reconnect fallback passed");
}
'''
with tempfile.TemporaryDirectory(prefix="tater-native-settings-") as directory:
    root=Path(directory)
    for name, contents in STUBS.items():
        file=root/name;file.parent.mkdir(parents=True,exist_ok=True);file.write_text(contents)
    source=root/"test.c";source.write_text(HARNESS[:HARNESS.index("int main(void)")]+NATIVE_TEST)
    binary=root/"test"
    subprocess.run([shutil.which("cc") or "cc","-std=c11","-Wno-deprecated-declarations","-fsanitize=address,undefined",
        "-DTATER_BOARD_ATOM_ECHO=0","-DTATER_BOARD_VOICE_PE=1","-I",str(root),"-I",str(MAIN),"-I",str(JSON),
        str(source),str(MAIN/"native_settings.c"),str(MAIN/"wake_model_policy.c"),str(JSON/"cJSON.c"),"-lm","-o",str(binary)],check=True)
    subprocess.run([str(binary)],check=True)
