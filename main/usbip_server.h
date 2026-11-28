#pragma once

#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Start standard Linux USB/IP v1.1.1 TCP server on port 3240. */
esp_err_t usbip_server_start(void);

/** Stop USB/IP server and cleanly cancel any in-flight URBs (safe for hot-switch). */
void usbip_server_stop(void);

/** True if a Linux vhci-hcd client is actively imported to the USB device. */
bool usbip_server_has_client(void);

/** Notify USB/IP server when the physical USB device attaches or detaches. */
void usbip_server_on_usb_event(bool attached);

/** Notify USB/IP server when Wi-Fi STA drops so any active TCP session closes promptly. */
void usbip_server_on_wifi_disconnected(void);

#ifdef __cplusplus
}
#endif
