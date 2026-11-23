#include <stdio.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_timer.h"

#include "board_geek.h"
#include "display.h"
#include "fonts.h"

static const char *TAG = "app_main";

static void render_status_screen(uint32_t uptime_sec)
{
    const uint16_t bg_main   = display_rgb565(11, 18, 32);    /* Deep slate */
    const uint16_t bg_header = display_rgb565(15, 29, 51);    /* Navy bar */
    const uint16_t border    = display_rgb565(36, 59, 83);    /* Subtle frame */
    const uint16_t accent    = display_rgb565(56, 189, 248);  /* Sky cyan */
    const uint16_t emerald   = display_rgb565(52, 211, 153);  /* Status green */
    const uint16_t muted     = display_rgb565(148, 163, 184); /* Muted slate */
    const uint16_t white     = DISPLAY_COLOR_WHITE;

    display_clear(bg_main);

    /* Header bar */
    display_fill_rect(0, 0, BOARD_LCD_H_RES, 26, bg_header);
    display_draw_hline(0, 26, BOARD_LCD_H_RES, border);
    display_draw_text(10, 5, "USB TRANSMITOR", &g_font16, accent, bg_header, true);

    /* R / G / B 3-dot visual calibration marks (top-right) */
    display_fill_rect(198, 9, 8, 8, DISPLAY_COLOR_RED);
    display_fill_rect(210, 9, 8, 8, DISPLAY_COLOR_GREEN);
    display_fill_rect(222, 9, 8, 8, DISPLAY_COLOR_BLUE);

    /* Center hero text */
    display_draw_text_centered(40, "ESP32-S3-GEEK", &g_font24, white, bg_main, true);
    display_draw_text_centered(72, "Hello, Display OK!", &g_font16, emerald, bg_main, true);

    /* Footer divider & live uptime */
    display_draw_hline(10, 98, BOARD_LCD_H_RES - 20, border);

    const uint32_t hours = uptime_sec / 3600U;
    const uint32_t mins  = (uptime_sec % 3600U) / 60U;
    const uint32_t secs  = uptime_sec % 60U;

    char footer_right[16];
    snprintf(footer_right, sizeof(footer_right), "UP %02lu:%02lu:%02lu",
             (unsigned long)(hours % 100U), (unsigned long)mins, (unsigned long)secs);

    display_draw_text(10, 108, "240x135", &g_font16, muted, bg_main, true);
    display_draw_text(109, 108, footer_right, &g_font16, white, bg_main, true);

    /* Outer 1px frame to verify exact (40, 53) GRAM offset alignment */
    display_draw_rect(0, 0, BOARD_LCD_H_RES, BOARD_LCD_V_RES, border);
}

void app_main(void)
{
    ESP_LOGI(TAG, "Starting ESP32-S3-GEEK power-on display demo");

    ESP_ERROR_CHECK(display_init());

    /* Render and flush first frame before enabling display and backlight. */
    render_status_screen(0);
    ESP_ERROR_CHECK(display_flush());
    ESP_ERROR_CHECK(display_set_power(true));
    ESP_ERROR_CHECK(display_set_backlight(90));

    ESP_LOGI(TAG, "Display active");

    while (true) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        const uint32_t uptime_sec = (uint32_t)(esp_timer_get_time() / 1000000ULL);
        render_status_screen(uptime_sec);
        esp_err_t err = display_flush();
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "display_flush failed: %s", esp_err_to_name(err));
        }
    }
}
