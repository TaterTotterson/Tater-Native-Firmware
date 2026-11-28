#!/usr/bin/env python3
"""Check live speech survives boundary replay and drains back to real time."""
from pathlib import Path
import shutil
import subprocess
import tempfile

MAIN = Path(__file__).resolve().parents[1]
source = (MAIN / "tater_protocol.c").read_text()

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
#define TATER_AUDIO_TX_BATCH_FRAMES 320
#define TATER_MIC_SAMPLE_RATE 16000
#define TATER_AUDIO_TX_PCM 0
#define TATER_AUDIO_TX_WAKE_BOUNDARY 1
#define TATER_AUDIO_TX_QUEUE_CHUNKS (TATER_BOARD_ATOM_ECHO ? 12 : 32)
#define MALLOC_CAP_8BIT 1
#define portMAX_DELAY 999
typedef struct { uint8_t kind; uint16_t samples; int16_t pcm[320]; } tater_audio_tx_chunk_t;
static tater_audio_tx_chunk_t queue[32],*s_audio_tx_queue=queue;
static size_t s_audio_tx_capacity=32,s_audio_tx_head,s_audio_tx_count;
static uint32_t s_audio_tx_dropped,s_audio_tx_overruns,s_audio_tx_last_queue_depth,s_audio_tx_high_water;
static int s_audio_tx_lock=1,s_audio_tx_has_data=2;
static bool locked;
static const char *TAG="test";
static void log_noop(const char *tag,const char *format,...) { (void)tag; (void)format; }
#define ESP_LOGW(...) log_noop(__VA_ARGS__)
static void xSemaphoreTake(int lock,int timeout) { assert(lock==1 && timeout==999 && !locked); locked=true; }
static void xSemaphoreGive(int lock) {
    if(lock==1) { assert(locked); locked=false; } else assert(lock==2 && !locked);
}
#if TATER_BOARD_ATOM_ECHO
static tater_audio_tx_chunk_t extension_storage[20],*s_atom_audio_tx_extension=extension_storage;
static bool s_voice_active=true,fail_allocation;
static unsigned allocations,frees;
static size_t free_heap=100000;
static size_t heap_caps_get_free_size(int caps) { assert(caps==1); return free_heap; }
static void *allocated_extension;
static void *heap_caps_malloc(size_t size,int caps) {
    assert(size==20*sizeof(tater_audio_tx_chunk_t) && caps==1);
    if(fail_allocation) return NULL;
    assert(!allocated_extension); ++allocations;
    allocated_extension=malloc(size); assert(allocated_extension); return allocated_extension;
}
static void heap_caps_free(void *p) {
    if(!p) return;
    assert(p==allocated_extension); free(p); allocated_extension=NULL; ++frees;
}
#endif
'''
TESTS = r'''
static size_t written,read_samples;
static void reset(void) {
    assert(!locked);
    memset(queue,0,sizeof(queue)); s_audio_tx_head=30; s_audio_tx_count=0;
#if TATER_BOARD_ATOM_ECHO
    memset(extension_storage,0,sizeof(extension_storage));
#endif
    s_audio_tx_dropped=s_audio_tx_overruns=s_audio_tx_high_water=0;
    written=read_samples=0;
}
static void feed(size_t count) {
    int16_t pcm[641]; assert(count<=641);
    for(size_t i=0;i<count;i++) pcm[i]=(int16_t)(((written+i)*17)%30000);
    assert(audio_tx_enqueue(pcm,count,"test")); written+=count;
}
static void check(const tater_audio_tx_chunk_t *chunk) {
    assert(chunk->kind==TATER_AUDIO_TX_PCM && chunk->samples>0 && chunk->samples<=320);
    for(size_t i=0;i<chunk->samples;i++,read_samples++)
        assert(chunk->pcm[i]==(int16_t)((read_samples*17)%30000));
}
static void drain(void) {
    tater_audio_tx_chunk_t chunk;
    while(audio_tx_pop(&chunk,NULL)) check(&chunk);
    assert(read_samples==written && !locked && !s_audio_tx_dropped);
}
int main(void) {
    reset();
    for(size_t i=0;i<10;i++) feed(160);
    assert(s_audio_tx_count==(TATER_BOARD_ATOM_ECHO ? 5 : 10)); drain();
    assert(audio_tx_pacing_ms(320,0)==20 && audio_tx_pacing_ms(160,0)==10);
    assert(audio_tx_pacing_ms(320,4)==(TATER_BOARD_ATOM_ECHO ? 10 : 20));
    assert(audio_tx_pacing_ms(1,4)==1);
#if TATER_BOARD_ATOM_ECHO
    tater_audio_tx_chunk_t chunk;
    reset();
    // 420 ms of microphone reads while saved boundary audio owns the sender.
    // The previous half-empty slots exceeded the 30-slot congestion limit.
    for(size_t i=0;i<42;i++) feed(160);
    assert(s_audio_tx_count==21 && s_audio_tx_high_water==21 && !s_audio_tx_dropped);
    size_t next_send=0;
    for(size_t ms=0;ms<1000;ms++) {
        if(ms%10==0) feed(160);
        if(ms>=next_send && atom_audio_tx_pop_pcm(&chunk,320,NULL)) {
            check(&chunk);
            uint32_t interval=audio_tx_pacing_ms(chunk.samples,s_audio_tx_count);
            next_send=ms+(interval>3 ? interval : 3); // measured 3 ms network writes
        }
    }
    assert(s_audio_tx_count<=4 && !s_audio_tx_dropped); drain();
    // A partial first batch must retain the tail of a packed second batch.
    reset(); feed(160); feed(500);
    assert(audio_tx_pop(&chunk,NULL)); check(&chunk);
    assert(atom_audio_tx_pop_pcm(&chunk,79,NULL) && chunk.samples==79); check(&chunk);
    feed(160); drain();
    reset(); feed(160); assert(audio_tx_enqueue_wake_boundary()); feed(160); feed(160);
    assert(audio_tx_pop(&chunk,NULL) && chunk.samples==160); check(&chunk);
    size_t depth=s_audio_tx_count;
    assert(!atom_audio_tx_pop_pcm(&chunk,160,NULL) && s_audio_tx_count==depth);
    assert(audio_tx_pop(&chunk,NULL) && chunk.kind==TATER_AUDIO_TX_WAKE_BOUNDARY);
    assert(atom_audio_tx_pop_pcm(&chunk,160,NULL) && chunk.samples==160); check(&chunk);
    drain();
    assert(!atom_audio_tx_pop_pcm(&chunk,0,NULL) && !atom_audio_tx_pop_pcm(NULL,160,NULL));
    // Growth preserves a wrapped FIFO without moving its idle allocation.
    reset(); s_audio_tx_capacity=12; s_audio_tx_head=9; s_atom_audio_tx_extension=NULL;
    for(size_t i=0;i<15;i++) feed(160);
    tater_audio_tx_chunk_t *base=s_audio_tx_queue;
    atom_audio_tx_resize(32);
    assert(s_audio_tx_capacity==32 && s_audio_tx_queue==base && allocations==1);
    for(size_t i=0;i<27;i++) feed(160);
    drain();
    atom_audio_tx_resize(12); assert(s_audio_tx_capacity==32 && !frees); // active voice
    s_voice_active=false; fail_allocation=true;
    atom_audio_tx_resize(12); // shrinking must work even when all allocations fail
    assert(s_audio_tx_capacity==12 && !s_atom_audio_tx_extension && frees==1 && allocations==1);
    assert(s_audio_tx_queue==base && !s_audio_tx_count && !s_audio_tx_head);
    s_voice_active=true; feed(160);
    free_heap=18000;
    atom_audio_tx_resize(32);
    assert(s_audio_tx_capacity==12 && allocations==1); // keep room for protocol messages
    free_heap=100000;
    atom_audio_tx_resize(32);
    assert(s_audio_tx_capacity==12 && !s_atom_audio_tx_extension && s_audio_tx_count==1);
    drain();
    puts("Atom audio queue: 420 ms replay stall, exact PCM order, partial batches, boundary marker and catch-up passed");
    puts("Atom audio queue: wrapped growth, stable idle allocation, allocation-free shrink and failed-growth recovery passed");
#else
    puts("ESP32-S3 audio queue: original enqueue behavior and real-time pacing preserved");
#endif
}
'''
functions = (extract("static tater_audio_tx_chunk_t *audio_tx_chunk_at(")
             + extract("static bool audio_tx_enqueue(")
             + extract("static bool audio_tx_pop(")
             + extract("static uint32_t audio_tx_pacing_ms("))
atom_functions = (extract("static bool audio_tx_enqueue_wake_boundary(")
                  + extract("static bool atom_audio_tx_pop_pcm(")
                  + extract("static void atom_audio_tx_resize("))
with tempfile.TemporaryDirectory(prefix="tater-atom-queue-") as directory:
    root = Path(directory)
    for atom in (0, 1):
        file, binary = root / f"test{atom}.c", root / f"test{atom}"
        file.write_text(PRELUDE + functions + (atom_functions if atom else "") + TESTS)
        subprocess.run([shutil.which("cc") or "cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                        "-fsanitize=address,undefined", f"-DTATER_BOARD_ATOM_ECHO={atom}",
                        str(file), "-o", str(binary)], check=True)
        subprocess.run([str(binary)], check=True)
