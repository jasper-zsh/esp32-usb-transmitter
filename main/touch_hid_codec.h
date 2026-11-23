#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* BLE HOGP Report IDs declared in g_ble_hid_report_map */
#define BLE_HID_RPT_ID_KEYBOARD         0x01
#define BLE_HID_RPT_ID_MOUSE            0x07
#define BLE_HID_RPT_ID_ABS_MOUSE        0x08
#define BLE_HID_RPT_ID_TOUCH_MAX_FEAT   0x0A
#define BLE_HID_RPT_ID_TOUCH_INPUT      0x0D
#define BLE_HID_RPT_ID_TOUCH_MODE_FEAT  0x21

/* BLE HIDS GATT payload lengths (Report ID byte is stripped per Bluetooth HIDS 1.0 spec) */
#define BLE_HID_TOUCH_SLOTS_PER_FRAME   5
#define BLE_HID_TOUCH_FRAME_LEN         28  /* 5 * 5B fingers + 2B scan_time + 1B contact_count */
#define BLE_HID_MOUSE_FRAME_LEN         4   /* 1B buttons + 1B dx + 1B dy + 1B wheel */
#define BLE_HID_ABS_MOUSE_FRAME_LEN     6   /* 1B buttons + 2B abs X + 2B abs Y + 1B wheel */
#define BLE_HID_KBD_FRAME_LEN           8   /* 1B mods + 1B reserved + 6B keycodes */

/* Target logical coordinate range advertised by BLE HOGP Touchscreen (matches wch.cn 27c0:0859) */
#define BLE_HID_TOUCH_LOGICAL_MAX_X     16383U
#define BLE_HID_TOUCH_LOGICAL_MAX_Y     9599U

#define TOUCH_MAX_CONTACTS              10

typedef enum {
    HID_IFACE_KIND_OTHER = 0,
    HID_IFACE_KIND_TOUCHSCREEN,
    HID_IFACE_KIND_MOUSE,
    HID_IFACE_KIND_KEYBOARD,
} hid_iface_kind_t;

typedef struct {
    hid_iface_kind_t kind;
    uint8_t input_report_id;      /**< 0 if device does not use Report IDs */
    bool has_report_id;
    bool mouse_is_absolute;
    uint8_t touch_slots;          /**< Number of Finger logical collections (e.g. 10) */
    uint16_t logical_max_x;       /**< Logical X max (e.g. 16383) */
    uint16_t logical_max_y;       /**< Logical Y max (e.g. 9599) */
    uint8_t feat_max_contacts_id; /**< Feature Report ID for Contact Count Maximum (0x0A) */
    uint8_t feat_dev_mode_id;     /**< Feature Report ID for Device Mode (0x21) */
} hid_iface_meta_t;

typedef struct {
    bool tip_switch;
    uint8_t contact_id;
    uint16_t x;
    uint16_t y;
} touch_contact_t;

typedef struct {
    uint8_t count;                /**< Number of entries populated in contacts[] (up to 10) */
    uint8_t reported_contact_cnt; /**< Raw Contact Count field from device report */
    uint16_t scan_time;
    touch_contact_t contacts[TOUCH_MAX_CONTACTS];
} touch_frame_t;

/** Tracks previously active contact IDs so finger-lift events are cleanly emitted in BLE Hybrid frames. */
typedef struct {
    uint16_t prev_active_mask; /**< Bitmask of contact_id (0..15) pressed in previous frame */
    uint16_t last_x[16];
    uint16_t last_y[16];
    uint16_t last_scan_time;
} touch_ble_tracker_t;

/** Composite BLE HOGP Report Map (< 512 bytes): 5-slot Hybrid TouchScreen + Mouse + Keyboard. */
extern const uint8_t g_ble_hid_report_map[];
extern const size_t g_ble_hid_report_map_len;

/**
 * Inspect an arbitrary USB HID Report Descriptor and extract interface classification
 * and coordinate/report metadata.
 */
void hid_desc_inspect(const uint8_t *desc, size_t len, hid_iface_meta_t *out_meta);

/**
 * Decode a USB HID multi-touch input report (specifically wch.cn 27c0:0859 54-byte Report ID 0x0D
 * and compatible 5-byte-per-finger digitizer reports) into touch_frame_t, scaling X/Y to
 * BLE_HID_TOUCH_LOGICAL_MAX_{X,Y} when source ranges differ.
 */
bool touch_hid_decode_report(const hid_iface_meta_t *meta,
                             const uint8_t *report, size_t len,
                             touch_frame_t *out_frame);

/**
 * Convert a decoded touch_frame_t (up to 10 contacts) into 1 or 2 28-byte BLE HOGP
 * Hybrid Touchscreen payloads (WITHOUT leading Report ID byte).
 *
 * Returns number of BLE frames generated (0, 1, or 2).
 */
size_t touch_hid_encode_ble_frames(touch_ble_tracker_t *tracker,
                                   const touch_frame_t *frame,
                                   uint8_t out_frames[2][BLE_HID_TOUCH_FRAME_LEN]);

/**
 * Generate a clean all-fingers-up BLE HOGP release frame if any contacts were still pressed
 * (e.g. when USB device detaches while touching). Returns 1 if a release frame was generated, else 0.
 */
size_t touch_hid_encode_ble_release_all(touch_ble_tracker_t *tracker,
                                        uint8_t out_frame[BLE_HID_TOUCH_FRAME_LEN]);

/**
 * Normalize a standard USB HID relative mouse report into 4-byte BLE HOGP mouse payload
 * [buttons, dx, dy, wheel]. Returns true if valid.
 */
bool hid_mouse_to_ble_frame(const hid_iface_meta_t *meta,
                            const uint8_t *report, size_t len,
                            uint8_t out_frame[BLE_HID_MOUSE_FRAME_LEN]);

/**
 * Decode a USB HID absolute mouse report (e.g. wch.cn 27c0:0859 IF#2 Report ID 0x07, 7 bytes)
 * into a 6-byte BLE HOGP absolute mouse payload [buttons, X_lo, X_hi, Y_lo, Y_hi, wheel] and
 * optionally a 1-contact touch_frame_t for UI / TouchScreen fallback.
 */
bool hid_abs_mouse_decode_report(const hid_iface_meta_t *meta,
                                 const uint8_t *report, size_t len,
                                 uint8_t out_ble_abs[BLE_HID_ABS_MOUSE_FRAME_LEN],
                                 touch_frame_t *out_touch_frame);

/**
 * Project the primary contact of a decoded touch_frame_t into a 6-byte BLE HOGP absolute
 * mouse payload so hosts without HID Digitizer TouchScreen support (e.g. macOS) still track
 * cursor position and clicks.
 */
void touch_primary_to_ble_abs_mouse(const touch_frame_t *frame,
                                    uint16_t *last_x, uint16_t *last_y,
                                    uint8_t out_ble_abs[BLE_HID_ABS_MOUSE_FRAME_LEN]);

/**
 * Normalize a standard USB HID keyboard report into 8-byte BLE HOGP keyboard payload.
 * Returns true if valid.
 */
bool hid_kbd_to_ble_frame(const hid_iface_meta_t *meta,
                          const uint8_t *report, size_t len,
                          uint8_t out_frame[BLE_HID_KBD_FRAME_LEN]);

#ifdef __cplusplus
}
#endif
