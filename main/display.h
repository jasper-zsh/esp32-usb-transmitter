#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "fonts.h"

/** Convert 8-bit RGB to native RGB565 (0xRRRRRGGGGGGBBBBB). */
static inline uint16_t display_rgb565(uint8_t r, uint8_t g, uint8_t b)
{
    return (uint16_t)(((uint16_t)(r & 0xF8) << 8) |
                      ((uint16_t)(g & 0xFC) << 3) |
                      ((uint16_t)(b >> 3)));
}

/* Standard RGB565 color constants */
#define DISPLAY_COLOR_BLACK     0x0000U
#define DISPLAY_COLOR_WHITE     0xFFFFU
#define DISPLAY_COLOR_RED       0xF800U
#define DISPLAY_COLOR_GREEN     0x07E0U
#define DISPLAY_COLOR_BLUE      0x001FU

/**
 * Initialize SPI2, ST7789P3 panel, LEDC backlight (kept OFF), and DMA framebuffer.
 * Call display_flush() then display_set_backlight() to reveal the first frame cleanly.
 */
esp_err_t display_init(void);

/** Turn ST7789 display output on/off (DISPON / DISPOFF). */
esp_err_t display_set_power(bool on);

/** Set backlight brightness via LEDC PWM (0 = off, 100 = full brightness). */
esp_err_t display_set_backlight(uint8_t percent);

/** Fill entire framebuffer with color. */
void display_clear(uint16_t color);

/** Draw filled rectangle (clipped to screen bounds). */
void display_fill_rect(int x, int y, int w, int h, uint16_t color);

/** Draw 1-pixel hollow rectangle border (clipped to screen bounds). */
void display_draw_rect(int x, int y, int w, int h, uint16_t color);

/** Draw horizontal line of width w (clipped to screen bounds). */
void display_draw_hline(int x, int y, int w, uint16_t color);

/** Draw vertical line of height h (clipped to screen bounds). */
void display_draw_vline(int x, int y, int h, uint16_t color);

/** Draw ASCII text at (x, y). If transparent_bg is true, background pixels are untouched. */
void display_draw_text(int x, int y, const char *text, const bitmap_font_t *font,
                       uint16_t fg, uint16_t bg, bool transparent_bg);

/** Draw horizontally centered ASCII text at y. */
void display_draw_text_centered(int y, const char *text, const bitmap_font_t *font,
                                uint16_t fg, uint16_t bg, bool transparent_bg);

/** Flush full framebuffer to ST7789P3 GRAM over SPI DMA and wait for completion. */
esp_err_t display_flush(void);
