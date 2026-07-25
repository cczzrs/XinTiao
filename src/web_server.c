#include "web_server.h"

#include <ctype.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "driver/gpio.h"
#include "esp_check.h"
#include "esp_https_server.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "mdns.h"
#include "mbedtls/base64.h"
#include "cJSON.h"

#include "device_tls_credentials.h"
#include "uart_token.h"
#include "web_ui.h"
#include "wifi_manager.h"

typedef enum {
    SESSION_IDLE = 0,
    SESSION_PAIR_PENDING,
    SESSION_PAIR_SYNCING,
    SESSION_ACTIVE,
} session_state_t;

typedef struct {
    SemaphoreHandle_t mutex;
    httpd_handle_t server;
    session_state_t state;
    int ws_fd;
    uint32_t last_client_sequence;
    uint32_t next_uart_sequence;
    uint8_t pin_failures;
    int64_t lockout_until_us;
    int64_t pair_deadline_us;
    int64_t session_started_us;
    int64_t last_heartbeat_us;
    uint64_t session_id;
    char token[44];
    uint8_t uart_failures;
    bool stm32_online;
    bool stopped;
} control_state_t;

static const char *TAG = "xintiao_web";
static control_state_t s_control = {
    .ws_fd = -1,
};

static const char *session_state_name(session_state_t state)
{
    switch (state) {
    case SESSION_PAIR_PENDING:
        return "PAIR_PENDING";
    case SESSION_PAIR_SYNCING:
        return "PAIR_SYNCING";
    case SESSION_ACTIVE:
        return "ACTIVE";
    default:
        return "IDLE";
    }
}

static uint32_t next_uart_sequence_locked(void)
{
    uint32_t value = s_control.next_uart_sequence++;
    if (s_control.next_uart_sequence == 0) {
        s_control.next_uart_sequence = 1;
    }
    return value;
}

static esp_err_t send_ws_text_fd(int fd, const char *text)
{
    if (s_control.server == NULL || fd < 0 || text == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    httpd_ws_frame_t frame = {
        .final = true,
        .fragmented = false,
        .type = HTTPD_WS_TYPE_TEXT,
        .payload = (uint8_t *)text,
        .len = strlen(text),
    };
    return httpd_ws_send_frame_async(s_control.server, fd, &frame);
}

static void send_error(int fd, const char *code)
{
    char json[128];
    int length = snprintf(json,
                          sizeof(json),
                          "{\"v\":1,\"type\":\"ERROR\",\"code\":\"%s\"}",
                          code);
    if (length > 0 && length < (int)sizeof(json)) {
        send_ws_text_fd(fd, json);
    }
}

static void send_session_expired(int fd, const char *reason)
{
    char json[160];
    int length = snprintf(json,
                          sizeof(json),
                          "{\"v\":1,\"type\":\"SESSION_EXPIRED\",\"reason\":\"%s\"}",
                          reason);
    if (length > 0 && length < (int)sizeof(json)) {
        send_ws_text_fd(fd, json);
    }
}

static bool pin_is_valid_format(const char *pin)
{
    if (pin == NULL || strlen(pin) != 6) {
        return false;
    }
    for (size_t index = 0; index < 6; ++index) {
        if (!isdigit((unsigned char)pin[index])) {
            return false;
        }
    }
    return true;
}

static bool pin_matches(const char *pin)
{
    if (!pin_is_valid_format(pin)) {
        return false;
    }

    unsigned difference = 0;
    for (size_t index = 0; index < 6; ++index) {
        difference |= (unsigned)((uint8_t)pin[index] ^
                                 (uint8_t)CONFIG_XINTIAO_PAIRING_PIN[index]);
    }
    return difference == 0;
}

static bool parse_session_id(const char *text, uint64_t *session_id)
{
    if (text == NULL || session_id == NULL || strlen(text) != 16) {
        return false;
    }

    uint64_t value = 0;
    for (size_t index = 0; index < 16; ++index) {
        char character = text[index];
        uint8_t nibble;
        if (character >= '0' && character <= '9') {
            nibble = (uint8_t)(character - '0');
        } else if (character >= 'a' && character <= 'f') {
            nibble = (uint8_t)(character - 'a' + 10);
        } else if (character >= 'A' && character <= 'F') {
            nibble = (uint8_t)(character - 'A' + 10);
        } else {
            return false;
        }
        value = (value << 4U) | nibble;
    }

    if (value == 0) {
        return false;
    }
    *session_id = value;
    return true;
}

static bool generate_token_and_session(char token[44], uint64_t *session_id)
{
    uint8_t random_bytes[32];
    size_t encoded_length = 0;
    esp_fill_random(random_bytes, sizeof(random_bytes));

    unsigned char encoded[48] = {0};
    if (mbedtls_base64_encode(encoded,
                              sizeof(encoded),
                              &encoded_length,
                              random_bytes,
                              sizeof(random_bytes)) != 0 ||
        encoded_length != 44) {
        memset(random_bytes, 0, sizeof(random_bytes));
        return false;
    }

    for (size_t index = 0; index < encoded_length; ++index) {
        if (encoded[index] == '+') {
            encoded[index] = '-';
        } else if (encoded[index] == '/') {
            encoded[index] = '_';
        }
    }
    encoded[43] = '\0';
    memcpy(token, encoded, 44);

    do {
        esp_fill_random(session_id, sizeof(*session_id));
    } while (*session_id == 0);

    memset(encoded, 0, sizeof(encoded));
    memset(random_bytes, 0, sizeof(random_bytes));
    return true;
}

static void clear_session_locked(void)
{
    s_control.state = SESSION_IDLE;
    s_control.pair_deadline_us = 0;
    s_control.session_started_us = 0;
    s_control.last_heartbeat_us = 0;
    s_control.session_id = 0;
    memset(s_control.token, 0, sizeof(s_control.token));
    s_control.uart_failures = 0;
    s_control.stm32_online = false;
    s_control.stopped = false;
}

static void terminate_active_session(bool graceful, const char *reason, int notify_fd)
{
    uint64_t session_id = 0;
    uint32_t uart_sequence = 0;
    bool had_session = false;

    if (xSemaphoreTake(s_control.mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        if (s_control.state == SESSION_ACTIVE) {
            session_id = s_control.session_id;
            uart_sequence = next_uart_sequence_locked();
            had_session = true;
            clear_session_locked();
        }
        xSemaphoreGive(s_control.mutex);
    }

    if (!had_session) {
        return;
    }

    esp_err_t err = graceful
                        ? uart_session_close(uart_sequence, session_id)
                        : uart_lease_expired(uart_sequence, session_id);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "STM32 did not confirm session termination: %s", esp_err_to_name(err));
    }
    if (notify_fd >= 0) {
        send_session_expired(notify_fd, reason);
    }
    ESP_LOGW(TAG, "Control session ended: %s", reason);
}

static bool message_sequence_is_new(int fd, uint32_t sequence)
{
    bool valid = false;
    if (xSemaphoreTake(s_control.mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        if (s_control.ws_fd == fd && sequence > s_control.last_client_sequence) {
            s_control.last_client_sequence = sequence;
            valid = true;
        }
        xSemaphoreGive(s_control.mutex);
    }
    return valid;
}

static bool message_session_matches(int fd, uint64_t session_id)
{
    bool matches = false;
    if (xSemaphoreTake(s_control.mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        matches = s_control.ws_fd == fd &&
                  s_control.state == SESSION_ACTIVE &&
                  s_control.session_id == session_id;
        xSemaphoreGive(s_control.mutex);
    }
    return matches;
}

static void handle_pair_request(int fd, uint32_t sequence, const cJSON *root)
{
    const cJSON *pin_item = cJSON_GetObjectItemCaseSensitive(root, "pin");
    const char *pin = cJSON_IsString(pin_item) ? pin_item->valuestring : NULL;
    int64_t now = esp_timer_get_time();
    const char *error = NULL;

    if (xSemaphoreTake(s_control.mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
        send_error(fd, "BUSY");
        return;
    }

    if (s_control.ws_fd != fd) {
        error = "DEVICE_BUSY";
    } else if (s_control.lockout_until_us > now) {
        error = "PAIRING_LOCKED";
    } else if (s_control.state != SESSION_IDLE) {
        error = "SESSION_BUSY";
    } else if (!pin_matches(pin)) {
        ++s_control.pin_failures;
        if (s_control.pin_failures >= 3) {
            s_control.pin_failures = 0;
            s_control.lockout_until_us =
                now + (int64_t)CONFIG_XINTIAO_PAIRING_LOCKOUT_MS * 1000LL;
            error = "PAIRING_LOCKED";
        } else {
            error = "BAD_PIN";
        }
    } else {
        s_control.pin_failures = 0;
        s_control.lockout_until_us = 0;
        s_control.state = SESSION_PAIR_PENDING;
        s_control.pair_deadline_us =
            now + (int64_t)CONFIG_XINTIAO_PAIRING_WINDOW_MS * 1000LL;
        s_control.last_client_sequence = sequence;
    }
    xSemaphoreGive(s_control.mutex);

    if (error != NULL) {
        send_error(fd, error);
        return;
    }

    char response[128];
    snprintf(response,
             sizeof(response),
             "{\"v\":1,\"type\":\"PAIR_PENDING\",\"window_ms\":%d}",
             CONFIG_XINTIAO_PAIRING_WINDOW_MS);
    send_ws_text_fd(fd, response);
    ESP_LOGI(TAG, "Pairing request accepted; waiting for physical confirmation");
}

static void handle_heartbeat(int fd, uint32_t sequence, const cJSON *root)
{
    const cJSON *session_item = cJSON_GetObjectItemCaseSensitive(root, "session_id");
    uint64_t session_id = 0;
    if (!cJSON_IsString(session_item) ||
        !parse_session_id(session_item->valuestring, &session_id) ||
        !message_session_matches(fd, session_id)) {
        send_error(fd, "INVALID_SESSION");
        return;
    }

    uint32_t uart_sequence = 0;
    if (xSemaphoreTake(s_control.mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
        send_error(fd, "BUSY");
        return;
    }
    s_control.last_heartbeat_us = esp_timer_get_time();
    uart_sequence = next_uart_sequence_locked();
    xSemaphoreGive(s_control.mutex);

    esp_err_t err = uart_lease_renew(uart_sequence,
                                     session_id,
                                     CONFIG_XINTIAO_LEASE_TIMEOUT_MS);

    bool expire = false;
    bool stm32_online = err == ESP_OK;
    if (xSemaphoreTake(s_control.mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        if (s_control.state == SESSION_ACTIVE && s_control.session_id == session_id) {
            s_control.stm32_online = stm32_online;
            if (stm32_online) {
                s_control.uart_failures = 0;
            } else if (++s_control.uart_failures >= 3) {
                expire = true;
            }
        }
        xSemaphoreGive(s_control.mutex);
    }

    if (expire) {
        terminate_active_session(false, "UART_ACK_FAILED", fd);
        return;
    }

    char response[192];
    snprintf(response,
             sizeof(response),
             "{\"v\":1,\"type\":\"HEARTBEAT_ACK\",\"seq\":%" PRIu32
             ",\"lease_remaining_ms\":%d,\"stm32_online\":%s}",
             sequence,
             CONFIG_XINTIAO_LEASE_TIMEOUT_MS,
             stm32_online ? "true" : "false");
    send_ws_text_fd(fd, response);
}

static void handle_session_close(int fd, const cJSON *root)
{
    const cJSON *session_item = cJSON_GetObjectItemCaseSensitive(root, "session_id");
    uint64_t session_id = 0;
    if (!cJSON_IsString(session_item) ||
        !parse_session_id(session_item->valuestring, &session_id) ||
        !message_session_matches(fd, session_id)) {
        send_error(fd, "INVALID_SESSION");
        return;
    }
    terminate_active_session(true, "BROWSER_CLOSED", fd);
}

static void handle_remote_stop(int fd, const cJSON *root)
{
    const cJSON *session_item = cJSON_GetObjectItemCaseSensitive(root, "session_id");
    uint64_t session_id = 0;
    if (!cJSON_IsString(session_item) ||
        !parse_session_id(session_item->valuestring, &session_id) ||
        !message_session_matches(fd, session_id)) {
        send_error(fd, "INVALID_SESSION");
        return;
    }

    uint32_t uart_sequence = 0;
    if (xSemaphoreTake(s_control.mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        uart_sequence = next_uart_sequence_locked();
        xSemaphoreGive(s_control.mutex);
    } else {
        send_error(fd, "BUSY");
        return;
    }

    esp_err_t err = uart_remote_stop(uart_sequence, session_id);
    bool expire = false;
    if (xSemaphoreTake(s_control.mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        if (s_control.state == SESSION_ACTIVE && s_control.session_id == session_id) {
            s_control.stm32_online = err == ESP_OK;
            s_control.stopped = err == ESP_OK;
            if (err == ESP_OK) {
                s_control.uart_failures = 0;
            } else if (++s_control.uart_failures >= 3) {
                expire = true;
            }
        }
        xSemaphoreGive(s_control.mutex);
    }

    if (expire) {
        terminate_active_session(false, "UART_ACK_FAILED", fd);
    } else if (err == ESP_OK) {
        send_ws_text_fd(fd,
                        "{\"v\":1,\"type\":\"STATUS\",\"state\":\"STOPPED\","
                        "\"stm32_online\":true}");
    } else {
        send_error(fd, "STOP_NOT_ACKNOWLEDGED");
    }
}

static void process_ws_json(int fd, const char *json, size_t length)
{
    cJSON *root = cJSON_ParseWithLength(json, length);
    if (root == NULL || !cJSON_IsObject(root)) {
        cJSON_Delete(root);
        send_error(fd, "INVALID_JSON");
        return;
    }

    const cJSON *version_item = cJSON_GetObjectItemCaseSensitive(root, "v");
    const cJSON *type_item = cJSON_GetObjectItemCaseSensitive(root, "type");
    const cJSON *sequence_item = cJSON_GetObjectItemCaseSensitive(root, "seq");
    double sequence_number = cJSON_IsNumber(sequence_item) ? sequence_item->valuedouble : 0;

    if (!cJSON_IsNumber(version_item) || version_item->valueint != 1 ||
        !cJSON_IsString(type_item) ||
        sequence_number < 1 ||
        sequence_number > UINT32_MAX ||
        sequence_number != (double)(uint32_t)sequence_number) {
        cJSON_Delete(root);
        send_error(fd, "INVALID_MESSAGE");
        return;
    }

    uint32_t sequence = (uint32_t)sequence_number;
    if (!message_sequence_is_new(fd, sequence)) {
        cJSON_Delete(root);
        send_error(fd, "STALE_SEQUENCE");
        return;
    }

    if (strcmp(type_item->valuestring, "PAIR_REQUEST") == 0) {
        handle_pair_request(fd, sequence, root);
    } else if (strcmp(type_item->valuestring, "HEARTBEAT") == 0) {
        handle_heartbeat(fd, sequence, root);
    } else if (strcmp(type_item->valuestring, "SESSION_CLOSE") == 0) {
        handle_session_close(fd, root);
    } else if (strcmp(type_item->valuestring, "REMOTE_STOP") == 0) {
        handle_remote_stop(fd, root);
    } else {
        send_error(fd, "UNKNOWN_TYPE");
    }

    cJSON_Delete(root);
}

static bool origin_is_allowed(httpd_req_t *request)
{
    size_t length = httpd_req_get_hdr_value_len(request, "Origin");
    if (length == 0 || length >= 96) {
        return false;
    }

    char origin[96];
    if (httpd_req_get_hdr_value_str(request, "Origin", origin, sizeof(origin)) != ESP_OK) {
        return false;
    }

    if (strcmp(origin, "https://192.168.4.1") == 0) {
        return true;
    }

    char expected[96];
    snprintf(expected, sizeof(expected), "https://%s.local", CONFIG_XINTIAO_MDNS_HOSTNAME);
    if (strcmp(origin, expected) == 0) {
        return true;
    }

    wifi_manager_status_t wifi;
    wifi_manager_get_status(&wifi);
    snprintf(expected, sizeof(expected), "https://%s", wifi.sta_ip);
    return wifi.sta_connected && strcmp(origin, expected) == 0;
}

static esp_err_t ws_handler(httpd_req_t *request)
{
    int fd = httpd_req_to_sockfd(request);

    if (request->method == HTTP_GET) {
        if (!origin_is_allowed(request)) {
            send_error(fd, "ORIGIN_DENIED");
            httpd_sess_trigger_close(request->handle, fd);
            return ESP_OK;
        }

        bool accepted = false;
        if (xSemaphoreTake(s_control.mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
            if ((s_control.ws_fd < 0 && s_control.state == SESSION_IDLE) ||
                s_control.ws_fd == fd) {
                s_control.ws_fd = fd;
                s_control.last_client_sequence = 0;
                accepted = true;
            }
            xSemaphoreGive(s_control.mutex);
        }

        if (!accepted) {
            send_error(fd, "DEVICE_BUSY");
            httpd_sess_trigger_close(request->handle, fd);
            return ESP_OK;
        }

        send_ws_text_fd(fd,
                        "{\"v\":1,\"type\":\"STATUS\",\"state\":\"IDLE\","
                        "\"stm32_online\":false}");
        ESP_LOGI(TAG, "Browser WebSocket connected");
        return ESP_OK;
    }

    bool is_owner = false;
    if (xSemaphoreTake(s_control.mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        is_owner = s_control.ws_fd == fd;
        xSemaphoreGive(s_control.mutex);
    }
    if (!is_owner) {
        send_error(fd, "DEVICE_BUSY");
        httpd_sess_trigger_close(request->handle, fd);
        return ESP_OK;
    }

    httpd_ws_frame_t frame = {0};
    esp_err_t err = httpd_ws_recv_frame(request, &frame, 0);
    if (err != ESP_OK) {
        return err;
    }

    if (frame.type != HTTPD_WS_TYPE_TEXT) {
        send_error(fd, "TEXT_REQUIRED");
        return ESP_OK;
    }

    if (frame.len == 0 || frame.len > CONFIG_XINTIAO_WS_MAX_FRAME_LEN) {
        send_error(fd, "FRAME_TOO_LARGE");
        return ESP_OK;
    }

    char *payload = calloc(1, frame.len + 1U);
    if (payload == NULL) {
        return ESP_ERR_NO_MEM;
    }
    frame.payload = (uint8_t *)payload;
    err = httpd_ws_recv_frame(request, &frame, frame.len);
    if (err == ESP_OK) {
        process_ws_json(fd, payload, frame.len);
    }
    memset(payload, 0, frame.len);
    free(payload);
    return err;
}

static esp_err_t root_handler(httpd_req_t *request)
{
    httpd_resp_set_type(request, "text/html; charset=utf-8");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    httpd_resp_set_hdr(request, "Content-Security-Policy",
                       "default-src 'self'; script-src 'unsafe-inline'; "
                       "style-src 'unsafe-inline'; connect-src 'self' wss:");
    httpd_resp_set_hdr(request, "X-Content-Type-Options", "nosniff");
    httpd_resp_set_hdr(request, "X-Frame-Options", "DENY");
    return httpd_resp_send(request, g_xintiao_web_ui, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t status_handler(httpd_req_t *request)
{
    wifi_manager_status_t wifi;
    wifi_manager_get_status(&wifi);

    session_state_t state = SESSION_IDLE;
    bool stm32_online = false;
    bool ws_connected = false;
    bool stopped = false;
    int64_t lease_remaining_ms = 0;

    if (xSemaphoreTake(s_control.mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        state = s_control.state;
        stm32_online = s_control.stm32_online;
        ws_connected = s_control.ws_fd >= 0;
        stopped = s_control.stopped;
        if (state == SESSION_ACTIVE) {
            int64_t remaining_us =
                s_control.last_heartbeat_us +
                (int64_t)CONFIG_XINTIAO_LEASE_TIMEOUT_MS * 1000LL -
                esp_timer_get_time();
            lease_remaining_ms = remaining_us > 0 ? remaining_us / 1000LL : 0;
        }
        xSemaphoreGive(s_control.mutex);
    }

    char json[512];
    int length = snprintf(
        json,
        sizeof(json),
        "{\"device_id\":\"%s\",\"ap\":{\"ssid\":\"%s\",\"ip\":\"%s\"},"
        "\"sta\":{\"configured\":%s,\"connected\":%s,\"ip\":\"%s\"},"
        "\"mdns\":\"%s.local\",\"browser_connected\":%s,"
        "\"session_state\":\"%s\",\"stm32_online\":%s,\"lease_remaining_ms\":%" PRId64 "}",
        CONFIG_XINTIAO_DEVICE_ID,
        wifi.ap_ssid,
        wifi.ap_ip,
        wifi.sta_configured ? "true" : "false",
        wifi.sta_connected ? "true" : "false",
        wifi.sta_ip,
        CONFIG_XINTIAO_MDNS_HOSTNAME,
        ws_connected ? "true" : "false",
        state == SESSION_ACTIVE && stopped ? "STOPPED" : session_state_name(state),
        stm32_online ? "true" : "false",
        lease_remaining_ms);
    if (length < 0 || length >= (int)sizeof(json)) {
        return ESP_ERR_INVALID_SIZE;
    }

    httpd_resp_set_type(request, "application/json");
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    return httpd_resp_send(request, json, length);
}

static void server_close_callback(httpd_handle_t server, int fd)
{
    (void)server;
    if (xSemaphoreTake(s_control.mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        if (s_control.ws_fd == fd) {
            s_control.ws_fd = -1;
        }
        xSemaphoreGive(s_control.mutex);
    }
    close(fd);
}

static void confirm_pairing(int fd)
{
    char token[44];
    uint64_t session_id = 0;
    uint32_t uart_sequence = 0;

    if (!generate_token_and_session(token, &session_id)) {
        send_error(fd, "RANDOM_FAILED");
        return;
    }

    if (xSemaphoreTake(s_control.mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
        memset(token, 0, sizeof(token));
        return;
    }
    if (s_control.state != SESSION_PAIR_PENDING || s_control.ws_fd != fd) {
        xSemaphoreGive(s_control.mutex);
        memset(token, 0, sizeof(token));
        return;
    }
    s_control.state = SESSION_PAIR_SYNCING;
    uart_sequence = next_uart_sequence_locked();
    xSemaphoreGive(s_control.mutex);

    esp_err_t err = uart_token_send(uart_sequence, token, strlen(token));
    int64_t now = esp_timer_get_time();
    bool activated = false;

    if (xSemaphoreTake(s_control.mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        if (err == ESP_OK &&
            s_control.state == SESSION_PAIR_SYNCING &&
            s_control.ws_fd == fd) {
            s_control.state = SESSION_ACTIVE;
            s_control.session_id = session_id;
            memcpy(s_control.token, token, sizeof(s_control.token));
            s_control.session_started_us = now;
            s_control.last_heartbeat_us = now;
            s_control.uart_failures = 0;
            s_control.stm32_online = true;
            s_control.stopped = false;
            activated = true;
        } else if (s_control.state == SESSION_PAIR_SYNCING) {
            clear_session_locked();
        }
        xSemaphoreGive(s_control.mutex);
    }

    memset(token, 0, sizeof(token));
    if (!activated) {
        send_error(fd, err == ESP_OK ? "SESSION_CANCELLED" : "STM32_NO_ACK");
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "STM32 did not ACK the session token");
        }
        return;
    }

    char response[224];
    snprintf(response,
             sizeof(response),
             "{\"v\":1,\"type\":\"SESSION_ACTIVE\",\"session_id\":\"%016" PRIx64
             "\",\"heartbeat_ms\":%d,\"lease_ms\":%d,\"session_max_ms\":%d}",
             session_id,
             CONFIG_XINTIAO_HEARTBEAT_INTERVAL_MS,
             CONFIG_XINTIAO_LEASE_TIMEOUT_MS,
             CONFIG_XINTIAO_SESSION_MAX_MS);
    send_ws_text_fd(fd, response);
    ESP_LOGI(TAG, "Browser control session activated; token was not logged");
}

static void session_monitor_task(void *argument)
{
    (void)argument;
    bool button_was_released_after_boot = false;
    bool button_down = false;
    int64_t button_down_since_us = 0;

    for (;;) {
        int level = gpio_get_level(CONFIG_XINTIAO_PAIR_BUTTON_GPIO);
        int64_t now = esp_timer_get_time();

        if (level != 0) {
            button_was_released_after_boot = true;
            if (button_down) {
                int64_t duration_ms = (now - button_down_since_us) / 1000LL;
                button_down = false;
                if (button_was_released_after_boot &&
                    duration_ms >= 50 &&
                    duration_ms <= 2000) {
                    int fd = -1;
                    if (xSemaphoreTake(s_control.mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
                        if (s_control.state == SESSION_PAIR_PENDING &&
                            now <= s_control.pair_deadline_us) {
                            fd = s_control.ws_fd;
                        }
                        xSemaphoreGive(s_control.mutex);
                    }
                    if (fd >= 0) {
                        confirm_pairing(fd);
                    }
                }
            }
        } else if (button_was_released_after_boot && !button_down) {
            button_down = true;
            button_down_since_us = now;
        }

        int pair_timeout_fd = -1;
        int expire_fd = -1;
        const char *expire_reason = NULL;
        if (xSemaphoreTake(s_control.mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
            if (s_control.state == SESSION_PAIR_PENDING &&
                (s_control.ws_fd < 0 || now > s_control.pair_deadline_us)) {
                pair_timeout_fd = s_control.ws_fd;
                clear_session_locked();
            } else if (s_control.state == SESSION_ACTIVE) {
                if (s_control.ws_fd < 0) {
                    expire_reason = "SOCKET_CLOSED";
                } else if ((now - s_control.session_started_us) >
                           (int64_t)CONFIG_XINTIAO_SESSION_MAX_MS * 1000LL) {
                    expire_fd = s_control.ws_fd;
                    expire_reason = "SESSION_MAX";
                } else if ((now - s_control.last_heartbeat_us) >
                           (int64_t)CONFIG_XINTIAO_LEASE_TIMEOUT_MS * 1000LL) {
                    expire_fd = s_control.ws_fd;
                    expire_reason = "HEARTBEAT_TIMEOUT";
                }
            }
            xSemaphoreGive(s_control.mutex);
        }

        if (pair_timeout_fd >= 0) {
            send_error(pair_timeout_fd, "PAIR_TIMEOUT");
        }
        if (expire_reason != NULL) {
            terminate_active_session(false, expire_reason, expire_fd);
        }

        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

static esp_err_t start_mdns(void)
{
    ESP_RETURN_ON_ERROR(mdns_init(), TAG, "mDNS initialization failed");
    ESP_RETURN_ON_ERROR(mdns_hostname_set(CONFIG_XINTIAO_MDNS_HOSTNAME),
                        TAG,
                        "mDNS hostname failed");
    ESP_RETURN_ON_ERROR(mdns_instance_name_set("XINTIAO browser control"),
                        TAG,
                        "mDNS instance name failed");
    ESP_RETURN_ON_ERROR(mdns_service_add("XINTIAO HTTPS",
                                         "_https",
                                         "_tcp",
                                         443,
                                         NULL,
                                         0),
                        TAG,
                        "mDNS HTTPS service failed");
    ESP_RETURN_ON_ERROR(mdns_service_add("XINTIAO control",
                                         "_xintiao",
                                         "_tcp",
                                         443,
                                         NULL,
                                         0),
                        TAG,
                        "mDNS control service failed");
    return ESP_OK;
}

esp_err_t web_server_start(void)
{
    s_control.mutex = xSemaphoreCreateMutex();
    if (s_control.mutex == NULL) {
        return ESP_ERR_NO_MEM;
    }
    s_control.next_uart_sequence = esp_random();
    if (s_control.next_uart_sequence == 0) {
        s_control.next_uart_sequence = 1;
    }

    gpio_config_t button_config = {
        .pin_bit_mask = 1ULL << CONFIG_XINTIAO_PAIR_BUTTON_GPIO,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&button_config), TAG, "pair button configuration failed");

    httpd_ssl_config_t config = HTTPD_SSL_CONFIG_DEFAULT();
    config.httpd.stack_size = 14336;
    config.httpd.max_open_sockets = 4;
    config.httpd.max_uri_handlers = 4;
    config.httpd.lru_purge_enable = true;
    config.httpd.close_fn = server_close_callback;
    config.port_secure = 443;
    config.servercert = g_xintiao_device_cert_pem;
    config.servercert_len = sizeof(g_xintiao_device_cert_pem);
    config.prvtkey_pem = g_xintiao_device_key_pem;
    config.prvtkey_len = sizeof(g_xintiao_device_key_pem);

    ESP_RETURN_ON_ERROR(httpd_ssl_start(&s_control.server, &config),
                        TAG,
                        "HTTPS server start failed");

    const httpd_uri_t root_uri = {
        .uri = "/",
        .method = HTTP_GET,
        .handler = root_handler,
    };
    const httpd_uri_t status_uri = {
        .uri = "/api/status",
        .method = HTTP_GET,
        .handler = status_handler,
    };
    const httpd_uri_t ws_uri = {
        .uri = "/ws",
        .method = HTTP_GET,
        .handler = ws_handler,
        .is_websocket = true,
        .handle_ws_control_frames = false,
    };
    ESP_RETURN_ON_ERROR(httpd_register_uri_handler(s_control.server, &root_uri),
                        TAG,
                        "register root URI failed");
    ESP_RETURN_ON_ERROR(httpd_register_uri_handler(s_control.server, &status_uri),
                        TAG,
                        "register status URI failed");
    ESP_RETURN_ON_ERROR(httpd_register_uri_handler(s_control.server, &ws_uri),
                        TAG,
                        "register WebSocket URI failed");

    ESP_RETURN_ON_ERROR(start_mdns(), TAG, "mDNS service start failed");

    BaseType_t created = xTaskCreate(session_monitor_task,
                                     "session_monitor",
                                     6144,
                                     NULL,
                                     7,
                                     NULL);
    if (created != pdPASS) {
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG,
             "Browser control ready at https://%s.local and https://192.168.4.1",
             CONFIG_XINTIAO_MDNS_HOSTNAME);
    return ESP_OK;
}
