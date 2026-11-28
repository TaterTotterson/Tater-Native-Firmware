#!/usr/bin/env python3
"""Run the production streaming transport without any large PCM allocation."""
from pathlib import Path
import os
import shutil
import subprocess
import tempfile

MAIN = Path(__file__).resolve().parents[1]
source = (MAIN / "tater_protocol.c").read_text()
idf = Path(os.environ.get("IDF_PATH", Path.home() / ".platformio/packages/framework-espidf")) / "components/json/cJSON"

def extract(signature):
    start = source.index(signature)
    return source[start:source.index("\n}\n", start) + 3]

PRELUDE = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"
#include "wake_audio_stream.h"
#define TATER_BOARD_ATOM_ECHO 1
#define TATER_MIC_SAMPLE_RATE 16000
#define portMAX_DELAY 999
#define pdMS_TO_TICKS(x) (x)
static const char *TAG="test";
static void log_noop(const char *tag,const char *format,...) { (void)tag;(void)format; }
#define ESP_LOGI(...) log_noop(__VA_ARGS__)
typedef int TickType_t;
static tater_wake_audio_request_t s_wake_audio_requests[2];
static size_t s_wake_audio_head,s_wake_audio_count;
static bool s_wake_audio_sending,connected=true;
static int s_audio_tx_lock=1,s_send_lock=2,s_audio_tx_has_data=3,locked;
static int s_client;
static struct { char device_name[64]; } s_config={"Atom \"Office\""};
static struct { bool wake_audio_streaming; } settings={true};
static void *tater_live_settings_get(void) { return &settings; }
// C cannot dereference void*; production getter's concrete type follows.
typedef struct { bool wake_audio_streaming; } settings_t;
#define tater_live_settings_get() ((settings_t*)&settings)
static bool websocket_ready(void) { return connected; }
static void xSemaphoreTake(int lock,int timeout) { assert(!locked && timeout>0); locked=lock; }
static void xSemaphoreGive(int lock) { if(lock!=3) { assert(locked==lock); locked=0; } }
static int64_t now_us;
static unsigned handoff_waits;
static bool stalled_sender;
static void vTaskDelay(int delay);
static int64_t esp_timer_get_time(void) { return ++now_us; }
static unsigned char wire[65536];
static size_t wire_size;
static int frames,finishes,fail_frame=-1,reads,fail_read=-1;
static int64_t oldest=100000,end_sample=132000;
static int append(const char *data,int size) {
    assert(locked==2 && size>0 && size<=640);
    if(frames++==fail_frame) return -1;
    assert(wire_size+size<=sizeof(wire)); memcpy(wire+wire_size,data,size); wire_size+=size;
    return size;
}
static int esp_websocket_client_send_bin_partial(int client,const char *data,int size,int timeout) {
    (void)client; (void)timeout; wire_size=0; return append(data,size);
}
static int esp_websocket_client_send_cont_msg(int client,const char *data,int size,int timeout) {
    (void)client; (void)timeout; return append(data,size);
}
static int esp_websocket_client_send_fin(int client,int timeout) {
    (void)client; (void)timeout; assert(locked==2); ++finishes; return 0;
}
static bool tater_wake_engine_read_capture_samples(uint64_t first,int16_t *out,size_t count) {
    if(reads++==fail_read || first<(uint64_t)oldest || first+count>(uint64_t)end_sample) return false;
    assert(out && count<=320);
    for(size_t i=0;i<count;i++) out[i]=(first+i)%30000;
    return true;
}
static unsigned completions;
static uint32_t last_id;
static bool last_ok;
static void tater_wake_engine_wake_audio_sent(uint32_t id,bool ok) { ++completions; last_id=id; last_ok=ok; }
static unsigned uxTaskGetStackHighWaterMark(void *task) { (void)task; return 2000; }
static size_t live_heap,peak_heap,max_allocation;
static int fail_allocation=-1;
typedef union { size_t size; long double alignment; } allocation_header;
static void *small_malloc(size_t size) {
    assert(size<=2048); if(size>max_allocation)max_allocation=size;
    if(fail_allocation==0) return NULL;
    if(fail_allocation>0) --fail_allocation;
    if(live_heap+size>4096)return NULL;
    allocation_header *p=malloc(sizeof(*p)+size); assert(p); p->size=size;
    live_heap+=size; if(live_heap>peak_heap)peak_heap=live_heap; return p+1;
}
static void small_free(void *ptr) { if(ptr){ allocation_header *p=(allocation_header*)ptr-1;live_heap-=p->size;free(p); } }
'''
TESTS = r'''
static void vTaskDelay(int delay) {
    assert(delay==5); now_us+=delay*1000;
    if (locked==2) return; // Paced frames keep the WebSocket message lock.
    assert(!locked); ++handoff_waits;
    if (!stalled_sender) assert(atom_send_wake_audio());
}
static uint32_t le32(size_t offset) {
    return wire[offset]|((uint32_t)wire[offset+1]<<8)|((uint32_t)wire[offset+2]<<16)|((uint32_t)wire[offset+3]<<24);
}
static void reset(void) {
    assert(!locked && !live_heap); frames=finishes=reads=0; wire_size=0;
    fail_frame=fail_read=fail_allocation=-1; settings.wake_audio_streaming=connected=true;
}
int main(void) {
    cJSON_Hooks hooks={small_malloc,small_free};cJSON_InitHooks(&hooks);
    tater_wake_audio_request_t request={0};
    request.request_id=123; request.start_sample=108000;request.sample_count=24000;request.verification_samples=16000;
    request.flags=TATER_WAKE_AUDIO_VERIFY|TATER_WAKE_AUDIO_ENFORCE|TATER_WAKE_AUDIO_CAPTURE_WAKE;
    strcpy(request.wake_word,"hey_\"tater\"");strcpy(request.profile,"balanced");strcpy(request.probability_history,"0.8,0.9,1.0");
    request.maximum=1;request.average=.99f;request.cutoff=.99f;request.peak_cutoff=.99f;
    reset();assert(tater_protocol_queue_wake_audio(&request));++request.request_id;
    assert(tater_protocol_queue_wake_audio(&request));assert(!tater_protocol_queue_wake_audio(&request));
    assert(atom_send_wake_audio() && last_ok && last_id==123 && !s_wake_audio_sending && finishes==1);
    assert(!memcmp(wire,"TWA1",4) && le32(8)==123 && le32(16)==24000);
    size_t meta_size=le32(20),offset=24+meta_size;assert(wire_size==offset+48000);
    char meta[1025];assert(meta_size<sizeof(meta));memcpy(meta,wire+24,meta_size);meta[meta_size]=0;
    cJSON *parsed=cJSON_Parse(meta);assert(parsed);
    assert(!strcmp(cJSON_GetObjectItem(parsed,"wake_word")->valuestring,"hey_\"tater\""));cJSON_Delete(parsed);
    for(size_t i=0;i<24000;i++)assert((uint16_t)(wire[offset+2*i]|(wire[offset+2*i+1]<<8))==(108000+i)%30000);
    assert(atom_send_wake_audio() && last_ok && last_id==124);assert(!atom_send_wake_audio());
    reset();fail_read=5;
    assert(tater_protocol_queue_wake_audio(&request) && atom_send_wake_audio() && !last_ok && finishes==1);
    reset();fail_frame=3;
    assert(tater_protocol_queue_wake_audio(&request) && atom_send_wake_audio() && !last_ok && finishes==1);
    reset();fail_allocation=3;
    assert(tater_protocol_queue_wake_audio(&request) && atom_send_wake_audio() && !last_ok && !finishes && !live_heap);
    reset();settings.wake_audio_streaming=false;
    assert(tater_protocol_queue_wake_audio(&request) && atom_send_wake_audio() && !last_ok && !frames);
    reset();connected=false;assert(!tater_protocol_queue_wake_audio(&request));
    reset();assert(tater_protocol_queue_wake_audio(&request));
    tater_protocol_wait_wake_audio();
    assert(handoff_waits==1 && last_ok && !s_wake_audio_count && !s_wake_audio_sending);
    // A stalled transport cannot indefinitely block the microphone handoff.
    assert(tater_protocol_queue_wake_audio(&request));stalled_sender=true;
    int64_t began=now_us;tater_protocol_wait_wake_audio();
    assert(now_us-began>=2500000 && now_us-began<2510000 && !locked);
    stalled_sender=false;assert(atom_send_wake_audio());
    printf("Atom streamed wake audio: full PCM, two bounded jobs, overwritten history, failed writes, partial metadata and negotiation passed; JSON heap peak=%zu max_alloc=%zu\n",peak_heap,max_allocation);
    assert(!live_heap && completions==8);
}
'''
# Remove a deliberately unused documentation-only getter from the C prelude.
PRELUDE = PRELUDE.replace('static void *tater_live_settings_get(void) { return &settings; }\n', '')
production = "\n".join(extract(s) for s in (
    "static void write_le32(", "bool tater_protocol_queue_wake_audio(",
    "void tater_protocol_wait_wake_audio(",
    "static bool atom_stream_wake_audio(", "static bool atom_send_wake_audio(void)\n{"))
with tempfile.TemporaryDirectory(prefix="tater-atom-wake-audio-") as directory:
    root=Path(directory);file=root/"test.c";binary=root/"test"
    file.write_text(PRELUDE+production+TESTS)
    obj=root/"cjson.o"
    subprocess.run([shutil.which("cc") or "cc","-fsanitize=address,undefined","-Wno-deprecated-declarations",
                    "-I",str(idf),"-c",str(idf/"cJSON.c"),"-o",str(obj)],check=True)
    subprocess.run([shutil.which("cc") or "cc","-std=c11","-Wall","-Wextra","-Werror",
                    "-fsanitize=address,undefined","-I",str(MAIN),"-I",str(idf),
                    str(file),str(obj),"-o",str(binary)],check=True)
    subprocess.run([str(binary)],check=True)
