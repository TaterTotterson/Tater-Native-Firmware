#!/usr/bin/env python3
"""Exercise production wake-cache writes and sound recovery with bounded I/O."""
from pathlib import Path
import shutil
import subprocess
import tempfile

MAIN = Path(__file__).resolve().parents[1]
SOURCE = (MAIN / "wake_engine.cc").read_text()


def function(signature):
    start = SOURCE.index(signature)
    opening = SOURCE.index("{", start)
    depth = 1
    cursor = opening + 1
    while depth:
        depth += (SOURCE[cursor] == "{") - (SOURCE[cursor] == "}")
        cursor += 1
    return SOURCE[start:cursor]


PLATFORM = r'''
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>
#define TATER_BOARD_ATOM_ECHO 0
#define ESP_OK 0
#define portMAX_DELAY -1
#define ESP_LOGI(tag, fmt, ...) do { (void)(tag); if (0) std::printf(fmt, ##__VA_ARGS__); } while (0)
#define ESP_LOGW ESP_LOGI
static const char *TAG = "test";
struct cJSON {};
static cJSON *cJSON_CreateObject() { return new cJSON; }
static void cJSON_Delete(cJSON *item) { delete item; }
static void cJSON_AddStringToObject(cJSON *, const char *, const char *) {}
static void cJSON_AddNumberToObject(cJSON *, const char *, double) {}
static void cJSON_AddBoolToObject(cJSON *, const char *, bool) {}
static const char *kWakeModelCacheDataPath, *kWakeBoundaryCacheDataPath, *kWakeModelCacheMetaPath;
static std::string sound_path;
static char s_requested_wake_sound_url[192];
static bool s_wake_sound_download_deferred_for_ota;
static long long s_wake_sound_download_retry_after_us;
static void *s_wake_sound_lock = reinterpret_cast<void *>(1);
static unsigned lock_calls, unlock_calls, download_calls;
static unsigned s_custom_cache_writes, s_custom_cache_failures, format_calls;
static int format_result;
static size_t max_write, write_calls;
static bool fail_next_write;
static std::string requested_download;
static int xSemaphoreTake(void *, int) { ++lock_calls; return 1; }
static int xSemaphoreGive(void *) { ++unlock_calls; return 1; }
static bool tater_cache_ready() { return true; }
static bool tater_ota_is_running() { return false; }
static size_t test_fwrite(const void *data, size_t size, size_t count, FILE *file) {
    assert(size == 1);
    max_write = std::max(max_write, count);
    ++write_calls;
    // A fragmented SPIFFS volume may reject writes above its per-call GC budget.
    if (count > 4096 || fail_next_write) { fail_next_write = false; return 0; }
    return std::fwrite(data, size, count, file);
}
static int tater_cache_format() {
    ++format_calls;
    if (format_result != ESP_OK) return format_result;
    for (auto path : {kWakeModelCacheDataPath, kWakeBoundaryCacheDataPath,
                      kWakeModelCacheMetaPath, sound_path.c_str()}) std::remove(path);
    return ESP_OK;
}
struct DownloadedWakeModel {
    unsigned char *data; size_t size;
    char source_url[192], model_url[192], id[48], label[96];
    bool has_boundary;
    unsigned char *boundary_data; size_t boundary_size;
    char boundary_model_url[192];
    float boundary_threshold;
    int boundary_search_before_ms, boundary_search_after_ms, boundary_endpoint_offset_ms;
};
struct tater_live_settings_t { bool wake_sound_enabled; char wake_sound_url[192]; };
static bool cached_wake_sound_matches(const char *) {
    return std::ifstream(sound_path).good();
}
static bool start_wake_sound_download(const char *url) {
    ++download_calls; requested_download = url; return true;
}
static std::string contents(const std::string &path) {
    std::ifstream file(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>()};
}
'''

TESTS = r'''
int main(int argc, char **argv) {
    assert(argc == 2);
    std::string root = argv[1];
    std::string model_path = root + "/model.bin", boundary_path = root + "/boundary.bin";
    std::string meta_path = root + "/model.json", atomic_path = root + "/atomic.bin";
    kWakeModelCacheDataPath = model_path.c_str();
    kWakeBoundaryCacheDataPath = boundary_path.c_str();
    kWakeModelCacheMetaPath = meta_path.c_str(); sound_path = root + "/sound.wav";
    std::vector<unsigned char> data(137984, 0x42);
    assert(write_cache_file_atomic(atomic_path.c_str(), data.data(), data.size()));
    assert(contents(atomic_path) == std::string(data.begin(), data.end()));
    assert(max_write <= 4096 && write_calls > 1);
    std::ofstream(atomic_path) << "previous valid file";
    fail_next_write = true;
    assert(!write_cache_file_atomic(atomic_path.c_str(), data.data(), data.size()));
    assert(contents(atomic_path) == "previous valid file");
    assert(!std::ifstream(atomic_path + ".tmp").good());

    DownloadedWakeModel model = {};
    model.data = data.data(); model.size = data.size();
    std::strcpy(model.source_url, "http://satellite/model.json");
    std::strcpy(model.model_url, "http://satellite/model.tflite");
    model.has_boundary = true; model.boundary_data = data.data(); model.boundary_size = data.size();
    const char *sound_url = "http://satellite/wake.wav";
    std::strcpy(s_requested_wake_sound_url, sound_url);
    std::ofstream(sound_path) << "cached sound";
    assert(save_cached_custom_wake_model(&model));
    assert(format_calls == 0 && !std::strcmp(s_requested_wake_sound_url, sound_url));

    // If a real I/O failure requires formatting, the previously downloaded
    // sound must be fetched again before the next wake activation.
    fail_next_write = true;
    s_wake_sound_download_deferred_for_ota = true;
    s_wake_sound_download_retry_after_us = 999999;
    assert(save_cached_custom_wake_model(&model));
    assert(format_calls == 1 && s_custom_cache_writes == 2 && !s_custom_cache_failures);
    assert(!s_requested_wake_sound_url[0] && !s_wake_sound_download_deferred_for_ota);
    assert(!s_wake_sound_download_retry_after_us && lock_calls == unlock_calls);
    tater_live_settings_t settings = {};
    settings.wake_sound_enabled = true; std::strcpy(settings.wake_sound_url, sound_url);
    ensure_selected_wake_sound(&settings);
    assert(download_calls == 1 && requested_download == sound_url);
    assert(contents(model_path) == std::string(data.begin(), data.end()));
    assert(contents(boundary_path) == std::string(data.begin(), data.end()));

    std::strcpy(s_requested_wake_sound_url, sound_url);
    fail_next_write = true; format_result = -1;
    assert(!save_cached_custom_wake_model(&model));
    assert(s_custom_cache_failures == 1 && !std::strcmp(s_requested_wake_sound_url, sound_url));
    std::puts("PASS: bounded cache writes, atomic failure cleanup, formatted model-cache recovery and wake-sound reloading");
}
'''

with tempfile.TemporaryDirectory(prefix="tater-wake-cache-") as directory:
    root = Path(directory)
    write = function("bool write_cache_file_atomic(").replace("std::fwrite", "test_fwrite")
    meta = r'''
static bool write_cache_json_atomic(const char *path, cJSON *) {
    const unsigned char body[] = "{}";
    return write_cache_file_atomic(path, body, 2);
}
'''
    source = root / "cache_test.cpp"
    source.write_text(PLATFORM + write + meta + function("bool save_cached_custom_wake_model(")
                      + function("void ensure_selected_wake_sound(") + TESTS)
    binary = root / "cache_test"
    subprocess.run([shutil.which("c++") or "c++", "-std=c++17", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined", str(source), "-o", str(binary)], check=True)
    subprocess.run([str(binary), str(root)], check=True)
