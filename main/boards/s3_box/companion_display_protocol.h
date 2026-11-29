#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cJSON.h"

#define TATER_COMPANION_DISPLAY_PORT 8930
#define TATER_COMPANION_DISPLAY_VERSION 1
#define TATER_COMPANION_MAX_IMAGE_BYTES (1024U * 1024U)
#define TATER_COMPANION_MAX_BODY_BYTES (TATER_COMPANION_MAX_IMAGE_BYTES * 4U / 3U + 8192U)

typedef struct {
    char source_id[201];
    char event_id[301];
    char kind[24];
    char priority[16];
    char title[96];
    char description[320];
    uint32_t ttl_ms;
    const char *image_data_b64;
    const char *image_content_type;
} tater_companion_notice_t;

/* Returned image strings are borrowed from object until it is deleted. */
bool tater_companion_parse_notice(const cJSON *object, tater_companion_notice_t *notice);
bool tater_companion_discovery_request(const cJSON *object, const char **request_id);
bool tater_companion_local_ipv4(uint32_t host_order_ip);
