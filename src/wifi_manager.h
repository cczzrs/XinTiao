#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "esp_err.h"

typedef struct {
    bool sta_configured;
    bool sta_connected;
    char sta_ip[16];
    char ap_ip[16];
    char ap_ssid[33];
} wifi_manager_status_t;

esp_err_t wifi_manager_init(void);
void wifi_manager_get_status(wifi_manager_status_t *status);
