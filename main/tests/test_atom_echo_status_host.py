#!/usr/bin/env python3
"""Serialize production Atom heartbeats with the real cJSON and a bounded heap."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

MAIN = Path(__file__).resolve().parents[1]
idf = Path(os.environ.get("IDF_PATH", Path.home() / ".platformio/packages/framework-espidf"))
cjson = idf / "components/json/cJSON"


def extract(file, signature):
    source = (MAIN / file).read_text()
    start = source.index(signature)
    return source[start:source.index("\n}\n", start) + 3]


PRELUDE = r'''
#include "cJSON.h"
#include <cassert>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#define TATER_BOARD_ATOM_ECHO 1
#define TATER_BOARD_SAT1 0
#define MALLOC_CAP_INTERNAL 1
#define MALLOC_CAP_8BIT 2
#define ESP_OK 0
#define ESP_LOGI(...) log_noop(__VA_ARGS__)
template<typename... T> void log_noop(T...) {}
static const char *TAG="test";
static bool s_voice_active, s_voice_start_pending, s_voice_continued_reopen;
static int64_t s_status_deferred_log_us, s_voice_started_us;
static char s_voice_source[24]="push_to_talk";
static int s_current_state;
static unsigned s_audio_tx_dropped;
static unsigned s_audio_tx_high_water=21;
static size_t s_audio_tx_capacity=32;
static bool s_wake_audio_sending;
static size_t s_wake_audio_count;
static unsigned s_wake_verifier_fail_open, s_wake_verifier_rejections;
static std::atomic<unsigned> s_capture_upload_count{1},s_capture_upload_failures{0},s_capture_upload_skipped{0};
static bool s_ready=true, s_runtime_was_enabled=true, s_atom_boundary_validated=true;
static int16_t *s_capture_ring=nullptr;
static char s_active_wake_word[32]="hey_tater", s_last_error[96]="";
static unsigned s_inference_count=1000, s_detection_count=1;
static char s_active_model_source[16]="url", s_active_model_url[256]="https://example.test/hey_tater.wake-bundle.json";
static unsigned s_custom_cache_hits, s_custom_download_failures;
static bool s_custom_download_running;
static unsigned s_boundary_estimates=1, s_boundary_failures;
static float s_last_boundary_score=0.859f;
struct tater_live_settings_t { char activation_mode[16]="both"; bool muted=false; } settings;
static const tater_live_settings_t *tater_live_settings_get() { return &settings; }
static int64_t esp_timer_get_time() { return 10000000; }
static const char *state_name(int) { return "idle"; }
static unsigned esp_get_free_heap_size() { return 18000; }
static unsigned heap_caps_get_free_size(int) { return 18000; }
static unsigned heap_caps_get_minimum_free_size(int) { return 9000; }
static bool websocket_ready() { return true; }
static unsigned audio_tx_queue_depth() { return 0; }
struct wifi_ap_record_t { int rssi; };
static int esp_wifi_sta_get_ap_info(wifi_ap_record_t *ap) { ap->rssi=-60; return ESP_OK; }
static cJSON *new_envelope(const char *type) {
    cJSON *root=cJSON_CreateObject();
    cJSON_AddNumberToObject(root,"v",1);
    cJSON_AddStringToObject(root,"type",type);
    cJSON_AddStringToObject(root,"id","status-test");
    cJSON_AddNumberToObject(root,"ts",10);
    cJSON_AddItemToObject(root,"payload",cJSON_CreateObject());
    return root;
}
static size_t live_bytes, peak_bytes, sends;
union Header { size_t size; max_align_t alignment; };
static void *bounded_malloc(size_t size) {
    if (live_bytes+size>8192) return nullptr;
    Header *h=static_cast<Header*>(std::malloc(sizeof(Header)+size));
    assert(h); h->size=size; live_bytes+=size;
    if (live_bytes>peak_bytes) peak_bytes=live_bytes;
    return h+1;
}
static void bounded_free(void *p) {
    if (!p) return;
    Header *h=static_cast<Header*>(p)-1;
    live_bytes-=h->size; std::free(h);
}
static int send_json(cJSON *root) {
    char *wire=cJSON_PrintUnformatted(root);
    assert(wire && std::strlen(wire)<1024);
    cJSON_Delete(root);
    cJSON *parsed=cJSON_Parse(wire);
    assert(parsed);
    cJSON *payload=cJSON_GetObjectItem(parsed,"payload");
    cJSON *wake=cJSON_GetObjectItem(payload,"wake_engine");
    assert(cJSON_IsTrue(cJSON_GetObjectItem(wake,"ready")));
    assert(cJSON_IsTrue(cJSON_GetObjectItem(wake,"runtime_enabled")));
    assert(cJSON_IsTrue(cJSON_GetObjectItem(cJSON_GetObjectItem(wake,"boundary"),"ready")));
    assert(cJSON_GetObjectItem(payload,"wifi_rssi")->valueint==-60);
    assert(cJSON_GetObjectItem(payload,"audio_tx_high_water")->valueint==21);
    assert(cJSON_GetObjectItem(payload,"audio_tx_capacity")->valueint==32);
    cJSON_Delete(parsed); cJSON_free(wire); ++sends;
    return 1;
}
'''
TESTS = r'''
int main() {
    cJSON_Hooks hooks={bounded_malloc,bounded_free}; cJSON_InitHooks(&hooks);
    for (unsigned i=0;i<100;i++) { tater_protocol_send_status("idle"); assert(live_bytes==0); }
    assert(sends==100 && peak_bytes<8192);
    s_voice_active=true; tater_protocol_send_status("listening");
    assert(sends==100 && live_bytes==0);
    std::printf("Atom status: 100 complete heartbeats, peak JSON heap %zu bytes, voice deferral passed\n",peak_bytes);
}
'''
with tempfile.TemporaryDirectory(prefix="tater-atom-status-") as directory:
    root = Path(directory)
    file = root / "test.cpp"
    file.write_text(PRELUDE + extract("wake_engine.cc", 'extern "C" void tater_wake_engine_add_status(')
                    + extract("tater_protocol.c", "void tater_protocol_send_status(") + TESTS)
    obj, binary = root / "cjson.o", root / "test"
    subprocess.run([shutil.which("cc") or "cc", "-I", str(cjson), "-c", str(cjson / "cJSON.c"),
                    "-o", str(obj)], check=True)
    subprocess.run([shutil.which("c++") or "c++", "-std=c++17", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined", "-I", str(cjson), str(file), str(obj),
                    "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
