#pragma once

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

esp_err_t uart_token_init(void);
esp_err_t uart_token_send(uint32_t sequence, const char *token, size_t token_length);
