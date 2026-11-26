#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    BUTTON_EVENT_SHORT_PRESS   = 0, /**< Released after 50ms..1200ms -> cycle mode */
    BUTTON_EVENT_LONG_PRESS    = 1, /**< Held >= 3000ms -> context action (BLE clear / Wi-Fi SoftAP setup) */
    BUTTON_EVENT_HOLD_PENDING  = 2, /**< Crossed > 1200ms toward long press -> pre-trigger UI feedback */
    BUTTON_EVENT_HOLD_CANCELED = 3, /**< Released between 1200ms..3000ms before long press fired */
} button_event_t;

typedef void (*button_event_cb_t)(button_event_t event, void *ctx);

/**
 * Initialize BOOT button (GPIO0, active LOW, external 10k pull-up) and start debounced monitor task.
 * Short press fires ONLY after button release so soft-reboots never occur while GPIO0 is held low.
 */
esp_err_t button_mgr_init(button_event_cb_t cb, void *ctx);

#ifdef __cplusplus
}
#endif
