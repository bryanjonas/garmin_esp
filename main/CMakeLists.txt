idf_component_register(SRCS "main.c" "gfdi.c" "wifi_mgr.c" "webui.c" "pbhttp.c" "garmin_json.c" "storage.c" "display.c" "keyboard.c" "upload.c" "weather.c" INCLUDE_DIRS "."
                       REQUIRES nvs_flash bt driver spiffs fatfs sdmmc esp_driver_spi esp_driver_sdspi esp_driver_gpio esp_driver_i2c esp_lcd led_strip mbedtls esp_timer esp_wifi esp_netif esp_event esp_http_server json lwip esp_http_client esp-tls
                       EMBED_FILES "web/index.html")
