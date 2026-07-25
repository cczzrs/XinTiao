#include "uart_token.h"

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "driver/uart.h"
#include "esp_check.h"
#include "esp_log.h"

#define FRAME_SOF_0 0x58U
#define FRAME_SOF_1 0x54U
#define FRAME_VERSION 0x01U
#define FRAME_TYPE_ACK 0x81U
#define FRAME_HEADER_SIZE 10U
#define FRAME_CRC_SIZE 2U
#define FRAME_MAX_PAYLOAD 256U
#define ACK_PAYLOAD_SIZE 1U
#define ACK_FRAME_SIZE (FRAME_HEADER_SIZE + ACK_PAYLOAD_SIZE + FRAME_CRC_SIZE)
#define ACK_STATUS_OK 0x00U

static const char *TAG = "xintiao_uart";
static SemaphoreHandle_t s_uart_mutex;

static void put_u16_le(uint8_t *destination, uint16_t value)
{
    destination[0] = (uint8_t)value;
    destination[1] = (uint8_t)(value >> 8U);
}

static void put_u32_le(uint8_t *destination, uint32_t value)
{
    destination[0] = (uint8_t)value;
    destination[1] = (uint8_t)(value >> 8U);
    destination[2] = (uint8_t)(value >> 16U);
    destination[3] = (uint8_t)(value >> 24U);
}

static void put_u64_le(uint8_t *destination, uint64_t value)
{
    for (unsigned index = 0; index < 8; ++index) {
        destination[index] = (uint8_t)(value >> (index * 8U));
    }
}

static uint16_t get_u16_le(const uint8_t *source)
{
    return (uint16_t)source[0] | ((uint16_t)source[1] << 8U);
}

static uint32_t get_u32_le(const uint8_t *source)
{
    return (uint32_t)source[0] |
           ((uint32_t)source[1] << 8U) |
           ((uint32_t)source[2] << 16U) |
           ((uint32_t)source[3] << 24U);
}

static uint16_t crc16_ccitt_false(const uint8_t *data, size_t length)
{
    uint16_t crc = 0xffffU;

    for (size_t index = 0; index < length; ++index) {
        crc ^= (uint16_t)data[index] << 8U;
        for (unsigned bit = 0; bit < 8; ++bit) {
            crc = (crc & 0x8000U) != 0U
                      ? (uint16_t)((crc << 1U) ^ 0x1021U)
                      : (uint16_t)(crc << 1U);
        }
    }

    return crc;
}

static bool ack_is_valid(const uint8_t *frame, uint32_t expected_sequence)
{
    if (frame[0] != FRAME_SOF_0 || frame[1] != FRAME_SOF_1 ||
        frame[2] != FRAME_VERSION || frame[3] != FRAME_TYPE_ACK ||
        get_u32_le(&frame[4]) != expected_sequence ||
        get_u16_le(&frame[8]) != ACK_PAYLOAD_SIZE ||
        frame[10] != ACK_STATUS_OK) {
        return false;
    }

    uint16_t received_crc = get_u16_le(&frame[11]);
    uint16_t calculated_crc = crc16_ccitt_false(&frame[2], 9U);
    return received_crc == calculated_crc;
}

static bool wait_for_ack(uint32_t expected_sequence)
{
    uint8_t frame[ACK_FRAME_SIZE];
    size_t position = 0;
    TickType_t start = xTaskGetTickCount();
    TickType_t timeout = pdMS_TO_TICKS(CONFIG_XINTIAO_UART_ACK_TIMEOUT_MS);

    while ((xTaskGetTickCount() - start) < timeout) {
        TickType_t elapsed = xTaskGetTickCount() - start;
        TickType_t remaining = timeout - elapsed;
        uint8_t byte = 0;
        int count = uart_read_bytes(CONFIG_XINTIAO_UART_PORT, &byte, 1, remaining);
        if (count <= 0) {
            break;
        }

        if (position == 0) {
            if (byte == FRAME_SOF_0) {
                frame[position++] = byte;
            }
            continue;
        }

        if (position == 1) {
            if (byte == FRAME_SOF_1) {
                frame[position++] = byte;
            } else if (byte != FRAME_SOF_0) {
                position = 0;
            }
            continue;
        }

        frame[position++] = byte;
        if (position == FRAME_HEADER_SIZE && get_u16_le(&frame[8]) != ACK_PAYLOAD_SIZE) {
            position = 0;
            continue;
        }

        if (position == ACK_FRAME_SIZE) {
            if (ack_is_valid(frame, expected_sequence)) {
                return true;
            }
            position = 0;
        }
    }

    return false;
}

static esp_err_t send_frame(uart_frame_type_t type,
                            uint32_t sequence,
                            const uint8_t *payload,
                            size_t payload_length,
                            unsigned max_attempts)
{
    if ((payload == NULL && payload_length != 0) ||
        payload_length > FRAME_MAX_PAYLOAD ||
        payload_length > UINT16_MAX ||
        max_attempts == 0 ||
        s_uart_mutex == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    if (xSemaphoreTake(s_uart_mutex, pdMS_TO_TICKS(CONFIG_XINTIAO_UART_TX_TIMEOUT_MS)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    uint8_t frame[FRAME_HEADER_SIZE + FRAME_MAX_PAYLOAD + FRAME_CRC_SIZE];
    size_t frame_length = FRAME_HEADER_SIZE + payload_length + FRAME_CRC_SIZE;
    frame[0] = FRAME_SOF_0;
    frame[1] = FRAME_SOF_1;
    frame[2] = FRAME_VERSION;
    frame[3] = (uint8_t)type;
    put_u32_le(&frame[4], sequence);
    put_u16_le(&frame[8], (uint16_t)payload_length);
    if (payload_length != 0) {
        memcpy(&frame[10], payload, payload_length);
    }
    put_u16_le(&frame[10 + payload_length],
               crc16_ccitt_false(&frame[2], 8U + payload_length));

    esp_err_t result = ESP_ERR_TIMEOUT;
    for (unsigned attempt = 1; attempt <= max_attempts; ++attempt) {
        uart_flush_input(CONFIG_XINTIAO_UART_PORT);
        int written = uart_write_bytes(CONFIG_XINTIAO_UART_PORT, frame, frame_length);
        if (written != (int)frame_length) {
            ESP_LOGW(TAG,
                     "Short UART write type=0x%02x attempt=%u",
                     (unsigned)type,
                     attempt);
            continue;
        }

        esp_err_t err = uart_wait_tx_done(CONFIG_XINTIAO_UART_PORT,
                                          pdMS_TO_TICKS(CONFIG_XINTIAO_UART_TX_TIMEOUT_MS));
        if (err != ESP_OK) {
            ESP_LOGW(TAG,
                     "UART transmit timeout type=0x%02x attempt=%u",
                     (unsigned)type,
                     attempt);
            continue;
        }

#if CONFIG_XINTIAO_UART_REQUIRE_ACK
        if (wait_for_ack(sequence)) {
            result = ESP_OK;
            break;
        }
        ESP_LOGW(TAG,
                 "No valid STM32 ACK type=0x%02x sequence=%lu attempt=%u/%d",
                 (unsigned)type,
                 (unsigned long)sequence,
                 attempt,
                 max_attempts);
#else
        result = ESP_OK;
        break;
#endif
    }

    memset(frame, 0, sizeof(frame));
    xSemaphoreGive(s_uart_mutex);
    return result;
}

esp_err_t uart_token_init(void)
{
    uart_config_t config = {
        .baud_rate = CONFIG_XINTIAO_UART_BAUD_RATE,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };

    s_uart_mutex = xSemaphoreCreateMutex();
    if (s_uart_mutex == NULL) {
        return ESP_ERR_NO_MEM;
    }

    ESP_RETURN_ON_ERROR(uart_driver_install(CONFIG_XINTIAO_UART_PORT,
                                             512,
                                             0,
                                             0,
                                             NULL,
                                             0),
                        TAG,
                        "UART driver install failed");
    ESP_RETURN_ON_ERROR(uart_param_config(CONFIG_XINTIAO_UART_PORT, &config),
                        TAG,
                        "UART parameter config failed");
    ESP_RETURN_ON_ERROR(uart_set_pin(CONFIG_XINTIAO_UART_PORT,
                                     CONFIG_XINTIAO_UART_TX_GPIO,
                                     CONFIG_XINTIAO_UART_RX_GPIO,
                                     UART_PIN_NO_CHANGE,
                                     UART_PIN_NO_CHANGE),
                        TAG,
                        "UART pin config failed");

    ESP_LOGI(TAG,
             "UART%d ready: TX=GPIO%d RX=GPIO%d baud=%d",
             CONFIG_XINTIAO_UART_PORT,
             CONFIG_XINTIAO_UART_TX_GPIO,
             CONFIG_XINTIAO_UART_RX_GPIO,
             CONFIG_XINTIAO_UART_BAUD_RATE);
    return ESP_OK;
}

esp_err_t uart_token_send(uint32_t sequence, const char *token, size_t token_length)
{
    if (token == NULL || token_length == 0 || token_length > FRAME_MAX_PAYLOAD) {
        return ESP_ERR_INVALID_ARG;
    }
    return send_frame(UART_FRAME_TOKEN,
                      sequence,
                      (const uint8_t *)token,
                      token_length,
                      CONFIG_XINTIAO_UART_RETRY_COUNT);
}

esp_err_t uart_lease_renew(uint32_t sequence, uint64_t session_id, uint32_t lease_ms)
{
    uint8_t payload[12];
    put_u64_le(payload, session_id);
    put_u32_le(&payload[8], lease_ms);
    return send_frame(UART_FRAME_LEASE_RENEW, sequence, payload, sizeof(payload), 1);
}

static esp_err_t send_session_event(uart_frame_type_t type,
                                    uint32_t sequence,
                                    uint64_t session_id)
{
    uint8_t payload[8];
    put_u64_le(payload, session_id);
    return send_frame(type,
                      sequence,
                      payload,
                      sizeof(payload),
                      CONFIG_XINTIAO_UART_RETRY_COUNT);
}

esp_err_t uart_session_close(uint32_t sequence, uint64_t session_id)
{
    return send_session_event(UART_FRAME_SESSION_CLOSE, sequence, session_id);
}

esp_err_t uart_lease_expired(uint32_t sequence, uint64_t session_id)
{
    return send_session_event(UART_FRAME_LEASE_EXPIRED, sequence, session_id);
}

esp_err_t uart_remote_stop(uint32_t sequence, uint64_t session_id)
{
    return send_session_event(UART_FRAME_REMOTE_STOP, sequence, session_id);
}
