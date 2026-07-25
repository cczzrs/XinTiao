#include <ctype.h>
#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include "esp_err.h"
#include "esp_log.h"
#include "nvs_flash.h"

#include "uart_token.h"
#include "web_server.h"
#include "wifi_manager.h"

static const char *TAG = "xintiao";

static bool pairing_pin_is_configured(void)
{
    if (strlen(CONFIG_XINTIAO_PAIRING_PIN) != 6 ||
        strcmp(CONFIG_XINTIAO_PAIRING_PIN, "000000") == 0) {
        return false;
    }
    for (size_t index = 0; index < 6; ++index) {
        if (!isdigit((unsigned char)CONFIG_XINTIAO_PAIRING_PIN[index])) {
            return false;
        }
    }
    return true;
}

static bool identifier_is_safe(const char *value, bool allow_underscore_and_dot)
{
    size_t length = strlen(value);
    if (length == 0 || length > 63 ||
        !isalnum((unsigned char)value[0]) ||
        !isalnum((unsigned char)value[length - 1])) {
        return false;
    }

    for (size_t index = 1; index + 1 < length; ++index) {
        unsigned char character = (unsigned char)value[index];
        if (!isalnum(character) &&
            character != '-' &&
            !(allow_underscore_and_dot && (character == '_' || character == '.'))) {
            return false;
        }
    }
    return true;
}

static bool configuration_is_valid(void)
{
    size_t ap_password_length = strlen(CONFIG_XINTIAO_AP_PASSWORD);
    if (ap_password_length < 8 ||
        ap_password_length > 63 ||
        strcmp(CONFIG_XINTIAO_AP_PASSWORD, "CHANGE_ME_AP") == 0) {
        ESP_LOGE(TAG,
                 "Configure an 8..63 character SoftAP password with menuconfig");
        return false;
    }

    if (!pairing_pin_is_configured()) {
        ESP_LOGE(TAG,
                 "Configure a non-default six-digit pairing PIN with menuconfig");
        return false;
    }

    if (!identifier_is_safe(CONFIG_XINTIAO_MDNS_HOSTNAME, false)) {
        ESP_LOGE(TAG, "mDNS hostname must contain only letters, digits, and interior hyphens");
        return false;
    }

    if (!identifier_is_safe(CONFIG_XINTIAO_DEVICE_ID, true)) {
        ESP_LOGE(TAG, "Device ID contains an unsafe character");
        return false;
    }

    if (CONFIG_XINTIAO_HEARTBEAT_INTERVAL_MS >= CONFIG_XINTIAO_LEASE_TIMEOUT_MS) {
        ESP_LOGE(TAG, "Heartbeat interval must be shorter than the lease timeout");
        return false;
    }

    return true;
}

void app_main(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    if (!configuration_is_valid()) {
        ESP_LOGE(TAG, "Configuration invalid; browser control service was not started");
        return;
    }

    ESP_ERROR_CHECK(uart_token_init());
    ESP_ERROR_CHECK(wifi_manager_init());
    ESP_ERROR_CHECK(web_server_start());

    ESP_LOGI(TAG,
             "XINTIAO browser control started; heartbeat does not directly enable motors");
}
