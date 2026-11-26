#pragma once

#include "driver/gpio.h"
#include "driver/spi_master.h"

/**
 * Waveshare ESP32-S3-GEEK (PCB V1.1) hardware definitions.
 * Single source of truth: docs/HARDWARE.md & docs/reference/ESP32-S3-GEEK-Schematic1.pdf
 */

#define BOARD_NAME              "ESP32-S3-GEEK"
#define BOARD_HAS_DISPLAY       1
#define BOARD_HAS_RGB_LED       0

/* 1.14" IPS LCD (ST7789P3, native 135x240, default landscape 240x135) */
#define BOARD_LCD_SPI_HOST      SPI2_HOST
#define BOARD_LCD_PIXEL_CLK_HZ  (40 * 1000 * 1000)

#define BOARD_LCD_PIN_MOSI      GPIO_NUM_11
#define BOARD_LCD_PIN_CLK       GPIO_NUM_12
#define BOARD_LCD_PIN_CS        GPIO_NUM_10
#define BOARD_LCD_PIN_DC        GPIO_NUM_8
#define BOARD_LCD_PIN_RST       GPIO_NUM_9
#define BOARD_LCD_PIN_BL        GPIO_NUM_7   /* Active HIGH via SS8050 NPN; 10k pull-up on base */

#define BOARD_LCD_H_RES         240
#define BOARD_LCD_V_RES         135
#define BOARD_LCD_X_GAP         40
#define BOARD_LCD_Y_GAP         53

/* User / Boot button (active LOW, external 10k pull-up) */
#define BOARD_PIN_BOOT_BTN      GPIO_NUM_0

/* Onboard TF card slot (TF-110, no external pull-ups, CD tied to GND) */
#define BOARD_SD_PIN_CLK        GPIO_NUM_36
#define BOARD_SD_PIN_CMD_MOSI   GPIO_NUM_35
#define BOARD_SD_PIN_D0_MISO    GPIO_NUM_37
#define BOARD_SD_PIN_D1         GPIO_NUM_33
#define BOARD_SD_PIN_D2         GPIO_NUM_38
#define BOARD_SD_PIN_D3_CS      GPIO_NUM_34

/* External SH1.0 headers */
#define BOARD_I2C_PIN_SDA       GPIO_NUM_16  /* H1 pin 3 */
#define BOARD_I2C_PIN_SCL       GPIO_NUM_17  /* H1 pin 4 */
#define BOARD_EXT_GPIO_13       GPIO_NUM_13  /* H2 pin 1 (ADC2_CH2) */
#define BOARD_EXT_GPIO_14       GPIO_NUM_14  /* H2 pin 2 (ADC2_CH3) */
#define BOARD_EXT_GPIO_6        GPIO_NUM_6   /* H2 pin 3 (ADC1_CH5) */
#define BOARD_UART0_PIN_TX      GPIO_NUM_43  /* H3 pin 3 */
#define BOARD_UART0_PIN_RX      GPIO_NUM_44  /* H3 pin 1 */
