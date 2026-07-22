#include "heartbeat_client.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"

typedef struct {
    char *buffer;
    size_t capacity;
    size_t length;
    bool overflow;
} http_response_t;

static const char *TAG = "xintiao_https";

static esp_err_t http_event_handler(esp_http_client_event_t *event)
{
    http_response_t *response = event->user_data;

    if (event->event_id != HTTP_EVENT_ON_DATA || event->data_len <= 0) {
        return ESP_OK;
    }

    size_t incoming = (size_t)event->data_len;
    if (response->length + incoming >= response->capacity) {
        response->overflow = true;
        return ESP_OK;
    }

    memcpy(response->buffer + response->length, event->data, incoming);
    response->length += incoming;
    response->buffer[response->length] = '\0';
    return ESP_OK;
}

static const cJSON *find_token_item(const cJSON *root)
{
    const cJSON *token = cJSON_GetObjectItemCaseSensitive(root, "token");
    if (cJSON_IsString(token)) {
        return token;
    }

    const cJSON *data = cJSON_GetObjectItemCaseSensitive(root, "data");
    if (cJSON_IsObject(data)) {
        token = cJSON_GetObjectItemCaseSensitive(data, "token");
        if (cJSON_IsString(token)) {
            return token;
        }
    }

    return NULL;
}

static bool token_is_safe_ascii(const char *token, size_t length)
{
    for (size_t index = 0; index < length; ++index) {
        unsigned char value = (unsigned char)token[index];
        if (value < 0x21U || value > 0x7eU) {
            return false;
        }
    }
    return true;
}

static esp_err_t parse_token(const char *json,
                             size_t json_length,
                             char *token,
                             size_t token_capacity,
                             size_t *token_length)
{
    cJSON *root = cJSON_ParseWithLength(json, json_length);
    if (root == NULL) {
        ESP_LOGE(TAG, "Heartbeat response is not valid JSON");
        return ESP_ERR_INVALID_RESPONSE;
    }

    const cJSON *item = find_token_item(root);
    if (item == NULL || item->valuestring == NULL) {
        ESP_LOGE(TAG, "Heartbeat JSON does not contain a string token");
        cJSON_Delete(root);
        return ESP_ERR_NOT_FOUND;
    }

    size_t length = strlen(item->valuestring);
    if (length == 0 || length >= token_capacity || !token_is_safe_ascii(item->valuestring, length)) {
        ESP_LOGE(TAG, "Heartbeat token has an invalid length or character");
        cJSON_Delete(root);
        return ESP_ERR_INVALID_SIZE;
    }

    memcpy(token, item->valuestring, length + 1U);
    *token_length = length;
    cJSON_Delete(root);
    return ESP_OK;
}

esp_err_t heartbeat_client_fetch_token(char *token,
                                       size_t token_capacity,
                                       size_t *token_length)
{
    if (token == NULL || token_capacity < 2 || token_length == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    *token_length = 0;
    token[0] = '\0';

    char *response_buffer = calloc(1, CONFIG_XINTIAO_HTTP_RESPONSE_MAX_LEN + 1U);
    if (response_buffer == NULL) {
        return ESP_ERR_NO_MEM;
    }
    http_response_t response = {
        .buffer = response_buffer,
        .capacity = CONFIG_XINTIAO_HTTP_RESPONSE_MAX_LEN + 1U,
    };

    esp_http_client_config_t config = {
        .url = CONFIG_XINTIAO_HEARTBEAT_URL,
        .event_handler = http_event_handler,
        .user_data = &response,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = CONFIG_XINTIAO_HTTP_TIMEOUT_MS,
        .buffer_size = 1024,
        .buffer_size_tx = 512,
        .keep_alive_enable = true,
        .disable_auto_redirect = true,
    };

    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (client == NULL) {
        free(response_buffer);
        return ESP_ERR_NO_MEM;
    }

    esp_http_client_set_method(client, HTTP_METHOD_GET);
    esp_http_client_set_header(client, "Accept", "application/json");
    esp_http_client_set_header(client, "Accept-Encoding", "identity");
    esp_http_client_set_header(client, "User-Agent", "XINTIAO-XIAO-ESP32S3/1.0");

    if (CONFIG_XINTIAO_DEVICE_ID[0] != '\0') {
        esp_http_client_set_header(client, "X-Device-ID", CONFIG_XINTIAO_DEVICE_ID);
    }
    if (CONFIG_XINTIAO_API_KEY[0] != '\0') {
        esp_http_client_set_header(client, "X-API-Key", CONFIG_XINTIAO_API_KEY);
    }

    esp_err_t err = esp_http_client_perform(client);
    int status_code = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "HTTPS request failed: %s", esp_err_to_name(err));
        free(response_buffer);
        return err;
    }
    if (status_code < 200 || status_code >= 300) {
        ESP_LOGE(TAG, "Heartbeat server returned HTTP %d", status_code);
        free(response_buffer);
        return ESP_ERR_INVALID_RESPONSE;
    }
    if (response.overflow) {
        ESP_LOGE(TAG, "Heartbeat response exceeds %d bytes",
                 CONFIG_XINTIAO_HTTP_RESPONSE_MAX_LEN);
        free(response_buffer);
        return ESP_ERR_INVALID_SIZE;
    }
    if (response.length == 0) {
        ESP_LOGE(TAG, "Heartbeat server returned an empty response");
        free(response_buffer);
        return ESP_ERR_INVALID_RESPONSE;
    }

    err = parse_token(response.buffer,
                      response.length,
                      token,
                      token_capacity,
                      token_length);
    memset(response_buffer, 0, response.length);
    free(response_buffer);
    return err;
}
