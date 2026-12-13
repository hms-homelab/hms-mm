idf_component_register(
    SRCS
        "main.c"
        "wifi_manager.c"
        "ezshare_client.c"
        "uart_handler.c"
        "scanner_task.c"
        "nvs_config.c"
        "crash_guard.c"
        "ez_retry.c"
        "ez_error.c"
        "backoff.c"
        "ble_stack.c"
        "o2ring_ble_nimble.c"
        "oxyii_proto.c"
        "ota_handler.c"
        "as11_ble.c"
        "as11_fig.c"
        "as11_srp.c"
        "as11_stream.c"
        "as11_pick.c"
        "as11_pull.c"
        "as11_task.c"
    INCLUDE_DIRS "."
    REQUIRES
        esp_wifi
        esp_http_client
        nvs_flash
        # ESP-IDF 6: `driver` keeps only the legacy I2C/touch/TWAI drivers;
        # the UART and GPIO are their own components.
        esp_driver_uart
        esp_driver_gpio
        bt
        app_update
    PRIV_REQUIRES
        mbedtls
        esp_timer
)
# cJSON comes from espressif/cjson in main/idf_component.yml (ESP-IDF 6
# removed the built-in `json` component).
