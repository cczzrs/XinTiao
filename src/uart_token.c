#include "uart_token.h"

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "driver/uart.h"
#include "esp_check.h"
#include "esp_log.h"

#define FRAME_SOF_0 0x58U
#define FRAME_SOF_1 0x54U
#define FRAME_VERSION 0x01U
#define FRAME_TYPE_TOKEN 0x01U
#define FRAME_TYPE_ACK 0x81U
#define FRAME_HEADER_SIZE 10U
#define FRAME_CRC_SIZE 2U
#define ACK_PAYLOAD_SIZE 1U
#define ACK_FRAME_SIZE (FRAME_HEADER_SIZE + ACK_PAYLOAD_SIZE + FRAME_CRC_SIZE)
#define ACK_STATUS_OK 0x00U

static const char *TAG = "xintiao_uart";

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

    ESP_LOGI(TAG, "UART%d ready: TX=GPIO%d RX=GPIO%d baud=%d",
             CONFIG_XINTIAO_UART_PORT,
             CONFIG_XINTIAO_UART_TX_GPIO,
             CONFIG_XINTIAO_UART_RX_GPIO,
             CONFIG_XINTIAO_UART_BAUD_RATE);
    return ESP_OK;
}

esp_err_t uart_token_send(uint32_t sequence, const char *token, size_t token_length)
{
    if (token == NULL || token_length == 0 ||
        token_length > CONFIG_XINTIAO_TOKEN_MAX_LEN || token_length > UINT16_MAX) {
        return ESP_ERR_INVALID_ARG;
    }

    uint8_t frame[FRAME_HEADER_SIZE + CONFIG_XINTIAO_TOKEN_MAX_LEN + FRAME_CRC_SIZE];
    size_t frame_length = FRAME_HEADER_SIZE + token_length + FRAME_CRC_SIZE;

    frame[0] = FRAME_SOF_0;
    frame[1] = FRAME_SOF_1;
    frame[2] = FRAME_VERSION;
    frame[3] = FRAME_TYPE_TOKEN;
    put_u32_le(&frame[4], sequence);
    put_u16_le(&frame[8], (uint16_t)token_length);
    memcpy(&frame[10], token, token_length);
    put_u16_le(&frame[10 + token_length],
               crc16_ccitt_false(&frame[2], 8U + token_length));

    for (unsigned attempt = 1; attempt <= CONFIG_XINTIAO_UART_RETRY_COUNT; ++attempt) {
        uart_flush_input(CONFIG_XINTIAO_UART_PORT);
        int written = uart_write_bytes(CONFIG_XINTIAO_UART_PORT, frame, frame_length);
        if (written != (int)frame_length) {
            ESP_LOGW(TAG, "Short UART write on attempt %u", attempt);
            continue;
        }

        esp_err_t err = uart_wait_tx_done(CONFIG_XINTIAO_UART_PORT,
                                          pdMS_TO_TICKS(CONFIG_XINTIAO_UART_TX_TIMEOUT_MS));
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "UART transmit timeout on attempt %u", attempt);
            continue;
        }

#if CONFIG_XINTIAO_UART_REQUIRE_ACK
        if (wait_for_ack(sequence)) {
            memset(frame, 0, sizeof(frame));
            return ESP_OK;
        }
        ESP_LOGW(TAG, "No valid STM32 ACK for sequence=%lu (attempt %u/%d)",
                 (unsigned long)sequence,
                 attempt,
                 CONFIG_XINTIAO_UART_RETRY_COUNT);
#else
        memset(frame, 0, sizeof(frame));
        return ESP_OK;
#endif
    }

    memset(frame, 0, sizeof(frame));
    return ESP_ERR_TIMEOUT;
}
