#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "app_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint8_t r;
    uint8_t g;
    uint8_t b;
} led_rgb_t;

typedef enum {
    LED_CONFIRM_NONE = 0,
    LED_CONFIRM_MODE_HOT,
    LED_CONFIRM_PROV_TOGGLE,
    LED_CONFIRM_BLE_CLEAR,
    LED_CONFIRM_REJECTED,
} led_confirm_kind_t;

typedef enum {
    LED_USB_FLASH_NONE = 0,
    LED_USB_FLASH_ATTACH,
    LED_USB_FLASH_DETACH,
} led_usb_flash_kind_t;

typedef struct {
    bool boot_error;
    bool switching_active;
    app_mode_t switching_target;
    bool btn_hold_pending;

    led_confirm_kind_t confirm_kind;
    app_mode_t confirm_mode;
    int64_t confirm_start_ms;
    int64_t confirm_until_ms;

    led_usb_flash_kind_t usb_flash_kind;
    int64_t usb_flash_start_ms;
    int64_t usb_flash_until_ms;

    int64_t last_tx_activity_ms;
} led_feedback_state_t;

#define LED_CONFIRM_HOT_SWITCH_MS   480LL
#define LED_CONFIRM_LONG_PRESS_MS   480LL
#define LED_CONFIRM_REJECT_MS       320LL
#define LED_USB_ATTACH_FLASH_MS     360LL
#define LED_USB_DETACH_FLASH_MS     240LL
#define LED_TX_ACTIVITY_WINDOW_MS   160LL

/**
 * Pure deterministic RGB status LED evaluator (Plan A: orthogonal Mode Color x Link/USB Rhythm).
 * Output channels are pre-scaled to 0..max_brightness.
 */
led_rgb_t led_status_eval(const app_status_t *st,
                          const led_feedback_state_t *fb,
                          int64_t now_ms,
                          uint8_t max_brightness);

/** Return unscaled full-intensity base color for a given operating mode. */
led_rgb_t led_status_mode_color(app_mode_t mode);

#ifdef __cplusplus
}
#endif
