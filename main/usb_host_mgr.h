#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "usb/usb_host.h"
#include "app_types.h"
#include "touch_hid_codec.h"
#include "usbip_proto.h"

#ifdef __cplusplus
extern "C" {
#endif

#define USB_HOST_MAX_HID_IFACES     4
#define USB_HOST_MAX_RDESC_LEN      1024
#define USB_HOST_MAX_USBIP_IFACES   8

typedef enum {
    USB_BACKEND_NONE = 0,
    USB_BACKEND_HID,
    USB_BACKEND_USBIP,
} usb_backend_mode_t;

typedef struct {
    uint8_t iface_num;
    uint16_t vid;
    uint16_t pid;
    uint16_t bcd_device;
    char product[APP_USB_STR_MAX_LEN];
    hid_iface_meta_t meta;
    uint16_t rdesc_len;
    uint8_t rdesc[USB_HOST_MAX_RDESC_LEN];
} usb_hid_iface_info_t;

typedef struct {
    void (*on_hid_attach)(const usb_hid_iface_info_t *info);
    void (*on_hid_detach)(uint8_t iface_num);
    void (*on_hid_report)(uint8_t iface_num, const hid_iface_meta_t *meta,
                          const uint8_t *data, size_t len);
} usb_hid_callbacks_t;

typedef void (*usb_raw_dev_event_cb_t)(bool attached);

/** Install ESP-IDF USB Host library (with Hub support) and start daemon + client tasks. */
esp_err_t usb_host_mgr_start(usb_backend_mode_t initial_backend);

/** Register callbacks for HID backend mode (WIFI_HID or BLE_HID). */
void usb_host_mgr_set_hid_callbacks(const usb_hid_callbacks_t *cbs);

/** Register attach/detach notification callback for USB/IP raw backend mode. */
void usb_host_mgr_set_raw_callback(usb_raw_dev_event_cb_t cb);

/** Hot-switch active backend between USB_BACKEND_HID and USB_BACKEND_USBIP without rebooting. */
esp_err_t usb_host_mgr_set_backend(usb_backend_mode_t backend);

/* ---------- HID Backend Helpers ---------- */

/** Replay attach notifications for all currently active HID interfaces to a newly connected client. */
void usb_host_mgr_hid_replay_attached(void (*cb)(const usb_hid_iface_info_t *info, void *ctx),
                                      void *ctx);

/** Send HID Class SET_REPORT (rtype: UHID_RTYPE_FEATURE/OUTPUT/INPUT) over EP0. */
esp_err_t usb_host_mgr_hid_set_report(uint8_t iface_num, uint8_t rtype, uint8_t report_id,
                                      const uint8_t *data, size_t len);

/** Execute HID Class GET_REPORT over EP0. */
esp_err_t usb_host_mgr_hid_get_report(uint8_t iface_num, uint8_t rtype, uint8_t report_id,
                                      uint8_t *out_buf, size_t max_len, size_t *out_len);

/* ---------- Raw USB/IP Backend Helpers ---------- */

bool usb_host_mgr_has_device(void);

bool usb_host_mgr_get_raw_dev_info(usbip_device_info_t *out_dev,
                                   usbip_iface_info_t *out_ifaces,
                                   size_t max_ifaces,
                                   size_t *out_iface_count);

bool usb_host_mgr_raw_get_handles(usb_host_client_handle_t *out_client,
                                  usb_device_handle_t *out_dev,
                                  uint8_t *out_mps0);

/** Claim all default-alt interfaces of the active configuration for USB/IP. */
esp_err_t usb_host_mgr_raw_claim_all(void);

/** Release all interfaces currently claimed by USB/IP. */
void usb_host_mgr_raw_release_all(void);

/** Handle USB SET_INTERFACE(iface_num, alt_setting) by releasing and re-claiming. */
esp_err_t usb_host_mgr_raw_set_interface(uint8_t iface_num, uint8_t alt_setting);

/** Look up endpoint wMaxPacketSize (and optional owning iface_num) in active config. */
bool usb_host_mgr_raw_find_ep_mps(uint8_t ep_addr, uint16_t *out_mps, uint8_t *out_iface);

/** Clear a halted DWC2 endpoint pipe back to ACTIVE without resetting data toggle (for transient bus errors). */
esp_err_t usb_host_mgr_raw_endpoint_clear(uint8_t ep_addr);

/** Halt, flush, and clear an endpoint pipe while preserving data toggle (for UNLINK and teardown). */
esp_err_t usb_host_mgr_raw_endpoint_reset(uint8_t ep_addr);

/** Halt, flush, reset data toggle to DATA0, and clear pipe (after device ACKs CLEAR_FEATURE ENDPOINT_HALT). */
esp_err_t usb_host_mgr_raw_endpoint_clear_halt(uint8_t ep_addr);

#ifdef __cplusplus
}
#endif
