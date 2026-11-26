#pragma once

#include "driver/gpio.h"

/**
 * Waveshare ESP32-S3-Zero (ESP32-S3FH4R2, bare board) hardware definitions.
 * Single source of truth: docs/HARDWARE_ZERO.md & docs/reference/ESP32-S3-Zero-Sch.pdf
 */

#define BOARD_NAME              "ESP32-S3-Zero"
#define BOARD_HAS_DISPLAY       0
#define BOARD_HAS_RGB_LED       1

/* User / Boot button (K2, active LOW, external 10k pull-up R3 to 3V3) */
#define BOARD_PIN_BOOT_BTN      GPIO_NUM_0

/* Onboard addressable RGB LED (U1: WS2812B-0807 / XL-0807RGBC-WS2812B, 1k pull-up R1, VDD=3V3) */
#define BOARD_PIN_RGB_LED       GPIO_NUM_21

/* UART0 header pins (TX via 499R series R6) */
#define BOARD_UART0_PIN_TX      GPIO_NUM_43
#define BOARD_UART0_PIN_RX      GPIO_NUM_44
