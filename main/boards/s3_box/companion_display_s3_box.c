#include "board.h"

#if TATER_BOARD_S3_BOX

#include "companion_display_s3_box.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "mbedtls/base64.h"
#include "mdns.h"
#include "ota_update.h"
#include "tater_protocol.h"

_Static_assert(CONFIG_LWIP_MAX_SOCKETS >= 16,
    "S3 Box Companion Display requires sdkconfig.s3_box.defaults (16 network sockets)");

static const char *TAG = "tater_companion";
static httpd_handle_t s_server;
static tater_companion_notice_callback_t s_callback;
static int s_discovery_fd = -1;
static portMUX_TYPE s_stats_lock = portMUX_INITIALIZER_UNLOCKED;
typedef struct {
    uint32_t accepted;
    uint32_t image_errors;
    uint32_t images_shown;
    uint32_t announcements;
    uint32_t http_connections;
    uint32_t http_requests;
    uint32_t http_errors;
    char last_event_id[301];
} companion_stats_t;
static companion_stats_t s_stats;

static esp_err_t connection_opened(httpd_handle_t server, int fd)
{
    (void)server;
    (void)fd;
    portENTER_CRITICAL(&s_stats_lock);
    s_stats.http_connections++;
    portEXIT_CRITICAL(&s_stats_lock);
    return ESP_OK;
}

static void count_request(void)
{
    portENTER_CRITICAL(&s_stats_lock);
    s_stats.http_requests++;
    portEXIT_CRITICAL(&s_stats_lock);
}

static cJSON *capabilities(const char *request_id)
{
    cJSON *root = cJSON_CreateObject();
    if (!root) return NULL;
    cJSON_AddNumberToObject(root, "protocol_version", TATER_COMPANION_DISPLAY_VERSION);
    cJSON *device = root;
    if (request_id) {
        cJSON_AddStringToObject(root, "type", "tater.display.announce");
        cJSON_AddStringToObject(root, "request_id", request_id);
        cJSON_AddStringToObject(root, "device_id", tater_protocol_device_id());
        cJSON_AddNumberToObject(root, "port", TATER_COMPANION_DISPLAY_PORT);
        cJSON_AddStringToObject(root, "path", "/v1");
    } else {
        device = cJSON_AddObjectToObject(root, "device");
        cJSON_AddStringToObject(device, "id", tater_protocol_device_id());
    }
    cJSON_AddStringToObject(device, "name", tater_protocol_device_name());
    cJSON_AddStringToObject(device, "room", tater_protocol_room());
    cJSON_AddStringToObject(device, "board", TATER_BOARD_ID);
    cJSON_AddStringToObject(device, "firmware_version", TATER_FIRMWARE_VERSION);
    cJSON *features = cJSON_AddObjectToObject(root, "capabilities");
    cJSON_AddNumberToObject(features, "notifications", 1);
    cJSON_AddNumberToObject(features, "now_playing", 0);
    cJSON_AddNumberToObject(features, "max_artwork_bytes", TATER_COMPANION_MAX_IMAGE_BYTES);
    cJSON *formats = cJSON_AddArrayToObject(features, "artwork_upload");
    cJSON_AddItemToArray(formats, cJSON_CreateString("image/jpeg"));
    return root;
}

static bool local_request(httpd_req_t *request)
{
    struct sockaddr_storage peer;
    socklen_t size = sizeof(peer);
    if (getpeername(httpd_req_to_sockfd(request), (struct sockaddr *)&peer, &size) != 0) return false;
    if (peer.ss_family == AF_INET) {
        return tater_companion_local_ipv4(ntohl(((struct sockaddr_in *)&peer)->sin_addr.s_addr));
    }
#if CONFIG_LWIP_IPV6
    if (peer.ss_family == AF_INET6) {
        const struct in6_addr *address = &((struct sockaddr_in6 *)&peer)->sin6_addr;
        if (IN6_IS_ADDR_V4MAPPED(address)) {
            uint32_t ipv4;
            memcpy(&ipv4, &address->s6_addr[12], sizeof(ipv4));
            return tater_companion_local_ipv4(ntohl(ipv4));
        }
        return IN6_IS_ADDR_LOOPBACK(address) || IN6_IS_ADDR_LINKLOCAL(address) ||
            (address->s6_addr[0] & 0xfe) == 0xfc;
    }
#endif
    return false;
}

static esp_err_t error_reply(httpd_req_t *request, const char *status, const char *error)
{
    portENTER_CRITICAL(&s_stats_lock);
    s_stats.http_errors++;
    portEXIT_CRITICAL(&s_stats_lock);
    httpd_resp_set_status(request, status);
    httpd_resp_set_type(request, "application/json");
    httpd_resp_set_hdr(request, "Connection", "close");
    cJSON *body = cJSON_CreateObject();
    cJSON_AddBoolToObject(body, "accepted", false);
    cJSON_AddStringToObject(body, "error", error);
    char *encoded = cJSON_PrintUnformatted(body);
    httpd_resp_sendstr(request, encoded ? encoded : "{}");
    cJSON_free(encoded);
    cJSON_Delete(body);
    return ESP_FAIL; /* Close rather than reusing a connection with an unread body. */
}

static esp_err_t get_capabilities(httpd_req_t *request)
{
    count_request();
    if (!local_request(request)) return error_reply(request, "403 Forbidden", "LAN clients only");
    if (request->method != HTTP_GET) return error_reply(request, "405 Method Not Allowed", "Use GET");
    cJSON *body = capabilities(NULL);
    char *encoded = cJSON_PrintUnformatted(body);
    httpd_resp_set_type(request, "application/json");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    esp_err_t result = encoded ? httpd_resp_sendstr(request, encoded) : ESP_ERR_NO_MEM;
    cJSON_free(encoded);
    cJSON_Delete(body);
    return result;
}

static esp_err_t receive_notification(httpd_req_t *request)
{
    count_request();
    if (!local_request(request)) return error_reply(request, "403 Forbidden", "LAN clients only");
    if (request->method != HTTP_POST && request->method != HTTP_PUT) {
        return error_reply(request, "405 Method Not Allowed", "Use POST or PUT");
    }
    if (tater_ota_is_running()) return error_reply(request, "503 Service Unavailable", "Firmware update in progress");
    if (!request->content_len || request->content_len > TATER_COMPANION_MAX_BODY_BYTES) {
        return error_reply(request, "413 Payload Too Large", "Notification exceeds display limits");
    }
    char *body = heap_caps_malloc(request->content_len + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!body) return error_reply(request, "503 Service Unavailable", "Display memory unavailable");
    size_t received = 0;
    while (received < request->content_len) {
        int count = httpd_req_recv(request, body + received, request->content_len - received);
        if (count <= 0) {
            free(body);
            return error_reply(request, "408 Request Timeout", "Incomplete notification");
        }
        received += (size_t)count;
    }
    body[received] = '\0';
    if (memchr(body, '\0', received)) {
        free(body);
        return error_reply(request, "400 Bad Request", "Invalid notification JSON");
    }
    cJSON *json = cJSON_ParseWithLengthOpts(body, received + 1, NULL, true);
    free(body);
    tater_companion_notice_t notice;
    if (!tater_companion_parse_notice(json, &notice)) {
        cJSON_Delete(json);
        return error_reply(request, "400 Bad Request", "Invalid notification payload");
    }
    uint8_t *image = NULL;
    size_t image_size = 0;
    if (notice.image_data_b64[0]) {
        int decoded = mbedtls_base64_decode(NULL, 0, &image_size,
            (const unsigned char *)notice.image_data_b64, strlen(notice.image_data_b64));
        if (decoded != MBEDTLS_ERR_BASE64_BUFFER_TOO_SMALL || !image_size || image_size > TATER_COMPANION_MAX_IMAGE_BYTES) {
            cJSON_Delete(json);
            return error_reply(request, "400 Bad Request", "Invalid notification image");
        }
        image = heap_caps_malloc(image_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!image) {
            cJSON_Delete(json);
            return error_reply(request, "503 Service Unavailable", "Image memory unavailable");
        }
        decoded = mbedtls_base64_decode(image, image_size, &image_size,
            (const unsigned char *)notice.image_data_b64, strlen(notice.image_data_b64));
        if (decoded != 0) {
            free(image);
            cJSON_Delete(json);
            return error_reply(request, "400 Bad Request", "Invalid notification image");
        }
    }
    bool image_shown = false;
    esp_err_t result = s_callback(&notice, image, image_size, &image_shown);
    free(image);
    if (result != ESP_OK) {
        cJSON_Delete(json);
        return error_reply(request, "503 Service Unavailable", "Display is busy");
    }
    portENTER_CRITICAL(&s_stats_lock);
    s_stats.accepted++;
    s_stats.images_shown += image_shown;
    s_stats.image_errors += image_size && !image_shown;
    strlcpy(s_stats.last_event_id, notice.event_id, sizeof(s_stats.last_event_id));
    portEXIT_CRITICAL(&s_stats_lock);
    char response[160];
    snprintf(response, sizeof(response), "{\"accepted\":true,\"ttl_ms\":%lu,\"image_shown\":%s}",
        (unsigned long)notice.ttl_ms, image_shown ? "true" : "false");
    ESP_LOGI(TAG, "notification accepted source=%s event=%s image=%s", notice.source_id, notice.event_id,
        image_shown ? "shown" : image_size ? "text fallback" : "none");
    cJSON_Delete(json);
    httpd_resp_set_type(request, "application/json");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    return httpd_resp_sendstr(request, response);
}

static void discovery_task(void *argument)
{
    (void)argument;
    char buffer[1024];
    while (true) {
        struct sockaddr_in peer;
        socklen_t size = sizeof(peer);
        ssize_t count = recvfrom(s_discovery_fd, buffer, sizeof(buffer) - 1, 0, (struct sockaddr *)&peer, &size);
        if (count <= 0) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        if (!tater_companion_local_ipv4(ntohl(peer.sin_addr.s_addr))) continue;
        if (memchr(buffer, '\0', (size_t)count)) continue;
        buffer[count] = '\0';
        cJSON *probe = cJSON_ParseWithLengthOpts(buffer, (size_t)count + 1, NULL, true);
        const char *request_id;
        if (tater_companion_discovery_request(probe, &request_id)) {
            cJSON *reply = capabilities(request_id);
            char *encoded = cJSON_PrintUnformatted(reply);
            if (encoded && sendto(s_discovery_fd, encoded, strlen(encoded), 0, (struct sockaddr *)&peer, size) >= 0) {
                portENTER_CRITICAL(&s_stats_lock);
                s_stats.announcements++;
                portEXIT_CRITICAL(&s_stats_lock);
            }
            cJSON_free(encoded);
            cJSON_Delete(reply);
        }
        cJSON_Delete(probe);
    }
}

esp_err_t tater_s3_box_companion_start(tater_companion_notice_callback_t callback)
{
    if (s_server) return ESP_OK;
    if (!callback) return ESP_ERR_INVALID_ARG;
    int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (fd < 0) return ESP_FAIL;
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_port = htons(TATER_COMPANION_DISPLAY_PORT), .sin_addr.s_addr = htonl(INADDR_ANY)};
    if (bind(fd, (struct sockaddr *)&address, sizeof(address)) != 0) {
        close(fd);
        return ESP_FAIL;
    }
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = TATER_COMPANION_DISPLAY_PORT;
    config.ctrl_port = TATER_COMPANION_DISPLAY_PORT + 1;
    config.task_caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
    config.stack_size = 8192;
    config.core_id = 0;
    config.max_open_sockets = 2;
    config.lru_purge_enable = true;
    config.recv_wait_timeout = 5;
    config.send_wait_timeout = 5;
    config.open_fn = connection_opened;
    esp_err_t result = httpd_start(&s_server, &config);
    if (result != ESP_OK) {
        close(fd);
        return result;
    }
    s_callback = callback;
    const httpd_uri_t caps = {.uri = "/v1/capabilities", .method = HTTP_ANY, .handler = get_capabilities};
    const httpd_uri_t notices = {.uri = "/v1/notifications", .method = HTTP_ANY, .handler = receive_notification};
    result = httpd_register_uri_handler(s_server, &caps);
    if (result == ESP_OK) result = httpd_register_uri_handler(s_server, &notices);
    s_discovery_fd = fd;
    if (result == ESP_OK && xTaskCreatePinnedToCoreWithCaps(discovery_task, "companion_discover", 4096, NULL, 3, NULL, 0,
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) != pdPASS) result = ESP_ERR_NO_MEM;
    if (result != ESP_OK) {
        httpd_stop(s_server);
        s_server = NULL;
        close(fd);
        s_discovery_fd = -1;
        return result;
    }
    mdns_txt_item_t txt[] = {
        {"path", "/v1"}, {"id", tater_protocol_device_id()}, {"name", tater_protocol_device_name()},
        {"room", tater_protocol_room()}, {"board", TATER_BOARD_ID}, {"protocol", "1"}, {"notifications", "1"},
    };
    /* UDP discovery remains available when another mDNS service owns startup. */
    (void)mdns_service_add(NULL, "_tater-display", "_tcp", TATER_COMPANION_DISPLAY_PORT, txt, sizeof(txt) / sizeof(txt[0]));
    ESP_LOGI(TAG, "notification receiver listening on TCP/UDP %d", TATER_COMPANION_DISPLAY_PORT);
    return ESP_OK;
}

void tater_s3_box_companion_append_status(cJSON *status)
{
    companion_stats_t snapshot;
    portENTER_CRITICAL(&s_stats_lock);
    snapshot = s_stats;
    portEXIT_CRITICAL(&s_stats_lock);
    cJSON *display = cJSON_AddObjectToObject(status, "display");
    cJSON_AddBoolToObject(display, "companion_notifications_ready", s_server != NULL);
    cJSON_AddNumberToObject(display, "companion_port", TATER_COMPANION_DISPLAY_PORT);
    cJSON_AddNumberToObject(display, "notifications_received", snapshot.accepted);
    cJSON_AddNumberToObject(display, "notification_images_shown", snapshot.images_shown);
    cJSON_AddNumberToObject(display, "notification_image_fallbacks", snapshot.image_errors);
    cJSON_AddNumberToObject(display, "discovery_announcements", snapshot.announcements);
    cJSON_AddNumberToObject(display, "http_connections", snapshot.http_connections);
    cJSON_AddNumberToObject(display, "http_requests", snapshot.http_requests);
    cJSON_AddNumberToObject(display, "http_errors", snapshot.http_errors);
    unsigned sockets = 0;
    for (int fd = LWIP_SOCKET_OFFSET; fd < FD_SETSIZE; ++fd) {
        int type;
        socklen_t size = sizeof(type);
        if (getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &size) == 0) sockets++;
    }
    cJSON_AddNumberToObject(display, "network_sockets", sockets);
    cJSON_AddNumberToObject(display, "network_socket_limit", CONFIG_LWIP_MAX_SOCKETS);
    cJSON_AddStringToObject(display, "last_event_id", snapshot.last_event_id);
}

#endif
