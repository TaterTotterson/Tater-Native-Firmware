#!/usr/bin/env python3
"""Check production shared-snapshot policy and STT/capture independence."""
from pathlib import Path
import os
import shutil
import subprocess
import tempfile

MAIN=Path(__file__).resolve().parents[1]
source=(MAIN/'wake_engine.cc').read_text()
def extract(signature):
 start=source.index(signature);return source[start:source.index('\n}\n',start)+3]
PRELUDE=r'''
#include <algorithm>
#include <atomic>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <vector>
#include "native_settings.h"
#include "wake_audio_stream.h"
#define TATER_BOARD_ATOM_ECHO 0
#define portMAX_DELAY 999
#define MALLOC_CAP_SPIRAM 1
#define MALLOC_CAP_8BIT 2
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
static const size_t kCaptureBufferSamples=48000;
static const int kAudioSampleRate=16000;
static const int64_t kCaptureUploadMaxAgeUs=60000000;
static int s_capture_ring_lock=1,s_wake_verifier_lock=2,locked;
static void xSemaphoreTake(int lock,int) { assert(!locked);locked=lock; }
static void xSemaphoreGive(int lock) { assert(locked==lock);locked=0; }
static int16_t ring[48000],*s_capture_ring=ring;
static size_t s_capture_ring_start=47000,s_capture_ring_count=48000;
static uint64_t s_capture_ring_end_sample=100000;
static uint32_t s_wake_verifier_generation,s_wake_verifier_last_id,s_wake_verifier_completed_id,s_wake_verifier_pending_id;
static uint32_t s_wake_verifier_count,s_wake_verifier_rejections,s_wake_verifier_fail_open;
static int64_t s_wake_verifier_deadline_us,now_us=1000000,s_native_capture_deadline_us;
static bool s_wake_verifier_pending;
static char s_wake_verifier_last_reason[64],s_wake_verifier_pending_word[32],s_native_capture_event[16],s_capture_last_event_type[16];
static std::atomic<bool> s_capture_upload_running{false};
static std::atomic<void*> s_pending_capture_upload{nullptr};
static std::atomic<uint32_t> s_native_capture_pending_id{0},s_capture_upload_count{0},s_capture_upload_failures{0},s_capture_upload_skipped{0};
static tater_live_settings_t settings;
const tater_live_settings_t *tater_live_settings_get() { return &settings; }
static int64_t esp_timer_get_time() { return now_us; }
static void set_capture_last_error(const char*) {}
static unsigned starts,queued,allocations,attempts;
static bool fail_large,queue_ok=true;
static std::set<void*> owned;
static void *heap_caps_malloc(size_t bytes,int caps) {
 assert(caps & MALLOC_CAP_8BIT);++attempts;
 if(fail_large && bytes==96000){fail_large=false;return nullptr;}
 void *p=std::malloc(bytes);assert(p);owned.insert(p);++allocations;return p;
}
static void heap_caps_free(void *p) { assert(p && owned.erase(p)==1);std::free(p); }
static tater_wake_audio_request_t last_request;
static std::vector<int16_t*> queued_pcm;
static bool tater_protocol_queue_native_wake_audio(const tater_wake_audio_request_t *r,int16_t *pcm) { assert(!locked);++queued;last_request=*r;if(queue_ok)queued_pcm.push_back(pcm);return queue_ok; }
static void start_wake_session(const char*) { assert(!locked);++starts; }
static void tater_protocol_send_log(const char*,const char*) {}
static void tater_wake_engine_reset() {}
extern "C" void tater_wake_engine_wake_audio_sent(uint32_t,bool);
extern "C" void tater_wake_engine_capture_result(uint32_t,bool,const char*);
'''
TESTS=r'''
static bool send(bool verify,bool enforce,const char *event="wake_detected") {
 return queue_native_wake_audio(&settings,event,"hey_tater",verify,enforce,1,.99,.99,5,3,"balanced",.99,0,"255,255");
}
static void release_pcm() { for(auto *p:queued_pcm)heap_caps_free(p);queued_pcm.clear(); }
int main() {
 for(size_t i=0;i<48000;i++)ring[i]=i%30000;
 settings.wake_audio_streaming=true;settings.wake_audio_streaming_version=2;
 settings.capture_wake_audio=settings.capture_close_misses=true;
 settings.wake_verifier_window_ms=1000;settings.wake_verifier_timeout_ms=500;
 assert(send(true,true));uint32_t id=last_request.request_id;
 assert(allocations==1 && owned.size()==1 && last_request.flags==7 && last_request.sample_count==48000 && last_request.verification_samples==16000);
 for(size_t i=0;i<48000;i++)assert(queued_pcm[0][i]==ring[(47000+i)%48000]);
 tater_wake_engine_wake_audio_sent(id,true);assert(s_wake_verifier_deadline_us==now_us+500000);
 complete_wake_verification(id,false,false,"mismatch");assert(!starts && s_wake_verifier_rejections==1);
 release_pcm();tater_wake_engine_capture_result(id,true,"uploaded");assert(s_capture_upload_count==1 && !s_capture_upload_running);
 tater_wake_engine_capture_result(id,true,"duplicate");assert(s_capture_upload_count==1);
 // A pending trainer recording does not prevent a new, smaller STT slice.
 assert(!send(false,false));uint32_t capture_id=last_request.request_id;assert(last_request.flags==4 && last_request.sample_count==48000);
 assert(!send(true,false));id=last_request.request_id;
 assert(last_request.flags==2 && last_request.sample_count==16000 && owned.size()==2 && s_capture_upload_skipped==1);
 complete_wake_verification(id,false,false,"observed mismatch");assert(!starts && s_wake_verifier_rejections==2);
 release_pcm();tater_wake_engine_capture_result(capture_id,true,"uploaded");
 // Optional full-clip OOM falls back to one smaller verification allocation.
 unsigned before=allocations;fail_large=true;assert(send(true,true));id=last_request.request_id;
 assert(allocations==before+1 && last_request.flags==3 && last_request.sample_count==16000 && !s_native_capture_pending_id);
 tater_wake_engine_wake_audio_sent(id,true);now_us=s_wake_verifier_deadline_us;poll_wake_verification_timeout();
 assert(starts==1 && s_wake_verifier_fail_open==1);release_pcm();
 // Capture cancellation leaves an already-delivered verification enforced.
 assert(send(true,true));id=last_request.request_id;tater_wake_engine_wake_audio_sent(id,true);
 tater_wake_engine_capture_cancelled(id);assert(s_wake_verifier_pending);
 complete_wake_verification(id,false,false,"mismatch after capture disabled");assert(starts==1 && s_wake_verifier_rejections==3);release_pcm();
 // Preserve each configured duration, rather than imposing Atom's fixed tail.
 settings.capture_wake_audio=false;
 for(unsigned window: {500U,1000U,2000U}) {
  settings.wake_verifier_window_ms=window;assert(!send(true,false));id=last_request.request_id;
  assert(last_request.sample_count==window*16 && last_request.verification_samples==window*16);
  complete_wake_verification(id,true,false,"matched");release_pcm();
 }
 settings.capture_wake_audio=true;settings.wake_verifier_window_ms=1000;
 assert(!send(false,false,"close_miss"));assert(last_request.flags==8 && last_request.sample_count==48000);
 id=last_request.request_id;release_pcm();tater_wake_engine_capture_result(id,false,"trainer unavailable");assert(s_capture_upload_failures==1);
 queue_ok=false;assert(send(true,true));assert(owned.empty() && s_wake_verifier_fail_open==2 && starts==2 && s_capture_upload_failures==2);
 settings.wake_audio_streaming_version=0;before=attempts;assert(!send(true,true) && attempts==before);
 assert(!locked && owned.empty());
 puts("Native recording: one shared allocation, full history, configured STT windows, OOM fallback, busy trainer, cancellation, timeout and legacy negotiation passed");
}
'''
production='\n'.join(extract(s) for s in ('int16_t &capture_ring_sample(', 'uint8_t *snapshot_capture_audio(',
 'int16_t *snapshot_capture_audio_tail(', 'bool queue_native_wake_audio(', 'void complete_wake_verification(',
 'void poll_wake_verification_timeout()', 'extern "C" void tater_wake_engine_capture_result(',
 'extern "C" void tater_wake_engine_capture_cancelled(', 'extern "C" void tater_wake_engine_wake_audio_sent('))
with tempfile.TemporaryDirectory(prefix='tater-native-recording-') as directory:
 root=Path(directory);src=root/'test.cpp';exe=root/'test';src.write_text(PRELUDE+production+TESTS)
 cjson=Path(os.environ.get("IDF_PATH", Path.home()/'.platformio/packages/framework-espidf'))/'components/json/cJSON'
 subprocess.run([shutil.which('c++') or 'c++','-std=c++17','-Wall','-Wextra','-Werror','-fsanitize=address,undefined',
  '-I',str(MAIN),'-I',str(cjson),str(src),'-o',str(exe)],check=True)
 subprocess.run([str(exe)],check=True)
