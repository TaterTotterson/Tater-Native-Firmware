#!/usr/bin/env python3
"""Rebuild production audio history in heaps that cannot fit one 64 KB block."""
from pathlib import Path
import shutil
import subprocess
import tempfile

MAIN = Path(__file__).resolve().parents[1]
source = (MAIN / "wake_engine.cc").read_text()

def extract(signature):
    start = source.index(signature)
    return source[start:source.index("\n}\n", start) + 3]

PRELUDE = r'''
#include "segmented_audio.h"
#include <atomic>
#include <cassert>
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <memory>
#include <set>
#define TATER_BOARD_ATOM_ECHO 1
#define MALLOC_CAP_8BIT 1
#define MALLOC_CAP_SPIRAM 2
#define portMAX_DELAY 999
template<typename... T> void log_noop(T...) {}
#define ESP_LOGI(...) log_noop(__VA_ARGS__)
#define ESP_LOGW(...) log_noop(__VA_ARGS__)
static const char *TAG="history";
static int16_t *s_capture_ring;
static tater_segmented_audio_t s_atom_capture_audio;
static size_t s_capture_ring_start,s_capture_ring_count;
static uint64_t s_capture_ring_end_sample,s_audio_samples_seen=1234;
static bool s_capture_ring_psram, s_atom_memory_restoring;
static int s_capture_ring_lock=1;
static std::atomic<bool> s_atom_capture_suspended{false},s_atom_playback_hold{false};
static const size_t kCaptureBufferSamples=32000;
static int64_t now_us=1000000;
static uint8_t *s_wake_arena;
static bool s_wake_arena_psram;
static const size_t kWakeArenaSize=40960;
static int64_t esp_timer_get_time() { return now_us; }
static void xSemaphoreTake(int,int) {}
static void xSemaphoreGive(int) {}
static void set_capture_last_error(const char *) {}
template<typename... T> void set_last_errorf(T...) {}
#define ESP_LOGE(...) log_noop(__VA_ARGS__)
static unsigned available=TATER_AUDIO_SEGMENT_COUNT;
static std::set<void*> allocated;
static void *heap_caps_aligned_alloc(size_t alignment,size_t size,int caps) {
    assert(alignment==16 && size==kWakeArenaSize);
    if(caps & MALLOC_CAP_SPIRAM) return nullptr;
    void *p=std::aligned_alloc(alignment,size); assert(p); allocated.insert(p); return p;
}
static void *heap_caps_calloc(size_t count,size_t size,int caps) {
    if(caps & MALLOC_CAP_SPIRAM) return nullptr;
    assert((count*size==1000 || count*size==1500) && caps==1);
    if(allocated.size()>=available) return nullptr;
    void *p=std::calloc(count,size); assert(p); allocated.insert(p); return p;
}
static void heap_caps_free(void *p) {
    if(!p) return;
    assert(allocated.erase(p)==1); std::free(p);
}
static size_t heap_caps_get_free_size(int) { return 0; }
static size_t heap_caps_get_largest_free_block(int) { return 0; }
struct DownloadedWakeModel { char metadata[1500]; };
struct DownloadedWakeModelDeleter {
    void operator()(DownloadedWakeModel *p) const { heap_caps_free(p); }
};
using DownloadedWakeModelPtr=std::unique_ptr<DownloadedWakeModel,DownloadedWakeModelDeleter>;
'''
TESTS = r'''
int main() {
    assert(ensure_wake_arena()); heap_caps_free(s_wake_arena); s_wake_arena=nullptr;
    // Cache activation follows embedded model initialization on the same boot.
    assert(ensure_wake_arena()); heap_caps_free(s_wake_arena); s_wake_arena=nullptr;
    { auto metadata=allocate_downloaded_wake_model(); assert(metadata && allocated.size()==1); }
    assert(allocated.empty());
    // A no-speech/error session ends without playback. Microphone reads must
    // not reserve history before the service loop restores the model arena.
    assert(!ensure_capture_ring() && allocated.empty());
    uint8_t ready_arena; s_wake_arena=&ready_arena;
    assert(ensure_capture_ring() && allocated.size()==TATER_AUDIO_SEGMENT_COUNT && s_capture_ring_end_sample==1234);
    for(size_t i=0;i<32000;i++) capture_ring_sample(i)=(int16_t)(i%30000);
    for(size_t i=0;i<32000;i++) assert(capture_ring_sample(i)==(int16_t)(i%30000));
    s_capture_ring_start=31541; s_capture_ring_count=32000; s_capture_ring_end_sample=40000;
    int16_t streamed[700];
    assert(tater_wake_engine_read_capture_samples(8000,streamed,700));
    for(size_t i=0;i<700;i++) assert(streamed[i]==(int16_t)(((31541+i)%32000)%30000));
    assert(!tater_wake_engine_read_capture_samples(7999,streamed,1));
    assert(!tater_wake_engine_read_capture_samples(39999,streamed,2));
    free_atom_capture_audio(); assert(allocated.empty() && !s_capture_ring);
    // Successful history can be rebuilt immediately after a rejected session.
    assert(ensure_capture_ring()); free_atom_capture_audio();
    available=7; now_us+=2000000;
    assert(!ensure_capture_ring() && allocated.empty() && !s_capture_ring);
    available=TATER_AUDIO_SEGMENT_COUNT; now_us+=2000000;
    assert(ensure_capture_ring() && allocated.size()==TATER_AUDIO_SEGMENT_COUNT);
    free_atom_capture_audio();
    s_atom_playback_hold=true; now_us+=2000000;
    assert(!ensure_capture_ring() && allocated.empty());
    s_atom_memory_restoring=true;
    assert(ensure_capture_ring()); free_atom_capture_audio();
    s_atom_capture_suspended=true; now_us+=2000000;
    assert(!ensure_capture_ring() && allocated.empty());
    puts("Atom history: 1 KB allocations, complete PCM order, partial-allocation cleanup, retry and playback guards passed");
}
'''
with tempfile.TemporaryDirectory(prefix="tater-atom-history-") as directory:
    root = Path(directory)
    file = root / "test.cpp"
    file.write_text(PRELUDE + extract("DownloadedWakeModelPtr allocate_downloaded_wake_model(")
                    + extract("bool ensure_wake_arena(")
                    + extract("int16_t &capture_ring_sample(")
                    + extract("void free_atom_capture_audio(")
                    + extract("bool ensure_capture_ring(")
                    + extract('extern "C" bool tater_wake_engine_read_capture_samples(') + TESTS)
    binary = root / "test"
    subprocess.run([shutil.which("c++") or "c++", "-std=c++17", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined", "-I", str(MAIN), str(file), "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
