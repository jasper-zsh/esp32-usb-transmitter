idf_component_register(
    SRCS
        "main.c"
        "display.c"
        "font16.c"
        "font24.c"
    INCLUDE_DIRS "."
    PRIV_REQUIRES
        esp_lcd
        esp_driver_spi
        esp_driver_gpio
        esp_driver_ledc
        esp_timer
)
