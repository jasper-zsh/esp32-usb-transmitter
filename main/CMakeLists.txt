set(BOARD_SRCS "")

if(CONFIG_USBTX_BOARD_ZERO)
    list(APPEND BOARD_SRCS
        "led_status_logic.c"
        "ui_led.c"
    )
else()
    list(APPEND BOARD_SRCS
        "display.c"
        "font8.c"
        "font12.c"
        "font16.c"
        "font24.c"
        "ui_screen.c"
    )
endif()

idf_component_register(
    SRCS
        "main.c"
        "app_config.c"
        "button_mgr.c"
        "uart_cli.c"
        "config_server.c"
        "touch_hid_codec.c"
        "dns_portal.c"
        "mdns_service.c"
        "wifi_priority.c"
        "wifi_mgr.c"
        "usbip_proto.c"
        "usb_host_mgr.c"
        "wifi_hid_bridge.c"
        "usbip_server.c"
        "ble_hid.c"
        ${BOARD_SRCS}
    INCLUDE_DIRS "."
    PRIV_REQUIRES
        bt
        esp_driver_gpio
        esp_driver_ledc
        esp_driver_spi
        esp_driver_uart
        esp_event
        esp_http_server
        esp_lcd
        esp_netif
        esp_timer
        esp_wifi
        led_strip
        lwip
        mdns
        nvs_flash
        usb
)
