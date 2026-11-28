#!/usr/bin/env python3
"""Check production pre-roll ordering with clips larger than the live queue."""
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

MAIN = Path(__file__).resolve().parents[1]
source = (MAIN / "tater_protocol.c").read_text()
match = re.search(r"static bool atom_preroll_pop\([^\n]*\)\n\{", source)
assert match
start = source.index("{", match.start())
depth, end = 1, start + 1
while depth:
    depth += (source[end] == "{") - (source[end] == "}")
    end += 1
function = source[match.start():end]
PRELUDE = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include "segmented_audio.h"
#define TATER_AUDIO_TX_BATCH_FRAMES 320
#define TATER_AUDIO_TX_WAKE_BOUNDARY 1
#define portMAX_DELAY 999
typedef struct { uint8_t kind; uint16_t samples; int16_t pcm[320]; } tater_audio_tx_chunk_t;
static bool s_atom_preroll_pending, s_atom_preroll_marker_sent;
static bool s_voice_active=true, s_voice_start_pending, connected=true;
static size_t s_atom_preroll_offset, s_wake_preroll_boundary, s_wake_preroll_count;
static int16_t *s_wake_preroll;
static tater_segmented_audio_t s_atom_segmented_preroll;
static int16_t audio_preroll[16];
static int16_t *s_audio_preroll=audio_preroll;
static size_t s_audio_preroll_count, s_audio_preroll_start, s_audio_preroll_capacity=16;
static int s_send_lock=1, locked, freed;
static bool websocket_ready(void) { return connected; }
static void xSemaphoreTake(int lock,int timeout) { assert(lock==1 && timeout==999 && !locked); locked=1; }
static void xSemaphoreGive(int lock) { assert(lock==1 && locked); locked=0; }
static void clear_audio_preroll_locked(void) {
    assert(locked);
    if (s_wake_preroll) { free(s_wake_preroll); ++freed; }
    for(size_t i=0;i<TATER_AUDIO_SEGMENT_COUNT;i++) {
        if(s_atom_segmented_preroll.blocks[i]) { free(s_atom_segmented_preroll.blocks[i]); ++freed; }
    }
    memset(&s_atom_segmented_preroll,0,sizeof(s_atom_segmented_preroll));
    s_wake_preroll=NULL;
    s_wake_preroll_count=s_wake_preroll_boundary=0;
    s_atom_preroll_offset=0; s_atom_preroll_marker_sent=false;
    s_audio_preroll_count=s_audio_preroll_start=0;
    s_atom_preroll_pending=false;
}
'''
TESTS = r'''
static void prepare(size_t boundary,bool segmented) {
    if(segmented) {
        for(size_t i=0;i<TATER_AUDIO_SEGMENT_COUNT;i++) {
            s_atom_segmented_preroll.blocks[i]=malloc(TATER_AUDIO_SEGMENT_SAMPLES*sizeof(int16_t));
            assert(s_atom_segmented_preroll.blocks[i]);
        }
        s_atom_segmented_preroll.start=31541;
        for(size_t i=0;i<32000;i++) *tater_segmented_audio_sample(&s_atom_segmented_preroll,i)=(int16_t)(i%30000);
    } else {
        s_wake_preroll=malloc(32000*sizeof(int16_t)); assert(s_wake_preroll);
        for (size_t i=0;i<32000;i++) s_wake_preroll[i]=(int16_t)(i%30000);
    }
    s_wake_preroll_count=32000; s_wake_preroll_boundary=boundary;
    s_audio_preroll_start=12; s_audio_preroll_count=9;
    for (size_t i=0;i<9;i++) audio_preroll[(12+i)%16]=(int16_t)(i+1000);
    s_atom_preroll_pending=true;
}
int main(void) {
    const size_t boundaries[]={0,317,7000,32000};
    tater_audio_tx_chunk_t chunk;
    for (unsigned segmented=0;segmented<2;segmented++) for (size_t test=0;test<4;test++) {
        prepare(boundaries[test],segmented);
        size_t samples=0, markers=0, iterations=0;
        int frees_before=freed;
        while (atom_preroll_pop(&chunk)) {
            assert(!locked && ++iterations<200);
            if (chunk.kind==TATER_AUDIO_TX_WAKE_BOUNDARY) {
                assert(samples==boundaries[test] && !markers); ++markers;
            } else {
                assert(chunk.samples>0 && chunk.samples<=320);
                for (size_t i=0;i<chunk.samples;i++,samples++) {
                    int16_t expected=samples<32000 ? samples%30000 : samples-32000+1000;
                    assert(chunk.pcm[i]==expected);
                }
            }
        }
        assert(samples==32009 && markers==1 && freed==frees_before+(segmented ? TATER_AUDIO_SEGMENT_COUNT : 1));
        assert(!s_atom_preroll_pending && !s_wake_preroll && !locked);
    }
    prepare(1000,true); assert(atom_preroll_pop(&chunk));
    s_voice_active=false;
    assert(!atom_preroll_pop(&chunk) && !s_wake_preroll && !locked);
    s_voice_active=true; prepare(0,true); connected=false;
    assert(!atom_preroll_pop(&chunk) && !s_wake_preroll && !locked);
    puts("Atom pre-roll: full PCM order, exact boundary, queue-size independence, and cancellation passed");
}
'''
with tempfile.TemporaryDirectory(prefix="tater-atom-preroll-") as directory:
    root = Path(directory)
    file = root / "test.c"
    file.write_text(PRELUDE + function + TESTS)
    binary = root / "test"
    subprocess.run([shutil.which("cc") or "cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined", "-I", str(MAIN), str(file), "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
