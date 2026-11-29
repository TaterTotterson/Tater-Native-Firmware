#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "companion_display_protocol.h"

static void test_awareness_payload(void)
{
    const char *payload = "{\"source_id\":\"awareness-core:front-door\",\"event_id\":\"event-1\","
        "\"kind\":\"notification\",\"display_label\":\"Awareness\",\"priority\":\"high\","
        "\"title\":\"Front Door\",\"camera_name\":\"Front Door\","
        "\"description\":\"Person detected.\\n\\nFace ID: Chris recognized.\","
        "\"source\":\"awareness_core\",\"image_fit\":\"cover\",\"ttl_ms\":90000,"
        "\"remember_as_last_event\":true,\"image_data_b64\":\"AQID\",\"image_content_type\":\"image/jpeg\"}";
    cJSON *root = cJSON_Parse(payload);
    tater_companion_notice_t notice;
    assert(tater_companion_parse_notice(root, &notice));
    assert(strcmp(notice.event_id, "event-1") == 0);
    assert(strcmp(notice.source_id, "awareness-core:front-door") == 0);
    assert(strcmp(notice.description, "Person detected. Face ID: Chris recognized.") == 0);
    assert(strcmp(notice.image_data_b64, "AQID") == 0);
    assert(strcmp(notice.priority, "high") == 0);
    assert(notice.ttl_ms == 90000);
    cJSON_Delete(root);
}

static void test_validation_and_limits(void)
{
    const char *invalid[] = {
        "null", "[]", "{}", "{\"source_id\":\"a\",\"event_id\":\"b\"}",
        "{\"source_id\":\"  \",\"event_id\":\"b\",\"title\":\"Door\"}",
        "{\"source_id\":\"a\",\"event_id\":\"b\",\"title\":42}",
        "{\"source_id\":\"a\",\"event_id\":\"b\",\"title\":\"Door\",\"ttl_ms\":\"bad\"}",
        "{\"source_id\":\"a\",\"event_id\":\"b\",\"title\":\"Door\",\"ttl_ms\":1.5}",
        "{\"source_id\":\"a\",\"event_id\":\"b\",\"title\":\"Door\",\"image_data_b64\":5}",
    };
    for (size_t i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        cJSON *root = cJSON_Parse(invalid[i]);
        tater_companion_notice_t notice;
        assert(!tater_companion_parse_notice(root, &notice));
        cJSON_Delete(root);
    }
    cJSON *root = cJSON_Parse("{\"source_id\":\"a\",\"event_id\":\"b\",\"description\":\"Text only\",\"priority\":\"unexpected\"}");
    tater_companion_notice_t notice;
    assert(tater_companion_parse_notice(root, &notice));
    assert(notice.ttl_ms == 90000 && !notice.image_data_b64[0]);
    assert(strcmp(notice.priority, "normal") == 0);
    const int ttl[] = {-100, 1, 0, 5000, 90000, 600000, 900000};
    const int expected[] = {5000, 5000, 90000, 5000, 90000, 600000, 600000};
    for (size_t i = 0; i < sizeof(ttl) / sizeof(ttl[0]); ++i) {
        cJSON_DeleteItemFromObject(root, "ttl_ms");
        cJSON_AddNumberToObject(root, "ttl_ms", ttl[i]);
        assert(tater_companion_parse_notice(root, &notice));
        assert(notice.ttl_ms == (uint32_t)expected[i]);
    }
    char title[1024];
    memset(title, 'X', sizeof(title) - 1);
    title[sizeof(title) - 1] = '\0';
    cJSON_AddStringToObject(root, "title", title);
    assert(tater_companion_parse_notice(root, &notice));
    assert(strlen(notice.title) == sizeof(notice.title) - 1);
    size_t too_large = (TATER_COMPANION_MAX_IMAGE_BYTES + 2U) / 3U * 4U + 1U;
    char *image = malloc(too_large + 1U);
    assert(image);
    memset(image, 'A', too_large);
    image[too_large] = '\0';
    cJSON_AddStringToObject(root, "image_data_b64", image);
    free(image);
    assert(!tater_companion_parse_notice(root, &notice));
    cJSON_Delete(root);
}

static void test_discovery_and_lan_scope(void)
{
    cJSON *root = cJSON_Parse("{\"type\":\"tater.display.discover\",\"protocol_version\":1,\"request_id\":\"probe-1\"}");
    const char *request_id = NULL;
    assert(tater_companion_discovery_request(root, &request_id));
    assert(strcmp(request_id, "probe-1") == 0);
    cJSON_ReplaceItemInObject(root, "protocol_version", cJSON_CreateNumber(2));
    assert(!tater_companion_discovery_request(root, &request_id));
    cJSON_ReplaceItemInObject(root, "protocol_version", cJSON_CreateNumber(1));
    cJSON_ReplaceItemInObject(root, "type", cJSON_CreateString("other.message"));
    assert(!tater_companion_discovery_request(root, &request_id));
    cJSON_Delete(root);
    const uint32_t local[] = {0x0a0414d2, 0x7f000001, 0xac100001, 0xac1ffffe, 0xc0a80101, 0xa9fe0101};
    const uint32_t remote[] = {0, 0xffffffff, 0x08080808, 0xac0f0001, 0xac200001, 0xc0a70101};
    for (size_t i = 0; i < sizeof(local) / sizeof(local[0]); ++i) assert(tater_companion_local_ipv4(local[i]));
    for (size_t i = 0; i < sizeof(remote) / sizeof(remote[0]); ++i) assert(!tater_companion_local_ipv4(remote[i]));
}

int main(void)
{
    test_awareness_payload();
    test_validation_and_limits();
    test_discovery_and_lan_scope();
    puts("Companion display discovery and notification protocol tests passed");
    return 0;
}
