#pragma once

#include "esp_err.h"

esp_err_t time_sync_init(void);
esp_err_t time_sync_wait(void);
