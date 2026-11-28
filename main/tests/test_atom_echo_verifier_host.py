#!/usr/bin/env python3
"""Exercise Atom's shared capture/verification request and enforcement state."""
from pathlib import Path
import os
import shutil
import subprocess
import tempfile

MAIN=Path(__file__).resolve().parents[1]
source=(MAIN/"wake_engine.cc").read_text()
def extract(signature):
    start=source.index(signature)
    return source[start:source.index("\n}\n",start)+3]

PRELUDE=r'''
#include <atomic>
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstring>
#include "native_settings.h"
#include "wake_audio_stream.h"
#define TATER_BOARD_ATOM_ECHO 1
#define portMAX_DELAY 999
#define ESP_LOGI(...) ((void)0)
static int s_capture_ring_lock=1,s_wake_verifier_lock=2,locked;
static void xSemaphoreTake(int lock,int) { assert(!locked);locked=lock; }
static void xSemaphoreGive(int lock) { assert(locked==lock);locked=0; }
static size_t s_capture_ring_count=32000;
static uint64_t s_capture_ring_end_sample=100000;
static uint32_t s_wake_verifier_generation,s_wake_verifier_last_id,s_wake_verifier_completed_id,s_wake_verifier_pending_id;
static uint32_t s_wake_verifier_count,s_wake_verifier_rejections,s_wake_verifier_fail_open;
static int64_t s_wake_verifier_deadline_us,now_us=1000000,s_atom_capture_deadline_us;
static bool s_wake_verifier_pending;
static char s_wake_verifier_last_reason[64],s_wake_verifier_pending_word[32];
static std::atomic<bool> s_atom_verification_needed{false},s_atom_verification_done{true},s_atom_verification_accepted{true},s_capture_upload_running{false};
static std::atomic<uint32_t> s_atom_capture_pending_id{0},s_capture_upload_count{0},s_capture_upload_failures{0},s_capture_upload_skipped{0};
static tater_live_settings_t settings;
const tater_live_settings_t *tater_live_settings_get(void) { return &settings; }
static int64_t esp_timer_get_time() { return now_us; }
static void set_capture_last_error(const char*) {}
static unsigned starts,queued;
static bool queue_ok=true;
static tater_wake_audio_request_t last_request;
static bool tater_protocol_queue_wake_audio(const tater_wake_audio_request_t *r) { ++queued;last_request=*r;return queue_ok; }
static void start_wake_session(const char*) { ++starts; }
static void tater_protocol_send_log(const char*,const char*) {}
static void tater_wake_engine_reset() {}
extern "C" void tater_wake_engine_wake_audio_sent(uint32_t,bool);
extern "C" void tater_wake_engine_capture_result(uint32_t,bool,const char*);
'''
TESTS=r'''
static bool send(bool verify,bool enforce) {
 return queue_atom_wake_audio(&settings,"wake_detected","hey_tater",verify,enforce,
     1,.99,.99,5,3,"balanced",.99,0,"0.8,0.9,1");
}
int main() {
 settings.wake_audio_streaming=true;settings.capture_wake_audio=true;
 settings.wake_verifier_window_ms=1500;settings.wake_verifier_timeout_ms=500;
 assert(send(true,true));uint32_t id=last_request.request_id;
 assert(last_request.flags==7 && last_request.sample_count==24000 && last_request.verification_samples==24000);
 assert(last_request.start_sample==76000 && s_atom_verification_needed && !s_atom_verification_done);
 tater_wake_engine_wake_audio_sent(id,true);
 assert(s_wake_verifier_deadline_us==now_us+500000);
 complete_wake_verification(id,false,false,"mismatch");
 assert(s_atom_verification_done && !s_atom_verification_accepted && !starts && s_wake_verifier_rejections==1);
 assert(s_atom_verification_needed.exchange(false));
 tater_wake_engine_capture_result(id+1,true,"stale");assert(s_atom_capture_pending_id==id);
 tater_wake_engine_capture_result(id,true,"uploaded");assert(s_capture_upload_count==1 && !s_atom_capture_pending_id);
 tater_wake_engine_capture_result(id,true,"duplicate");assert(s_capture_upload_count==1);
 assert(!send(false,false) && last_request.flags==4);
 tater_wake_engine_capture_result(last_request.request_id,false,"http failed");assert(s_capture_upload_failures==1);
 assert(!send(true,false));id=last_request.request_id;
 complete_wake_verification(id,false,false,"observed mismatch");
 assert(!s_atom_verification_needed && !s_wake_verifier_pending && !starts && s_wake_verifier_rejections==2);
 tater_wake_engine_capture_result(id,true,"uploaded");
 assert(send(true,true));id=last_request.request_id;tater_wake_engine_wake_audio_sent(id,true);
 now_us=s_wake_verifier_deadline_us-1;poll_wake_verification_timeout();assert(!s_atom_verification_done);
 ++now_us;poll_wake_verification_timeout();assert(s_atom_verification_done && s_atom_verification_accepted && s_wake_verifier_fail_open==1);
 unsigned count=s_wake_verifier_count;complete_wake_verification(id,false,false,"late rejection");assert(s_wake_verifier_count==count);
 tater_wake_engine_capture_result(id,true,"uploaded");s_atom_verification_needed=false;
 queue_ok=false;assert(send(true,true));
 assert(s_atom_verification_done && s_atom_verification_accepted && s_wake_verifier_fail_open==2 && !s_atom_capture_pending_id);
 assert(s_capture_upload_failures==2 && !locked && !starts);
 settings.wake_audio_streaming=false;unsigned old=queued;assert(!send(true,true) && queued==old);
 puts("Atom wake verification: combined clip, reject/observe/timeout, stale and duplicate replies, unavailable stream, and controller negotiation passed");
}
'''
production="\n".join(extract(s) for s in (
 "bool queue_atom_wake_audio(","void complete_wake_verification(","void poll_wake_verification_timeout()",
 'extern "C" void tater_wake_engine_capture_result(', 'extern "C" void tater_wake_engine_wake_audio_sent('))
with tempfile.TemporaryDirectory(prefix="tater-atom-verifier-") as directory:
 root=Path(directory);file=root/"test.cpp";binary=root/"test"
 file.write_text(PRELUDE+production+TESTS)
 cjson=Path(os.environ.get("IDF_PATH", Path.home()/".platformio/packages/framework-espidf"))/"components/json/cJSON"
 subprocess.run([shutil.which("c++") or "c++","-std=c++17","-Wall","-Wextra","-Werror",
  "-fsanitize=address,undefined","-I",str(MAIN),"-I",str(cjson),str(file),"-o",str(binary)],check=True)
 subprocess.run([str(binary)],check=True)
