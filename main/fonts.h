#pragma once

#include <stdint.h>

typedef struct {
    const uint8_t *table;
    uint16_t width;
    uint16_t height;
} bitmap_font_t;

extern const bitmap_font_t g_font8;
extern const bitmap_font_t g_font12;
extern const bitmap_font_t g_font16;
extern const bitmap_font_t g_font24;
