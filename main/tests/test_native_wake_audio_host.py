#!/usr/bin/env python3
"""Run production S3 transfer scheduling, ownership and wire layout with sanitizers."""
from pathlib import Path
import os
import shutil
import subprocess
import tempfile

MAIN=Path(__file__).resolve().parents[1]
source=(MAIN/'tater_protocol.c').read_text()
def extract(signature):
    start=source.index(signature)
    return source[start:source.index('\n}\n',start)+3]
start=source.index('typedef struct {\n    tater_wake_audio_request_t request;')
end=source.index('static _Atomic uint32_t s_native_wake_epoch;',start)+len('static _Atomic uint32_t s_native_wake_epoch;')
declarations=source[start:end]
PRELUDE=r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"
#include "wake_audio_stream.h"
#define TATER_BOARD_ATOM_ECHO 0
#define TATER_MIC_SAMPLE_RATE 16000
#define TATER_AUDIO_TX_CONGESTED_DEPTH 112
#define TATER_WAKE_AUDIO_VERIFY_QUEUE_LIMIT 4
#define TATER_WS_TX_FRAGMENT_SIZE 256
#define portMAX_DELAY 999
#define pdMS_TO_TICKS(x) (x)
#define pdTRUE 1
typedef struct { bool wake_audio_streaming; uint8_t wake_audio_streaming_version; bool capture_wake_audio,capture_close_misses; } tater_live_settings_t;
static tater_live_settings_t settings={true,2,true,true};
static const tater_live_settings_t *tater_live_settings_get(void) { return &settings; }
static struct { char device_name[64]; } s_config={"Voice PE \"Office\""};
static int s_audio_tx_lock=1,s_send_lock=2,s_audio_tx_has_data=3,locked;
static bool connected=true,idle=false,send_busy,fail_write,fail_json;
static size_t voice_depth;
static int64_t now_us=1000000;
static int64_t esp_timer_get_time(void) { return now_us; }
static bool websocket_ready(void) { return connected; }
static size_t audio_tx_queue_depth(void) { assert(!locked);return voice_depth; }
static bool tater_wake_engine_capture_idle(void) { assert(!locked);return idle; }
static int xSemaphoreTake(int lock,int timeout) { (void)timeout;if(lock==2 && send_busy)return 0;assert(!locked);locked=lock;return 1; }
static void xSemaphoreGive(int lock) { if(lock==3)return;assert(locked==lock);locked=0; }
static unsigned pcm_live,verify_ok,verify_failed,capture_failed,capture_skipped;
static uint32_t last_verify_id;
static int16_t *new_pcm(size_t count) {
 int16_t *p=malloc(count*2);assert(p);++pcm_live;
 for(size_t i=0;i<count;++i)p[i]=i%30000;
 return p;
}
static void heap_caps_free(void *p) { assert(p && pcm_live);--pcm_live;free(p); }
static void tater_wake_engine_wake_audio_sent(uint32_t id,bool ok) { assert(!locked);last_verify_id=id;if(ok)++verify_ok;else ++verify_failed; }
static void tater_wake_engine_capture_result(uint32_t id,bool ok,const char *reason) { (void)id;assert(!locked && !ok && reason);++capture_failed; }
static void tater_wake_engine_capture_cancelled(uint32_t id) { (void)id;assert(!locked);++capture_skipped; }
static unsigned char wire[1024][1056];
static size_t sizes[1024],frames;
static int send_websocket_message_locked(const char *data,size_t bytes,bool binary,int timeout,int fragment) {
 assert(locked==2 && binary && timeout==1000 && fragment==256 && bytes>=32 && bytes<=1056);
 if(fail_write){fail_write=false;return -1;}
 assert(frames<1024);memcpy(wire[frames],data,bytes);sizes[frames++]=bytes;now_us+=1000;return bytes;
}
static void *json_alloc(size_t bytes) { return fail_json ? NULL : malloc(bytes); }
'''
TESTS=r'''
static tater_wake_audio_request_t request(uint32_t id,uint16_t flags,uint32_t samples,uint32_t window) {
 tater_wake_audio_request_t r={0};r.request_id=id;r.flags=flags;r.sample_count=samples;r.verification_samples=window;
 strcpy(r.wake_word,"hey_tater");strcpy(r.profile,"balanced");strcpy(r.probability_history,"255,255");
 r.maximum=1;r.average=.99f;r.cutoff=.99f;r.peak_cutoff=.99f;r.active_windows=5;r.minimum_windows=3;return r;
}
static uint32_t le32(const unsigned char *p) { return p[0]|((uint32_t)p[1]<<8)|((uint32_t)p[2]<<16)|((uint32_t)p[3]<<24); }
static void drain_high(void) { unsigned n=0;while(native_wake_stream_service(true))assert(++n<150); }
static void drain_background(void) {
 idle=true;voice_depth=0;assert(!native_wake_stream_service(false));now_us+=2000000;
 unsigned n=0;while(native_wake_stream_service(false))assert(++n<200);
}
int main(int argc,char **argv) {
 cJSON_Hooks hooks={json_alloc,free};cJSON_InitHooks(&hooks);
 tater_wake_audio_request_t r=request(99,7,48000,16000);
 int16_t *pcm=new_pcm(r.sample_count);
 assert(tater_protocol_queue_native_wake_audio(&r,pcm));assert(native_wake_stream_pending());
 voice_depth=8;assert(!native_wake_stream_service(true));voice_depth=0;
 drain_high();assert(verify_ok==1 && !verify_failed && pcm_live==1 && last_verify_id==99);
 assert(!native_wake_stream_service(false)); // Active voice blocks training.
 assert(frames==33 && wire[0][5]==TATER_WAKE_AUDIO_BEGIN);
 for(size_t i=1;i<frames;i++)assert(wire[i][5]==TATER_WAKE_AUDIO_DATA && le32(wire[i]+24)==32000+(i-1)*512);
 idle=true;voice_depth=1;assert(!native_wake_stream_service(false));
 drain_background();assert(!pcm_live && !native_wake_stream_pending());
 assert(wire[frames-1][5]==TATER_WAKE_AUDIO_END && sizes[frames-1]==32);
 unsigned char received[96000]={0};unsigned samples=0;
 for(size_t i=1;i<frames-1;i++) {size_t offset=le32(wire[i]+24),bytes=sizes[i]-32;memcpy(received+offset*2,wire[i]+32,bytes);samples+=bytes/2;}
 assert(samples==48000);
 for(size_t i=0;i<48000;i++)assert((uint16_t)(received[2*i]|(received[2*i+1]<<8))==i%30000);
 if(argc>1) { FILE *f=fopen(argv[1],"wb");assert(f);for(size_t i=0;i<frames;i++){unsigned char length[4];write_le32(length,sizes[i]);fwrite(length,1,4,f);fwrite(wire[i],1,sizes[i],f);}fclose(f); }
 // A new verification bypasses an older trainer job without copying either.
 idle=false;r=request(100,7,48000,16000);assert(tater_protocol_queue_native_wake_audio(&r,new_pcm(r.sample_count)));drain_high();
 r=request(101,3,8000,8000);assert(tater_protocol_queue_native_wake_audio(&r,new_pcm(r.sample_count)));
 size_t before=frames;drain_high();assert(last_verify_id==101 && pcm_live==1);
 for(size_t i=before;i<frames;i++)assert(le32(wire[i]+8)==101);
 // Disabling optional capture cannot waive the already-sent STT check.
 settings.capture_wake_audio=false;unsigned failed=verify_failed;
 assert(native_wake_stream_service(true));assert(!pcm_live && verify_failed==failed && capture_skipped==1);
 settings.capture_wake_audio=true;
 // A blocked JSON writer leaves ownership queued, then retries normally.
 r=request(102,3,16000,16000);assert(tater_protocol_queue_native_wake_audio(&r,new_pcm(r.sample_count)));
 send_busy=true;assert(!native_wake_stream_service(true) && pcm_live==1);send_busy=false;drain_high();assert(!pcm_live);
 // Failure before the STT slice completes fails open and frees exactly once.
 r=request(103,7,48000,16000);assert(tater_protocol_queue_native_wake_audio(&r,new_pcm(r.sample_count)));
 fail_write=true;assert(native_wake_stream_service(true));assert(!pcm_live && verify_failed==failed+1 && capture_failed==1);
 // Reconnect invalidates stale recordings without sending them on the new socket.
 r=request(104,7,48000,16000);assert(tater_protocol_queue_native_wake_audio(&r,new_pcm(r.sample_count)));
 before=frames;native_wake_stream_invalidate();assert(native_wake_stream_service(true));assert(frames==before && !pcm_live);
 // Metadata OOM and unnegotiated connections also retain precise ownership.
 r=request(105,3,16000,16000);assert(tater_protocol_queue_native_wake_audio(&r,new_pcm(r.sample_count)));
 fail_json=true;assert(native_wake_stream_service(true) && !pcm_live);fail_json=false;
 settings.wake_audio_streaming_version=0;pcm=new_pcm(16000);assert(!tater_protocol_queue_native_wake_audio(&r,pcm));assert(pcm_live==1);heap_caps_free(pcm);
 settings.wake_audio_streaming_version=2;
 // A training job expires rather than retaining its PSRAM during long music.
 r=request(106,8,48000,0);idle=false;assert(tater_protocol_queue_native_wake_audio(&r,new_pcm(r.sample_count)));
 now_us+=60000000;assert(native_wake_stream_service(true) && !pcm_live);
 assert(!locked && !native_wake_stream_pending());
 puts("Native shared wake audio: exact full clip, early STT, idle-only training, priority, ownership, cancellation, expiry and reconnect passed");
}
'''
production='\n'.join(extract(s) for s in ('static void write_le32(',
 'bool tater_protocol_queue_native_wake_audio(', 'static bool native_wake_stream_pending(void)\n{',
 'static void native_wake_stream_invalidate(void)\n{','static size_t native_wake_frame(',
 'static void native_wake_stream_finish(', 'static bool native_wake_stream_service(bool high_priority_only)\n{'))
idf=Path(os.environ.get("IDF_PATH", Path.home()/'.platformio/packages/framework-espidf'))/'components/json/cJSON'
with tempfile.TemporaryDirectory(prefix='tater-native-wake-audio-') as directory:
 root=Path(directory);src=root/'test.c';obj=root/'json.o';exe=root/'test'
 src.write_text(PRELUDE+declarations+production+TESTS)
 cc=shutil.which('cc') or 'cc'
 subprocess.run([cc,'-fsanitize=address,undefined','-Wno-deprecated-declarations','-I',str(idf),'-c',str(idf/'cJSON.c'),'-o',str(obj)],check=True)
 subprocess.run([cc,'-std=gnu11','-Wall','-Wextra','-Werror','-fsanitize=address,undefined','-I',str(MAIN),'-I',str(idf),str(src),str(obj),'-o',str(exe)],check=True)
 args=[str(exe)];wire=os.environ.get('TATER_WAKE_AUDIO_WIRE_OUTPUT')
 if wire: args.append(wire)
 subprocess.run(args,check=True)
