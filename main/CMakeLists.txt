idf_component_register(
    SRCS "main.c" "sd_store.c" "sd_pair_code.c" "sd_wifi_portal.c" "sd_client.c" "ui.c" "audio.c" "speak_server.c" "sd_font_10.c" "sd_font_12.c" "sd_font_14.c" "sd_font_20.c"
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
        mdns
        lwip
)
