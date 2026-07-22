#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "esp_err.h"
#include "esp_log.h"
#include "esp_random.h"
#include "nvs_flash.h"

#include "heartbeat_client.h"
#include "time_sync.h"
#include "uart_token.h"
#include "wifi_manager.h"

static const char *TAG = "xintiao";

static bool configuration_is_valid(void)
{
    if (CONFIG_XINTIAO_WIFI_SSID[0] == '\0' ||
        strcmp(CONFIG_XINTIAO_WIFI_SSID, "CHANGE_ME") == 0) {
        ESP_LOGE(TAG, "Wi-Fi SSID is not configured; run 'pio run -t menuconfig'");
        return false;
    }

    if (strncmp(CONFIG_XINTIAO_HEARTBEAT_URL, "https://", 8) != 0 ||
        strstr(CONFIG_XINTIAO_HEARTBEAT_URL, "example.com") != NULL) {
        ESP_LOGE(TAG, "A real HTTPS heartbeat URL must be configured");
        return false;
    }

    return true;
}

static void token_sync_task(void *argument)
{
    (void)argument;

    char token[CONFIG_XINTIAO_TOKEN_MAX_LEN + 1];
    uint32_t sequence = esp_random();
    if (sequence == 0) {
        sequence = 1;
    }

    for (;;) {
        ESP_LOGI(TAG, "Waiting for Wi-Fi...");
        wifi_manager_wait_connected();

        esp_err_t err = time_sync_wait();
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "System time synchronization failed: %s", esp_err_to_name(err));
            vTaskDelay(pdMS_TO_TICKS(CONFIG_XINTIAO_ERROR_RETRY_MS));
            continue;
        }

        size_t token_length = 0;
        err = heartbeat_client_fetch_token(token, sizeof(token), &token_length);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Heartbeat fetch failed: %s", esp_err_to_name(err));
            vTaskDelay(pdMS_TO_TICKS(CONFIG_XINTIAO_ERROR_RETRY_MS));
            continue;
        }

        uint32_t current_sequence = sequence++;
        if (sequence == 0) {
            sequence = 1;
        }

        ESP_LOGI(TAG, "Heartbeat accepted (token length=%u), synchronizing UART sequence=%lu",
                 (unsigned)token_length, (unsigned long)current_sequence);

        err = uart_token_send(current_sequence, token, token_length);
        memset(token, 0, sizeof(token));

        if (err == ESP_OK) {
            ESP_LOGI(TAG, "Token synchronization completed, sequence=%lu",
                     (unsigned long)current_sequence);
            vTaskDelay(pdMS_TO_TICKS(CONFIG_XINTIAO_HEARTBEAT_INTERVAL_MS));
        } else {
            ESP_LOGW(TAG, "STM32 did not confirm sequence=%lu: %s",
                     (unsigned long)current_sequence, esp_err_to_name(err));
            vTaskDelay(pdMS_TO_TICKS(CONFIG_XINTIAO_ERROR_RETRY_MS));
        }
    }
}

void app_main(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    ESP_ERROR_CHECK(uart_token_init());

    if (!configuration_is_valid()) {
        ESP_LOGE(TAG, "Configuration invalid; synchronization task was not started");
        return;
    }

    ESP_ERROR_CHECK(wifi_manager_init());
    ESP_ERROR_CHECK(time_sync_init());

    BaseType_t created = xTaskCreate(token_sync_task,
                                     "token_sync",
                                     CONFIG_XINTIAO_SYNC_TASK_STACK_SIZE,
                                     NULL,
                                     5,
                                     NULL);
    if (created != pdPASS) {
        ESP_LOGE(TAG, "Failed to create token synchronization task");
        abort();
    }
}
