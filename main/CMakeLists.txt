idf_component_register(
    SRCS "main.c" "sd_client.c" "ui.c" "audio.c" "speak_server.c"
    INCLUDE_DIRS "."
    REQUIRES
        nvs_flash
        esp_wifi
        esp_netif
        esp_http_client
        esp_timer
        driver
        esp_lcd
        json
        esp_http_server
        mbedtls
)
