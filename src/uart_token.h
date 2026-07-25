#pragma once

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

typedef enum {
    UART_FRAME_TOKEN = 0x01,
    UART_FRAME_LEASE_RENEW = 0x02,
    UART_FRAME_SESSION_CLOSE = 0x03,
    UART_FRAME_LEASE_EXPIRED = 0x04,
    UART_FRAME_REMOTE_STOP = 0x05,
} uart_frame_type_t;

esp_err_t uart_token_init(void);
esp_err_t uart_token_send(uint32_t sequence, const char *token, size_t token_length);
esp_err_t uart_lease_renew(uint32_t sequence, uint64_t session_id, uint32_t lease_ms);
esp_err_t uart_session_close(uint32_t sequence, uint64_t session_id);
esp_err_t uart_lease_expired(uint32_t sequence, uint64_t session_id);
esp_err_t uart_remote_stop(uint32_t sequence, uint64_t session_id);
