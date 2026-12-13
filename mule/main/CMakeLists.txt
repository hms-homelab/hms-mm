idf_component_register(
    SRCS
        "main.c"
        "wifi_manager.c"
        "uart_handler.c"
        "nvs_config.c"
        "crash_guard.c"
        "captive_portal.c"
        "file_server.c"
        "control_server.c"
        "log_ring.c"
        "miner_link.c"
        "ota_miner.c"
        "ota_service.c"
        "mule_task.c"
        "serial_config.c"
        "as11_block.c"
        "hms_link.c"
        "backoff.c"
    INCLUDE_DIRS "."
    REQUIRES
        esp_wifi
        esp_http_server
        nvs_flash
        # ESP-IDF 6: `driver` keeps only the legacy I2C/touch/TWAI drivers;
        # the UART and GPIO are their own components.
        esp_driver_uart
        esp_driver_gpio
        # cJSON is espressif/cjson from idf_component.yml, which the component
        # manager adds to main's requirements (ESP-IDF 6 removed `json`).
        lwip
        mdns
        app_update
        esp_http_client
        esp-tls
    PRIV_REQUIRES
        mbedtls
        esp_timer
        esp_ringbuf
)
