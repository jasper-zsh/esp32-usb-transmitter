#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "app_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Initialize ST7789P3 display (240x135) and start throttled status UI refresh task.
 * Maintains a thread-safe app_status_t snapshot shared across Wi-Fi, BLE, and USB modules.
 */
esp_err_t ui_screen_init(app_mode_t initial_mode);

/** Acquire thread-safe copy of current status snapshot. */
void ui_screen_get_status(app_status_t *out_status);

/** Mutate status snapshot atomically via callback and schedule UI refresh. */
typedef void (*ui_status_mutator_t)(app_status_t *st, void *ctx);
void ui_screen_update(ui_status_mutator_t mutator, void *ctx);

typedef enum {
    UI_FEEDBACK_USB_ATTACH = 0,
    UI_FEEDBACK_USB_DETACH,
    UI_FEEDBACK_MODE_HOT_SWITCH,
    UI_FEEDBACK_PROV_TOGGLE,
    UI_FEEDBACK_BLE_CLEAR_BONDS,
    UI_FEEDBACK_ACTION_REJECTED,
} ui_feedback_event_t;

/** Notify UI of BOOT button long-press pending state (held >1.2s toward 3.0s trigger). */
void ui_screen_notify_button_hold(bool pending);

/** Trigger short visual feedback on headless/LED boards (no-op on LCD boards). */
void ui_screen_notify_event(ui_feedback_event_t ev);

/** Show a temporary bottom banner toast for duration_ms (e.g. "Mode -> BLE HID"). */
void ui_screen_toast(const char *msg, uint32_t duration_ms);

/** Immediately flush a modal status screen (useful right before esp_restart). */
void ui_screen_show_switching(app_mode_t target_mode);

/** Halt background UI refreshes and display a fatal boot diagnostic screen on LCD. */
void ui_screen_show_boot_error(const char *step, esp_err_t err, size_t free_int_bytes);

#ifdef __cplusplus
}
#endif
