#!/usr/bin/env python3
"""Check that playback cannot free an arena while inference still owns it."""
from pathlib import Path
import shutil
import subprocess
import tempfile

MAIN = Path(__file__).resolve().parents[1]
source = (MAIN / "wake_engine.cc").read_text()

def extract(signature):
    start = source.index(signature)
    brace = source.index("{", start)
    depth, end = 1, brace + 1
    while depth:
        depth += (source[end] == "{") - (source[end] == "}")
        end += 1
    return source[start:end]

PRELUDE = r'''
#include <atomic>
#include <cassert>
#include <chrono>
#include <thread>
#include <cstdio>
#include <cstdlib>
#define TATER_BOARD_ATOM_ECHO 1
#define ESP_LOGW(...) ((void)0)
#define ESP_LOGI(...) ((void)0)
#define ESP_OK 0
using esp_err_t=int;
#define MALLOC_CAP_8BIT 1
#define pdPASS 1
std::atomic<bool> s_atom_playback_hold{false}, s_atom_inference_busy{false}, s_boundary_session_running{false};
struct BoundarySessionRequest { char wake_word[32]; bool task_with_caps; };
static unsigned legacy_starts;
static BoundarySessionRequest *worker_request;
static void *heap_caps_calloc(size_t count, size_t size, int) { return std::calloc(count,size); }
static void heap_caps_free(void *p) { std::free(p); }
static int create_boundary_session_task(BoundarySessionRequest *request) {
    worker_request=request; return pdPASS;
}
static void tater_protocol_start_voice(const char *, const char *) { ++legacy_starts; }
std::atomic<bool> s_boundary_reset_pending{false};
static bool s_setup_diagnostics, idle_ready, voice_active, wake_enabled=true;
static bool s_timer_stop_mode_requested, s_timer_stop_mode_active, s_runtime_was_enabled;
std::atomic<bool> s_atom_capture_suspended{false};
std::atomic<bool> s_atom_restore_pending{false};
static bool s_atom_memory_restoring, dma_paused, history_available=true, model_available=true;
static bool s_atom_boundary_validated=true;
static void tater_protocol_prepare_wake_memory() {}
static int64_t s_atom_restore_after_us;
static uint8_t arena_byte;
static uint8_t *s_wake_arena=&arena_byte;
static int tater_audio_atom_suspend_microphone() { assert(!dma_paused); dma_paused=true; return ESP_OK; }
static int tater_audio_atom_resume_microphone() { assert(dma_paused); dma_paused=false; return ESP_OK; }
static bool ensure_capture_ring() { assert(dma_paused && s_atom_memory_restoring); return history_available; }
static void poll_wake_verification_timeout() {}
static void poll_capture_upload() {}
static int16_t *s_capture_ring;
static size_t s_capture_ring_count, s_capture_ring_start;
static void free_atom_capture_audio() { std::free(s_capture_ring); s_capture_ring=nullptr; s_capture_ring_count=s_capture_ring_start=0; }
static int s_capture_ring_lock;
static const int portMAX_DELAY=999;
static void xSemaphoreTake(int,int) {}
static void xSemaphoreGive(int) {}
struct tater_live_settings_t {};
static tater_live_settings_t settings;
static unsigned processed_frames;
static bool tater_protocol_can_start_local_wake() { return idle_ready; }
static bool tater_protocol_voice_active() { return voice_active; }
static bool tater_live_settings_wake_enabled() { return wake_enabled; }
static const tater_live_settings_t *tater_live_settings_get() { return &settings; }
static bool ota_running;
static bool tater_ota_is_running() { return ota_running; }
static void tater_wake_engine_reset() {}
static bool enter_timer_stop_mode() { return true; }
static bool restore_saved_wake_model() { return true; }
static void consume_pending_custom_model(const tater_live_settings_t *) {}
static bool ensure_selected_wake_model(const tater_live_settings_t *) {
    if (!model_available) return false;
    s_wake_arena=&arena_byte; return true;
}
static void ensure_selected_wake_sound(const tater_live_settings_t *) {}
static bool runtime_enabled() { return idle_ready && wake_enabled; }
static void process_audio_frontend(const int16_t *,size_t) { ++processed_frames; }
static int releases;
static int64_t esp_timer_get_time() {
    return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
static void vTaskDelay(int ticks) { assert(ticks==1); std::this_thread::sleep_for(std::chrono::milliseconds(1)); }
static void suspend_atom_wake_inference() {
    assert((s_atom_playback_hold || s_atom_inference_busy) && !s_boundary_session_running);
    ++releases; s_wake_arena=nullptr;
}
'''
TESTS = r'''
int main() {
    s_capture_ring=static_cast<int16_t*>(std::malloc(64000));
    assert(s_capture_ring);
    s_atom_inference_busy=true;
    std::thread inference([] { std::this_thread::sleep_for(std::chrono::milliseconds(20)); s_atom_inference_busy=false; });
    assert(tater_wake_engine_prepare_playback());
    inference.join();
    assert(releases==1 && s_atom_playback_hold && !s_capture_ring && s_atom_capture_suspended);
    tater_wake_engine_finish_playback();
    assert(s_atom_playback_hold && s_atom_restore_pending);
    tater_wake_engine_poll(); assert(s_atom_restore_pending); // no idle handshake
    idle_ready=true; s_atom_restore_after_us=0;
    ota_running=true; tater_wake_engine_poll();
    assert(s_atom_restore_pending && !dma_paused && !s_wake_arena);
    ota_running=false;
    history_available=false; tater_wake_engine_poll();
    assert(s_atom_restore_pending && s_atom_playback_hold && !dma_paused);
    history_available=true; model_available=false;
    s_capture_ring=static_cast<int16_t*>(std::malloc(64000));
    s_atom_restore_after_us=0; tater_wake_engine_poll();
    assert(s_atom_restore_pending && !s_capture_ring && !dma_paused);
    model_available=true; s_atom_restore_after_us=0; tater_wake_engine_poll();
    assert(!s_atom_restore_pending && !s_atom_playback_hold && !dma_paused && s_wake_arena);
    s_capture_ring=static_cast<int16_t*>(std::malloc(64000));
    assert(s_capture_ring);
    s_boundary_session_running=true;
    assert(tater_wake_engine_prepare_playback() && releases==2);
    assert(s_capture_ring); // an acknowledgement must preserve the replay
    std::free(s_capture_ring); s_capture_ring=nullptr;
    tater_wake_engine_finish_playback();
    tater_wake_engine_poll(); assert(s_atom_restore_pending);
    s_boundary_session_running=false; s_atom_restore_after_us=0; tater_wake_engine_poll();
    s_atom_inference_busy=true;
    assert(!tater_wake_engine_prepare_playback());
    assert(!s_atom_playback_hold && releases==2);
    s_atom_inference_busy=false;
    assert(tater_wake_engine_prepare_playback() && releases==3);
    tater_wake_engine_finish_playback();
    s_atom_restore_after_us=0; tater_wake_engine_poll(); idle_ready=false;
    const int before_handshake=releases;
    int16_t pcm[160]={};
    // An unavailable local-wake gate during first connect must not surrender
    // the arena to small allocations made by the handshake/settings parser.
    tater_wake_engine_process(pcm,160);
    assert(releases==before_handshake && !s_atom_inference_busy);
    idle_ready=true;
    tater_wake_engine_process(pcm,160);
    assert(processed_frames==1 && releases==before_handshake);
    idle_ready=false;
    tater_wake_engine_process(pcm,160);
    assert(releases==before_handshake); // reconnect/mute/state transition
    voice_active=true;
    tater_wake_engine_process(pcm,160);
    assert(releases==before_handshake+1 && !s_atom_inference_busy);
    voice_active=false; wake_enabled=false;
    tater_wake_engine_process(pcm,160);
    assert(releases==before_handshake+2);
    // The reserved boundary worker accepts the next session and duplicates
    // cannot replace its request before it has finished.
    s_boundary_session_running=false;
    start_wake_session("hey_tater");
    assert(worker_request && !legacy_starts);
    auto *first_request=worker_request;
    start_wake_session("hey_tater");
    assert(worker_request==first_request);
    heap_caps_free(worker_request); worker_request=nullptr;
    puts("Atom playback memory: inference quiescence, boundary ownership, timeout, and resume passed");
}
'''
with tempfile.TemporaryDirectory(prefix="tater-atom-playback-memory-") as directory:
    root = Path(directory)
    file = root / "test.cpp"
    file.write_text(PRELUDE + extract('extern "C" bool tater_wake_engine_prepare_playback(')
                    + extract('extern "C" void tater_wake_engine_finish_playback(')
                    + extract('extern "C" void tater_wake_engine_poll(')
                    + extract('extern "C" void tater_wake_engine_process(')
                    + extract('void start_wake_session(') + TESTS)
    binary = root / "test"
    subprocess.run([shutil.which("c++") or "c++", "-std=c++17", "-Wall", "-Wextra", "-Werror", "-pthread",
                    "-fsanitize=address,undefined", str(file), "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
