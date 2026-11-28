#!/usr/bin/env python3
"""Exercise production flash cache bounds, transfer failures, and commit integrity."""
from pathlib import Path
import shutil
import subprocess
import tempfile

MAIN = Path(__file__).resolve().parents[1]
COMMON = r'''
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_ERR_INVALID_ARG -2
#define ESP_ERR_NOT_FOUND -3
#define ESP_ERR_NO_MEM -4
#define ESP_ERR_INVALID_SIZE -5
#define ESP_ERR_INVALID_CRC -6
#define ESP_PARTITION_TYPE_DATA 1
#define ESP_PARTITION_SUBTYPE_ANY 0
#define ESP_PARTITION_MMAP_DATA 0
typedef unsigned esp_partition_mmap_handle_t;
typedef struct { size_t size; } esp_partition_t;
typedef struct { const char *url; int timeout_ms,buffer_size,buffer_size_tx; int (*crt_bundle_attach)(void*); } esp_http_client_config_t;
typedef void *esp_http_client_handle_t;
typedef struct { uint32_t value; } mbedtls_sha256_context;
const esp_partition_t *esp_partition_find_first(int,int,const char*);
int esp_partition_erase_range(const esp_partition_t*,size_t,size_t);
int esp_partition_write(const esp_partition_t*,size_t,const void*,size_t);
int esp_partition_read(const esp_partition_t*,size_t,void*,size_t);
int esp_partition_mmap(const esp_partition_t*,size_t,size_t,int,const void**,unsigned*);
void esp_partition_munmap(unsigned);
uint32_t esp_rom_crc32_le(uint32_t,const uint8_t*,size_t);
int esp_crt_bundle_attach(void*);
void *esp_http_client_init(const esp_http_client_config_t*);
int esp_http_client_open(void*,int);
int64_t esp_http_client_fetch_headers(void*);
int esp_http_client_get_status_code(void*);
int esp_http_client_set_redirection(void*);
int esp_http_client_close(void*);
int esp_http_client_read(void*,char*,int);
bool esp_http_client_is_complete_data_received(void*);
int esp_http_client_cleanup(void*);
void mbedtls_sha256_init(mbedtls_sha256_context*);
void mbedtls_sha256_starts(mbedtls_sha256_context*,int);
void mbedtls_sha256_update(mbedtls_sha256_context*,const uint8_t*,size_t);
void mbedtls_sha256_finish(mbedtls_sha256_context*,uint8_t*);
void mbedtls_sha256_free(mbedtls_sha256_context*);
'''
TESTS = r'''
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "store.c"
static unsigned char flash[0x60000], response[512];
static esp_partition_t part={sizeof(flash)};
static size_t response_size, position;
static int64_t advertised;
static int status_code=200, opens, cleanups, unmapped, erases;
static bool complete=true;
const esp_partition_t *esp_partition_find_first(int type,int sub,const char *label) {
    assert(type==1 && sub==0 && !strcmp(label,"storage")); return &part;
}
int esp_partition_erase_range(const esp_partition_t *p,size_t offset,size_t size) {
    assert(p==&part && offset%4096==0 && size%4096==0 && offset+size<=p->size);
    memset(flash+offset,255,size); ++erases; return ESP_OK;
}
int esp_partition_write(const esp_partition_t *p,size_t offset,const void *data,size_t size) {
    assert(p==&part && offset+size<=p->size);
    const unsigned char *bytes=data;
    for(size_t i=0;i<size;i++) { assert((flash[offset+i]&bytes[i])==bytes[i]); flash[offset+i]=bytes[i]; }
    return ESP_OK;
}
int esp_partition_read(const esp_partition_t *p,size_t offset,void *out,size_t size) {
    assert(p==&part && offset+size<=p->size); memcpy(out,flash+offset,size); return ESP_OK;
}
int esp_partition_mmap(const esp_partition_t *p,size_t offset,size_t size,int memory,const void **out,unsigned *handle) {
    assert(p==&part && memory==0 && offset+size<=p->size); *out=flash+offset; *handle=7; return ESP_OK;
}
void esp_partition_munmap(unsigned handle) { assert(handle==7); ++unmapped; }
uint32_t esp_rom_crc32_le(uint32_t value,const uint8_t *data,size_t size) {
    for(size_t i=0;i<size;i++) {
        value=(value*33)^data[i];
    }
    return value;
}
int esp_crt_bundle_attach(void *p) { (void)p; return 0; }
void *esp_http_client_init(const esp_http_client_config_t *cfg) {
    assert(cfg->buffer_size==1024 && cfg->buffer_size_tx==1024); position=0; ++opens; return &part;
}
int esp_http_client_open(void *c,int size) { assert(c==&part && size==0); return ESP_OK; }
int64_t esp_http_client_fetch_headers(void *c) { assert(c==&part); return advertised; }
int esp_http_client_get_status_code(void *c) { assert(c==&part); return status_code; }
int esp_http_client_set_redirection(void *c) { (void)c; return ESP_FAIL; }
int esp_http_client_close(void *c) { (void)c; return ESP_OK; }
int esp_http_client_read(void *c,char *out,int maximum) {
    assert(c==&part); size_t count=response_size-position;
    if(count>(size_t)maximum) count=maximum;
    memcpy(out,response+position,count); position+=count; return count;
}
bool esp_http_client_is_complete_data_received(void *c) { (void)c; return complete; }
int esp_http_client_cleanup(void *c) { assert(c==&part); ++cleanups; return ESP_OK; }
void mbedtls_sha256_init(mbedtls_sha256_context *s) { s->value=0; }
void mbedtls_sha256_starts(mbedtls_sha256_context *s,int mode) { assert(mode==0); s->value=0; }
void mbedtls_sha256_update(mbedtls_sha256_context *s,const uint8_t *p,size_t n) { s->value=esp_rom_crc32_le(s->value,p,n); }
void mbedtls_sha256_finish(mbedtls_sha256_context *s,uint8_t *digest) { memset(digest,s->value&255,32); }
void mbedtls_sha256_free(mbedtls_sha256_context *s) { (void)s; }
int main(void) {
    memset(flash,255,sizeof(flash));
    for(unsigned i=0;i<sizeof(response);i++) response[i]=(unsigned char)i;
    unsigned char metadata[96]={"test bundle"}, readback[96];
    size_t written=999;
    assert(!tater_atom_model_store_read(readback,sizeof(readback)));
    assert(tater_atom_model_store_begin()==ESP_OK);
    response_size=advertised=sizeof(response);
    assert(tater_atom_model_store_download(0,"http://test/wake",sizeof(response),"",&written)==ESP_OK);
    assert(written==sizeof(response));
    assert(tater_atom_model_store_download(1,"http://test/boundary",sizeof(response),"",&written)==ESP_OK);
    assert(!tater_atom_model_store_read(readback,sizeof(readback))); // no commit yet
    assert(tater_atom_model_store_commit(metadata,sizeof(metadata),written,written));
    assert(tater_atom_model_store_read(readback,sizeof(readback)) && !memcmp(metadata,readback,sizeof(metadata)));
    uint8_t *wake=NULL,*boundary=NULL;
    assert(tater_atom_model_store_map(written,written,&wake,&boundary)==ESP_OK);
    assert(!memcmp(wake,response,written) && !memcmp(boundary,response,written));
    assert(tater_atom_model_store_map(written,0,&wake,&boundary)==ESP_OK && !boundary);
    assert(tater_atom_model_store_begin()==ESP_OK && unmapped==1);
    assert(!tater_atom_model_store_read(readback,sizeof(readback)));
    int before=erases;
    assert(tater_atom_model_store_download(0,"http://test/oversize",TATER_ATOM_MODEL_SLOT_BYTES+1,"",&written)==ESP_ERR_INVALID_ARG);
    assert(erases==before);
    advertised=TATER_ATOM_MODEL_SLOT_BYTES+1;
    assert(tater_atom_model_store_download(0,"http://test/oversize",0,"",&written)==ESP_ERR_INVALID_SIZE);
    assert(erases==before);
    advertised=response_size;
    assert(tater_atom_model_store_download(0,"http://test/bad-hash",response_size,"bad-sha256",&written)==ESP_ERR_INVALID_CRC);
    complete=false;
    assert(tater_atom_model_store_download(0,"http://test/truncated",response_size,"",&written)!=ESP_OK);
    complete=true; status_code=404;
    assert(tater_atom_model_store_download(0,"http://test/missing",response_size,"",&written)!=ESP_OK);
    status_code=200;
    assert(tater_atom_model_store_download(0,"http://test/wake-only",response_size,"",&written)==ESP_OK);
    assert(tater_atom_model_store_commit(metadata,sizeof(metadata),written,0));
    flash[sizeof(model_header_t)+7]^=1;
    assert(!tater_atom_model_store_read(readback,sizeof(readback)));
    assert(!tater_atom_model_store_commit(NULL,0,0,0));
    assert(!tater_atom_model_store_commit(metadata,9000,0,0));
    assert(opens==cleanups);
    puts("Atom flash models: bounds, two slots, optional boundary, integrity, truncated HTTP, invalidation and cleanup passed");
}
'''
with tempfile.TemporaryDirectory(prefix="tater-atom-model-store-") as directory:
    root = Path(directory)
    (root / "common.h").write_text(COMMON)
    (root / "board.h").write_text("#define TATER_BOARD_ATOM_ECHO 1\n")
    for name in ["esp_err.h", "esp_crt_bundle.h", "esp_http_client.h", "esp_partition.h", "esp_rom_crc.h", "mbedtls/sha256.h"]:
        path = root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text('#include "common.h"\n')
    (root / "store.c").write_text((MAIN / "atom_model_store.c").read_text())
    (root / "test.c").write_text(TESTS)
    binary = root / "test"
    subprocess.run([shutil.which("cc") or "cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined", "-I", str(root), "-I", str(MAIN),
                    str(root / "test.c"), "-o", str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
