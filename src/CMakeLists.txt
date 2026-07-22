file(GLOB app_sources "*.c")

idf_component_register(
    SRCS ${app_sources}
    INCLUDE_DIRS "."
    PRIV_REQUIRES
        driver
        esp_event
        esp_http_client
        esp_netif
        esp_wifi
        json
        mbedtls
        nvs_flash
)
