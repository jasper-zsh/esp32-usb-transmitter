#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "usb_host_mgr.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Start Wi-Fi Universal HID TCP server (port 5555) for Linux /dev/uhid daemon. */
esp_err_t wifi_hid_bridge_start(void);

/** Stop Wi-Fi HID server and close any active host client socket (safe for hot-switch). */
void wifi_hid_bridge_stop(void);

/** True if a host client is currently connected to the Wi-Fi HID bridge. */
bool wifi_hid_bridge_has_client(void);

/** Notify connected host client of HID interface attach / detach / raw report. */
void wifi_hid_bridge_on_attach(const usb_hid_iface_info_t *info);
void wifi_hid_bridge_on_detach(uint8_t iface_num);
void wifi_hid_bridge_on_report(uint8_t iface_num, const uint8_t *data, size_t len);

#ifdef __cplusplus
}
#endif
