#include "time_sync.h"

#include <time.h>

#include "freertos/FreeRTOS.h"

#include "esp_log.h"
#include "esp_netif_sntp.h"

#define EARLIEST_VALID_UNIX_TIME 1704067200LL /* 2024-01-01 00:00:00 UTC */

static const char *TAG = "xintiao_time";

esp_err_t time_sync_init(void)
{
    esp_sntp_config_t config = ESP_NETIF_SNTP_DEFAULT_CONFIG(CONFIG_XINTIAO_SNTP_SERVER);
    esp_err_t err = esp_netif_sntp_init(&config);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "SNTP started with server '%s'", CONFIG_XINTIAO_SNTP_SERVER);
    }
    return err;
}

esp_err_t time_sync_wait(void)
{
    time_t now = time(NULL);
    if ((int64_t)now >= EARLIEST_VALID_UNIX_TIME) {
        return ESP_OK;
    }

    ESP_LOGI(TAG, "Waiting for system time before HTTPS certificate validation...");
    esp_err_t err = esp_netif_sntp_sync_wait(
        pdMS_TO_TICKS(CONFIG_XINTIAO_SNTP_TIMEOUT_MS));
    if (err != ESP_OK) {
        return err;
    }

    now = time(NULL);
    if ((int64_t)now < EARLIEST_VALID_UNIX_TIME) {
        return ESP_ERR_INVALID_STATE;
    }

    ESP_LOGI(TAG, "System time synchronized");
    return ESP_OK;
}
