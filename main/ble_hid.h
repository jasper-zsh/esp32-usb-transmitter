#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "touch_hid_codec.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Initialize native NimBLE HOGP Peripheral (HID over GATT: TouchScreen + Mouse + Keyboard).
 * Must ONLY be called when running in APP_MODE_BLE_HID (Wi-Fi is not started in this mode).
 */
esp_err_t ble_hid_start(void);

/** True if a BLE central is connected and has subscribed to touch or mouse input notifications. */
bool ble_hid_is_ready(void);

/**
 * True if the connected BLE host enabled Digitizer Multi-Touch (e.g. Linux hid-multitouch
 * or Windows reading ContactCountMax 0x0A / writing Device Mode 0x21 = 0x02).
 * False for hosts like macOS that rely on the Absolute Mouse collection instead.
 */
bool ble_hid_host_wants_multitouch(void);

/** Send a 28-byte BLE HOGP Touchscreen Input Report payload (Report ID 0x0D stripped). */
esp_err_t ble_hid_send_touch(const uint8_t frame[BLE_HID_TOUCH_FRAME_LEN]);

/** Send a 6-byte BLE HOGP Absolute Mouse Input Report payload (Report ID 0x08 stripped). */
esp_err_t ble_hid_send_abs_mouse(const uint8_t frame[BLE_HID_ABS_MOUSE_FRAME_LEN]);
esp_err_t ble_hid_send_mouse(const uint8_t frame[BLE_HID_MOUSE_FRAME_LEN]);

/** Send a 4-byte BLE HOGP Mouse Input Report payload (Report ID 0x07 stripped). */

/** Send an 8-byte BLE HOGP Keyboard Input Report payload (Report ID 0x01 stripped). */
esp_err_t ble_hid_send_keyboard(const uint8_t frame[BLE_HID_KBD_FRAME_LEN]);

/** Disconnect any active peer, erase all on-chip NVS BLE bonds, and restart advertising. */
void ble_hid_clear_bonds(void);

#ifdef __cplusplus
}
#endif
