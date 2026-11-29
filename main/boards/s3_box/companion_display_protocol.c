#include "companion_display_protocol.h"

#include <math.h>
#include <string.h>
#include <strings.h>

static const char *json_text(const cJSON *object, const char *key)
{
    const cJSON *item = cJSON_GetObjectItemCaseSensitive(object, key);
    return cJSON_IsString(item) && item->valuestring ? item->valuestring : "";
}

static void copy_text(char *out, size_t size, const char *value)
{
    size_t position = 0;
    bool space = false;
    for (const unsigned char *p = (const unsigned char *)value; *p && position + 1 < size; ++p) {
        if (*p <= 0x20 || *p == 0x7f) {
            space = position != 0;
            continue;
        }
        if (space && position + 2 < size) out[position++] = ' ';
        space = false;
        out[position++] = (char)*p;
    }
    out[position] = '\0';
}

bool tater_companion_parse_notice(const cJSON *object, tater_companion_notice_t *notice)
{
    if (!cJSON_IsObject(object) || !notice) return false;
    memset(notice, 0, sizeof(*notice));
    const char *string_fields[] = {
        "source_id", "event_id", "kind", "priority", "title", "description",
        "image_data_b64", "image_content_type", "camera_name", "display_label",
        "source", "image_fit",
    };
    for (size_t i = 0; i < sizeof(string_fields) / sizeof(string_fields[0]); ++i) {
        const cJSON *value = cJSON_GetObjectItemCaseSensitive(object, string_fields[i]);
        if (value && !cJSON_IsString(value)) return false;
    }
    copy_text(notice->source_id, sizeof(notice->source_id), json_text(object, "source_id"));
    copy_text(notice->event_id, sizeof(notice->event_id), json_text(object, "event_id"));
    copy_text(notice->title, sizeof(notice->title), json_text(object, "title"));
    copy_text(notice->description, sizeof(notice->description), json_text(object, "description"));
    copy_text(notice->kind, sizeof(notice->kind), json_text(object, "kind"));
    copy_text(notice->priority, sizeof(notice->priority), json_text(object, "priority"));
    if (!notice->source_id[0] || !notice->event_id[0] || (!notice->title[0] && !notice->description[0])) return false;
    if (!notice->kind[0]) strcpy(notice->kind, "notification");
    if (strcasecmp(notice->priority, "low") && strcasecmp(notice->priority, "normal") &&
        strcasecmp(notice->priority, "high") && strcasecmp(notice->priority, "critical")) {
        strcpy(notice->priority, "normal");
    }
    const cJSON *ttl = cJSON_GetObjectItemCaseSensitive(object, "ttl_ms");
    double milliseconds = 90000;
    if (ttl) {
        if (!cJSON_IsNumber(ttl) || !isfinite(ttl->valuedouble) || ttl->valuedouble != floor(ttl->valuedouble)) return false;
        milliseconds = ttl->valuedouble == 0 ? 90000 : ttl->valuedouble;
    }
    if (milliseconds < 5000) milliseconds = 5000;
    if (milliseconds > 600000) milliseconds = 600000;
    notice->ttl_ms = (uint32_t)milliseconds;
    notice->image_data_b64 = json_text(object, "image_data_b64");
    notice->image_content_type = json_text(object, "image_content_type");
    if (strlen(notice->image_data_b64) > (TATER_COMPANION_MAX_IMAGE_BYTES + 2U) / 3U * 4U) return false;
    return true;
}

bool tater_companion_discovery_request(const cJSON *object, const char **request_id)
{
    if (!request_id || !cJSON_IsObject(object) ||
        strcmp(json_text(object, "type"), "tater.display.discover")) return false;
    const cJSON *version = cJSON_GetObjectItemCaseSensitive(object, "protocol_version");
    if (!cJSON_IsNumber(version) || version->valuedouble < 0 || version->valuedouble > 1 ||
        version->valuedouble != floor(version->valuedouble)) return false;
    const cJSON *id = cJSON_GetObjectItemCaseSensitive(object, "request_id");
    if (!cJSON_IsString(id) || !id->valuestring || strlen(id->valuestring) > 128) return false;
    *request_id = id->valuestring;
    return true;
}

bool tater_companion_local_ipv4(uint32_t ip)
{
    return (ip >> 24) == 10 || (ip >> 24) == 127 || (ip >> 20) == 0xac1 ||
        (ip >> 16) == 0xc0a8 || (ip >> 16) == 0xa9fe;
}
