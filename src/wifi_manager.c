#include "wifi_manager.h"

#include <stdint.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/timers.h"

#include "esp_check.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "lwip/inet.h"

#define WIFI_RECONNECT_MIN_MS 1000U
#define WIFI_RECONNECT_MAX_MS 30000U

static const char *TAG = "xintiao_wifi";
static TimerHandle_t s_reconnect_timer;
static SemaphoreHandle_t s_status_mutex;
static uint32_t s_reconnect_delay_ms = WIFI_RECONNECT_MIN_MS;
static wifi_manager_status_t s_status;

static void reconnect_timer_callback(TimerHandle_t timer)
{
    (void)timer;
    if (CONFIG_XINTIAO_WIFI_SSID[0] == '\0') {
        return;
    }

    esp_err_t err = esp_wifi_connect();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Wi-Fi reconnect start failed: %s", esp_err_to_name(err));
        xTimerChangePeriod(s_reconnect_timer, pdMS_TO_TICKS(s_reconnect_delay_ms), 0);
        xTimerStart(s_reconnect_timer, 0);
    }
}

static void schedule_reconnect(void)
{
    if (CONFIG_XINTIAO_WIFI_SSID[0] == '\0') {
        return;
    }

    uint32_t delay_ms = s_reconnect_delay_ms;
    if (s_reconnect_delay_ms < WIFI_RECONNECT_MAX_MS) {
        s_reconnect_delay_ms *= 2U;
        if (s_reconnect_delay_ms > WIFI_RECONNECT_MAX_MS) {
            s_reconnect_delay_ms = WIFI_RECONNECT_MAX_MS;
        }
    }

    xTimerChangePeriod(s_reconnect_timer, pdMS_TO_TICKS(delay_ms), 0);
    xTimerStart(s_reconnect_timer, 0);
    ESP_LOGI(TAG, "Scheduling station reconnect in %lu ms", (unsigned long)delay_ms);
}

static void set_sta_disconnected(void)
{
    if (xSemaphoreTake(s_status_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        s_status.sta_connected = false;
        strlcpy(s_status.sta_ip, "0.0.0.0", sizeof(s_status.sta_ip));
        xSemaphoreGive(s_status_mutex);
    }
}

static void wifi_event_handler(void *argument,
                               esp_event_base_t event_base,
                               int32_t event_id,
                               void *event_data)
{
    (void)argument;

    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        schedule_reconnect();
        return;
    }

    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        const wifi_event_sta_disconnected_t *event = event_data;
        set_sta_disconnected();
        ESP_LOGW(TAG, "Station disconnected (reason=%u)", (unsigned)event->reason);
        schedule_reconnect();
        return;
    }

    if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *event = event_data;
        s_reconnect_delay_ms = WIFI_RECONNECT_MIN_MS;
        xTimerStop(s_reconnect_timer, 0);

        if (xSemaphoreTake(s_status_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
            s_status.sta_connected = true;
            esp_ip4addr_ntoa(&event->ip_info.ip, s_status.sta_ip, sizeof(s_status.sta_ip));
            xSemaphoreGive(s_status_mutex);
        }

        ESP_LOGI(TAG, "Station connected, address=" IPSTR, IP2STR(&event->ip_info.ip));
    }
}

esp_err_t wifi_manager_init(void)
{
    memset(&s_status, 0, sizeof(s_status));
    s_status.sta_configured = CONFIG_XINTIAO_WIFI_SSID[0] != '\0';
    strlcpy(s_status.sta_ip, "0.0.0.0", sizeof(s_status.sta_ip));
    strlcpy(s_status.ap_ip, "192.168.4.1", sizeof(s_status.ap_ip));

    s_status_mutex = xSemaphoreCreateMutex();
    if (s_status_mutex == NULL) {
        return ESP_ERR_NO_MEM;
    }

    s_reconnect_timer = xTimerCreate("wifi_reconnect",
                                     pdMS_TO_TICKS(WIFI_RECONNECT_MIN_MS),
                                     pdFALSE,
                                     NULL,
                                     reconnect_timer_callback);
    if (s_reconnect_timer == NULL) {
        return ESP_ERR_NO_MEM;
    }

    ESP_RETURN_ON_ERROR(esp_netif_init(), TAG, "esp_netif_init failed");
    ESP_RETURN_ON_ERROR(esp_event_loop_create_default(), TAG, "event loop init failed");

    esp_netif_t *sta_netif = esp_netif_create_default_wifi_sta();
    esp_netif_t *ap_netif = esp_netif_create_default_wifi_ap();
    if (sta_netif == NULL || ap_netif == NULL) {
        return ESP_ERR_NO_MEM;
    }

    wifi_init_config_t init_config = WIFI_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_wifi_init(&init_config), TAG, "esp_wifi_init failed");
    ESP_RETURN_ON_ERROR(
        esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event_handler, NULL),
        TAG,
        "Wi-Fi event registration failed");
    ESP_RETURN_ON_ERROR(
        esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event_handler, NULL),
        TAG,
        "IP event registration failed");

    uint8_t mac[6];
    ESP_RETURN_ON_ERROR(esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP), TAG, "read AP MAC failed");
    snprintf(s_status.ap_ssid,
             sizeof(s_status.ap_ssid),
             "XINTIAO-%02X%02X%02X",
             mac[3],
             mac[4],
             mac[5]);

    wifi_config_t ap_config = {0};
    strlcpy((char *)ap_config.ap.ssid, s_status.ap_ssid, sizeof(ap_config.ap.ssid));
    strlcpy((char *)ap_config.ap.password,
            CONFIG_XINTIAO_AP_PASSWORD,
            sizeof(ap_config.ap.password));
    ap_config.ap.ssid_len = strlen(s_status.ap_ssid);
    ap_config.ap.channel = 1;
    ap_config.ap.max_connection = 2;
    ap_config.ap.authmode = WIFI_AUTH_WPA2_PSK;
    ap_config.ap.pmf_cfg.required = true;

    wifi_config_t sta_config = {0};
    strlcpy((char *)sta_config.sta.ssid,
            CONFIG_XINTIAO_WIFI_SSID,
            sizeof(sta_config.sta.ssid));
    strlcpy((char *)sta_config.sta.password,
            CONFIG_XINTIAO_WIFI_PASSWORD,
            sizeof(sta_config.sta.password));
    sta_config.sta.threshold.authmode = CONFIG_XINTIAO_WIFI_PASSWORD[0] == '\0'
                                             ? WIFI_AUTH_OPEN
                                             : WIFI_AUTH_WPA2_PSK;
    sta_config.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;

    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_APSTA), TAG, "set APSTA mode failed");
    ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_AP, &ap_config),
                        TAG,
                        "set AP configuration failed");
    if (s_status.sta_configured) {
        ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_STA, &sta_config),
                            TAG,
                            "set station configuration failed");
    }
    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "esp_wifi_start failed");

    ESP_LOGI(TAG,
             "SoftAP ready: SSID=%s address=https://192.168.4.1",
             s_status.ap_ssid);
    if (!s_status.sta_configured) {
        ESP_LOGI(TAG, "Station SSID is empty; SoftAP-only operation is active");
    }
    return ESP_OK;
}

void wifi_manager_get_status(wifi_manager_status_t *status)
{
    if (status == NULL) {
        return;
    }

    if (xSemaphoreTake(s_status_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        *status = s_status;
        xSemaphoreGive(s_status_mutex);
    } else {
        memset(status, 0, sizeof(*status));
    }
}
