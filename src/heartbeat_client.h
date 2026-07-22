#pragma once

#include <stddef.h>

#include "esp_err.h"

esp_err_t heartbeat_client_fetch_token(char *token,
                                       size_t token_capacity,
                                       size_t *token_length);
