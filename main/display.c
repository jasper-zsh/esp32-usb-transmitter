#include "display.h"
#include "board_geek.h"

#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "driver/ledc.h"
#include "driver/spi_master.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_log.h"

static const char *TAG = "display";

#define BL_LEDC_MODE        LEDC_LOW_SPEED_MODE
#define BL_LEDC_TIMER       LEDC_TIMER_0
#define BL_LEDC_CHANNEL     LEDC_CHANNEL_0
#define BL_LEDC_DUTY_RES    LEDC_TIMER_10_BIT
#define BL_LEDC_MAX_DUTY    ((1U << 10) - 1U)
#define BL_LEDC_FREQ_HZ     5000

#define DISPLAY_STRIPE_ROWS 15 /* 135 / 15 = 9 stripes; 240*15*2 = 7200B internal DMA */

static esp_lcd_panel_io_handle_t s_io_handle = NULL;
static esp_lcd_panel_handle_t s_panel_handle = NULL;
static uint16_t *s_fb = NULL;
static uint16_t *s_dma_stripe = NULL;
static SemaphoreHandle_t s_flush_done_sem = NULL;

static inline uint16_t rgb565_to_be(uint16_t color)
{
    return (uint16_t)((color << 8) | (color >> 8));
}

static bool IRAM_ATTR on_color_trans_done(esp_lcd_panel_io_handle_t panel_io,
                                          esp_lcd_panel_io_event_data_t *edata,
                                          void *user_ctx)
{
    (void)panel_io;
    (void)edata;
    (void)user_ctx;
    BaseType_t high_task_awoken = pdFALSE;
    if (s_flush_done_sem != NULL) {
        xSemaphoreGiveFromISR(s_flush_done_sem, &high_task_awoken);
    }
    return high_task_awoken == pdTRUE;
}

typedef struct {
    uint8_t cmd;
    uint8_t data[16];
    uint8_t len;
} lcd_init_cmd_t;

/* Waveshare 1.14" ST7789P3 panel porch, power, VCOM, and gamma tuning (see docs/HARDWARE.md) */
static const lcd_init_cmd_t s_st7789p3_vendor_cmds[] = {
    {0xB2, {0x0C, 0x0C, 0x00, 0x33, 0x33}, 5},
    {0xB7, {0x35}, 1},
    {0xBB, {0x19}, 1},
    {0xC0, {0x2C}, 1},
    {0xC2, {0x01}, 1},
    {0xC3, {0x12}, 1},
    {0xC4, {0x20}, 1},
    {0xC6, {0x0F}, 1},
    {0xD0, {0xA4, 0xA1}, 2},
    {0xE0, {0xD0, 0x04, 0x0D, 0x11, 0x13, 0x2B, 0x3F, 0x54, 0x4C, 0x18, 0x0D, 0x0B, 0x1F, 0x23}, 14},
    {0xE1, {0xD0, 0x04, 0x0C, 0x11, 0x13, 0x2C, 0x3F, 0x44, 0x51, 0x2F, 0x1F, 0x1F, 0x20, 0x23}, 14},
};

static esp_err_t backlight_init_off(void)
{
    const ledc_timer_config_t timer_cfg = {
        .speed_mode = BL_LEDC_MODE,
        .duty_resolution = BL_LEDC_DUTY_RES,
        .timer_num = BL_LEDC_TIMER,
        .freq_hz = BL_LEDC_FREQ_HZ,
        .clk_cfg = LEDC_AUTO_CLK,
    };
    ESP_RETURN_ON_ERROR(ledc_timer_config(&timer_cfg), TAG, "ledc timer config failed");

    const ledc_channel_config_t ch_cfg = {
        .gpio_num = BOARD_LCD_PIN_BL,
        .speed_mode = BL_LEDC_MODE,
        .channel = BL_LEDC_CHANNEL,
        .intr_type = LEDC_INTR_DISABLE,
        .timer_sel = BL_LEDC_TIMER,
        .duty = 0,
        .hpoint = 0,
    };
    ESP_RETURN_ON_ERROR(ledc_channel_config(&ch_cfg), TAG, "ledc channel config failed");
    return ESP_OK;
}

esp_err_t display_init(void)
{
    /* Pull backlight LOW first to suppress uninitialized GRAM flash (R3 10k pull-up on T1 base). */
    ESP_RETURN_ON_ERROR(backlight_init_off(), TAG, "backlight init failed");

    s_flush_done_sem = xSemaphoreCreateBinary();
    ESP_RETURN_ON_FALSE(s_flush_done_sem != NULL, ESP_ERR_NO_MEM, TAG, "create sem failed");

    const size_t fb_bytes = (size_t)BOARD_LCD_H_RES * BOARD_LCD_V_RES * sizeof(uint16_t);
    const size_t stripe_bytes = (size_t)BOARD_LCD_H_RES * DISPLAY_STRIPE_ROWS * sizeof(uint16_t);

    /* Keep full 64.8KB framebuffer in 2MB Quad PSRAM to preserve internal DRAM for BLE/Wi-Fi/USB */
    s_fb = heap_caps_calloc(1, fb_bytes, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_fb == NULL) {
        s_fb = heap_caps_calloc(1, fb_bytes, MALLOC_CAP_DEFAULT);
    }
    ESP_RETURN_ON_FALSE(s_fb != NULL, ESP_ERR_NO_MEM, TAG, "alloc framebuffer failed");

    s_dma_stripe = heap_caps_calloc(1, stripe_bytes, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    ESP_RETURN_ON_FALSE(s_dma_stripe != NULL, ESP_ERR_NO_MEM, TAG, "alloc DMA stripe failed");

    const spi_bus_config_t buscfg = {
        .sclk_io_num = BOARD_LCD_PIN_CLK,
        .mosi_io_num = BOARD_LCD_PIN_MOSI,
        .miso_io_num = -1,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = (int)stripe_bytes,
    };
    ESP_RETURN_ON_ERROR(spi_bus_initialize(BOARD_LCD_SPI_HOST, &buscfg, SPI_DMA_CH_AUTO),
                        TAG, "spi bus init failed");

    const esp_lcd_panel_io_spi_config_t io_config = {
        .dc_gpio_num = BOARD_LCD_PIN_DC,
        .cs_gpio_num = BOARD_LCD_PIN_CS,
        .pclk_hz = BOARD_LCD_PIXEL_CLK_HZ,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
        .spi_mode = 0,
        .trans_queue_depth = 4,
        .on_color_trans_done = on_color_trans_done,
    };
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)BOARD_LCD_SPI_HOST,
                                                 &io_config, &s_io_handle),
                        TAG, "new panel io spi failed");

    const esp_lcd_panel_dev_config_t panel_config = {
        .reset_gpio_num = BOARD_LCD_PIN_RST,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
        .bits_per_pixel = 16,
    };
    ESP_RETURN_ON_ERROR(esp_lcd_new_panel_st7789(s_io_handle, &panel_config, &s_panel_handle),
                        TAG, "new st7789 panel failed");

    ESP_RETURN_ON_ERROR(esp_lcd_panel_reset(s_panel_handle), TAG, "panel reset failed");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_init(s_panel_handle), TAG, "panel init failed");

    for (size_t i = 0; i < sizeof(s_st7789p3_vendor_cmds) / sizeof(s_st7789p3_vendor_cmds[0]); i++) {
        ESP_RETURN_ON_ERROR(esp_lcd_panel_io_tx_param(s_io_handle,
                                                      s_st7789p3_vendor_cmds[i].cmd,
                                                      s_st7789p3_vendor_cmds[i].data,
                                                      s_st7789p3_vendor_cmds[i].len),
                            TAG, "vendor cmd 0x%02X failed", s_st7789p3_vendor_cmds[i].cmd);
    }

    ESP_RETURN_ON_ERROR(esp_lcd_panel_invert_color(s_panel_handle, true), TAG, "invert color failed");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_swap_xy(s_panel_handle, true), TAG, "swap xy failed");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_mirror(s_panel_handle, true, false), TAG, "mirror failed");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_set_gap(s_panel_handle, BOARD_LCD_X_GAP, BOARD_LCD_Y_GAP),
                        TAG, "set gap failed");

    ESP_LOGI(TAG, "ST7789P3 initialized (%dx%d landscape, gap=%d,%d)",
             BOARD_LCD_H_RES, BOARD_LCD_V_RES, BOARD_LCD_X_GAP, BOARD_LCD_Y_GAP);
    return ESP_OK;
}

esp_err_t display_set_power(bool on)
{
    ESP_RETURN_ON_FALSE(s_panel_handle != NULL, ESP_ERR_INVALID_STATE, TAG, "panel not initialized");
    return esp_lcd_panel_disp_on_off(s_panel_handle, on);
}

esp_err_t display_set_backlight(uint8_t percent)
{
    if (percent > 100) {
        percent = 100;
    }
    const uint32_t duty = (BL_LEDC_MAX_DUTY * percent) / 100U;
    ESP_RETURN_ON_ERROR(ledc_set_duty(BL_LEDC_MODE, BL_LEDC_CHANNEL, duty), TAG, "set duty failed");
    ESP_RETURN_ON_ERROR(ledc_update_duty(BL_LEDC_MODE, BL_LEDC_CHANNEL), TAG, "update duty failed");
    return ESP_OK;
}

void display_clear(uint16_t color)
{
    if (s_fb == NULL) {
        return;
    }
    const uint16_t be = rgb565_to_be(color);
    const size_t pixels = (size_t)BOARD_LCD_H_RES * BOARD_LCD_V_RES;
    for (size_t i = 0; i < pixels; i++) {
        s_fb[i] = be;
    }
}

void display_fill_rect(int x, int y, int w, int h, uint16_t color)
{
    if (s_fb == NULL || w <= 0 || h <= 0) {
        return;
    }
    int x0 = x < 0 ? 0 : x;
    int y0 = y < 0 ? 0 : y;
    int x1 = x + w;
    int y1 = y + h;
    if (x1 > BOARD_LCD_H_RES) {
        x1 = BOARD_LCD_H_RES;
    }
    if (y1 > BOARD_LCD_V_RES) {
        y1 = BOARD_LCD_V_RES;
    }
    if (x0 >= x1 || y0 >= y1) {
        return;
    }

    const uint16_t be = rgb565_to_be(color);
    for (int row = y0; row < y1; row++) {
        uint16_t *dst = &s_fb[row * BOARD_LCD_H_RES + x0];
        for (int col = x0; col < x1; col++) {
            *dst++ = be;
        }
    }
}

void display_draw_hline(int x, int y, int w, uint16_t color)
{
    display_fill_rect(x, y, w, 1, color);
}

void display_draw_vline(int x, int y, int h, uint16_t color)
{
    display_fill_rect(x, y, 1, h, color);
}

void display_draw_rect(int x, int y, int w, int h, uint16_t color)
{
    if (w <= 0 || h <= 0) {
        return;
    }
    display_fill_rect(x, y, w, 1, color);
    display_fill_rect(x, y + h - 1, w, 1, color);
    display_fill_rect(x, y, 1, h, color);
    display_fill_rect(x + w - 1, y, 1, h, color);
}

static void draw_char(int x, int y, char c, const bitmap_font_t *font,
                      uint16_t fg_be, uint16_t bg_be, bool transparent_bg)
{
    if (c < ' ' || c > '~') {
        c = ' ';
    }
    const uint16_t bytes_per_row = (uint16_t)((font->width + 7U) / 8U);
    const uint32_t offset = (uint32_t)(c - ' ') * font->height * bytes_per_row;
    const uint8_t *glyph = &font->table[offset];

    for (int row = 0; row < font->height; row++) {
        const int py = y + row;
        if (py < 0 || py >= BOARD_LCD_V_RES) {
            continue;
        }
        const uint8_t *row_ptr = &glyph[row * bytes_per_row];
        uint16_t *fb_row = &s_fb[py * BOARD_LCD_H_RES];
        for (int col = 0; col < font->width; col++) {
            const int px = x + col;
            if (px < 0 || px >= BOARD_LCD_H_RES) {
                continue;
            }
            const bool pixel_on = (row_ptr[col / 8] & (0x80U >> (col & 7))) != 0;
            if (pixel_on) {
                fb_row[px] = fg_be;
            } else if (!transparent_bg) {
                fb_row[px] = bg_be;
            }
        }
    }
}

void display_draw_text(int x, int y, const char *text, const bitmap_font_t *font,
                       uint16_t fg, uint16_t bg, bool transparent_bg)
{
    if (s_fb == NULL || text == NULL || font == NULL) {
        return;
    }
    const uint16_t fg_be = rgb565_to_be(fg);
    const uint16_t bg_be = rgb565_to_be(bg);
    int cur_x = x;

    for (const char *p = text; *p != '\0'; p++) {
        draw_char(cur_x, y, *p, font, fg_be, bg_be, transparent_bg);
        cur_x += font->width;
    }
}

void display_draw_text_centered(int y, const char *text, const bitmap_font_t *font,
                                uint16_t fg, uint16_t bg, bool transparent_bg)
{
    if (text == NULL || font == NULL) {
        return;
    }
    const int text_w = (int)strlen(text) * (int)font->width;
    const int x = (BOARD_LCD_H_RES - text_w) / 2;
    display_draw_text(x, y, text, font, fg, bg, transparent_bg);
}

esp_err_t display_flush(void)
{
    ESP_RETURN_ON_FALSE(s_panel_handle != NULL && s_fb != NULL && s_dma_stripe != NULL,
                        ESP_ERR_INVALID_STATE, TAG, "display not initialized");

    for (int y = 0; y < BOARD_LCD_V_RES; y += DISPLAY_STRIPE_ROWS) {
        int rows = BOARD_LCD_V_RES - y;
        if (rows > DISPLAY_STRIPE_ROWS) {
            rows = DISPLAY_STRIPE_ROWS;
        }
        const size_t bytes = (size_t)BOARD_LCD_H_RES * (size_t)rows * sizeof(uint16_t);
        memcpy(s_dma_stripe, &s_fb[y * BOARD_LCD_H_RES], bytes);

        (void)xSemaphoreTake(s_flush_done_sem, 0);
        ESP_RETURN_ON_ERROR(esp_lcd_panel_draw_bitmap(s_panel_handle,
                                                      0, y,
                                                      BOARD_LCD_H_RES, y + rows,
                                                      s_dma_stripe),
                            TAG, "draw bitmap stripe y=%d failed", y);

        if (xSemaphoreTake(s_flush_done_sem, pdMS_TO_TICKS(500)) != pdTRUE) {
            ESP_LOGE(TAG, "SPI DMA flush timeout at y=%d", y);
            return ESP_ERR_TIMEOUT;
        }
    }
    return ESP_OK;
}
