#include "touch_hid_codec.h"

#include <string.h>

/*
 * Single compact 5-byte Finger logical collection (47 bytes in descriptor):
 *   Byte 0: bit0 = Tip Switch (0..1), bit1..3 = Const pad, bit4..7 = Contact ID (0..15)
 *   Byte 1..2: X (uint16 LE, Logical 0..16383)
 *   Byte 3..4: Y (uint16 LE, Logical 0..9599)
 * Logical Min(0) is hoisted once before the 5 finger collections to keep the composite
 * Report Map (TouchScreen + Abs Mouse + Rel Mouse + Keyboard) safely below the Bluetooth
 * GATT 512-byte attribute limit.
 */
#define BLE_HID_FINGER_BLOCK \
    0x05, 0x0D,             /* Usage Page (Digitizer) */ \
    0x09, 0x22,             /* Usage (Finger) */ \
    0xA1, 0x02,             /* Collection (Logical) */ \
    0x09, 0x42,             /*   Usage (Tip Switch) */ \
    0x25, 0x01,             /*   Logical Maximum (1) */ \
    0x75, 0x01,             /*   Report Size (1) */ \
    0x95, 0x01,             /*   Report Count (1) */ \
    0x81, 0x02,             /*   Input (Data, Var, Abs) */ \
    0x95, 0x03,             /*   Report Count (3) */ \
    0x81, 0x03,             /*   Input (Const, Var, Abs) */ \
    0x09, 0x51,             /*   Usage (Contact Identifier) */ \
    0x75, 0x04,             /*   Report Size (4) */ \
    0x25, 0x0F,             /*   Logical Maximum (15) */ \
    0x95, 0x01,             /*   Report Count (1) */ \
    0x81, 0x02,             /*   Input (Data, Var, Abs) */ \
    0x05, 0x01,             /*   Usage Page (Generic Desktop) */ \
    0x09, 0x30,             /*   Usage (X) */ \
    0x75, 0x10,             /*   Report Size (16) */ \
    0x26, 0xFF, 0x3F,       /*   Logical Maximum (16383) */ \
    0x81, 0x02,             /*   Input (Data, Var, Abs) */ \
    0x09, 0x31,             /*   Usage (Y) */ \
    0x26, 0x7F, 0x25,       /*   Logical Maximum (9599) */ \
    0x81, 0x02,             /*   Input (Data, Var, Abs) */ \
    0xC0                    /* End Collection */

const uint8_t g_ble_hid_report_map[] = {
    /* ==================== Collection 1: 5-Slot Hybrid TouchScreen ==================== */
    0x05, 0x0D,             /* Usage Page (Digitizer) */
    0x09, 0x04,             /* Usage (Touch Screen) */
    0xA1, 0x01,             /* Collection (Application) */
    0x85, BLE_HID_RPT_ID_TOUCH_INPUT, /* Report ID (0x0D) */
    0x15, 0x00,             /* Logical Minimum (0) */

    BLE_HID_FINGER_BLOCK,
    BLE_HID_FINGER_BLOCK,
    BLE_HID_FINGER_BLOCK,
    BLE_HID_FINGER_BLOCK,
    BLE_HID_FINGER_BLOCK,

    0x05, 0x0D,             /* Usage Page (Digitizer) */
    0x27, 0xFF, 0xFF, 0x00, 0x00, /* Logical Maximum (65535) */
    0x75, 0x10,             /* Report Size (16) */
    0x95, 0x01,             /* Report Count (1) */
    0x09, 0x56,             /* Usage (Scan Time) */
    0x81, 0x02,             /* Input (Data, Var, Abs) -> 2 bytes */

    0x09, 0x54,             /* Usage (Contact Count) */
    0x25, 0x7F,             /* Logical Maximum (127) */
    0x75, 0x08,             /* Report Size (8) */
    0x95, 0x01,             /* Report Count (1) */
    0x81, 0x02,             /* Input (Data, Var, Abs) -> 1 byte (total 28B payload) */

    /* Feature Report 0x0A: Contact Count Maximum (1 byte) */
    0x85, BLE_HID_RPT_ID_TOUCH_MAX_FEAT,
    0x09, 0x55,             /* Usage (Contact Count Maximum) */
    0x25, 0x0F,             /* Logical Maximum (15) */
    0x95, 0x01,             /* Report Count (1) */
    0xB1, 0x02,             /* Feature (Data, Var, Abs) */
    0xC0,                   /* End Collection (Touch Screen) */

    /* Device Configuration Collection: Feature Report 0x21 (2 bytes: Mode + ID) */
    0x05, 0x0D,             /* Usage Page (Digitizer) */
    0x09, 0x0E,             /* Usage (Device Configuration) */
    0xA1, 0x01,             /* Collection (Application) */
    0x85, BLE_HID_RPT_ID_TOUCH_MODE_FEAT,
    0x09, 0x22,             /* Usage (Finger) */
    0xA1, 0x00,             /* Collection (Physical) */
    0x09, 0x52,             /*   Usage (Device Mode) */
    0x09, 0x53,             /*   Usage (Device Identifier) */
    0x15, 0x00,             /*   Logical Minimum (0) */
    0x25, 0x0A,             /*   Logical Maximum (10) */
    0x75, 0x08,             /*   Report Size (8) */
    0x95, 0x02,             /*   Report Count (2) */
    0xB1, 0x02,             /*   Feature (Data, Var, Abs) */
    0xC0,                   /* End Collection */
    0xC0,                   /* End Collection */

    /* ==================== Collection 2: Absolute Mouse (6B payload, macOS & single-touch) ==================== */
    0x05, 0x01,             /* Usage Page (Generic Desktop) */
    0x09, 0x02,             /* Usage (Mouse) */
    0xA1, 0x01,             /* Collection (Application) */
    0x85, BLE_HID_RPT_ID_ABS_MOUSE,
    0x09, 0x01,             /*   Usage (Pointer) */
    0xA1, 0x00,             /*   Collection (Physical) */
    0x05, 0x09,             /*     Usage Page (Button) */
    0x19, 0x01,             /*     Usage Min (1) */
    0x29, 0x03,             /*     Usage Max (3) */
    0x15, 0x00,             /*     Logical Min (0) */
    0x25, 0x01,             /*     Logical Max (1) */
    0x75, 0x01,             /*     Report Size (1) */
    0x95, 0x03,             /*     Report Count (3) */
    0x81, 0x02,             /*     Input (Data, Var, Abs) */
    0x95, 0x05,             /*     Report Count (5) */
    0x81, 0x03,             /*     Input (Const, Var, Abs) */
    0x05, 0x01,             /*     Usage Page (Generic Desktop) */
    0x09, 0x30,             /*     Usage (X) */
    0x75, 0x10,             /*     Report Size (16) */
    0x95, 0x01,             /*     Report Count (1) */
    0x26, 0xFF, 0x3F,       /*     Logical Max (16383) */
    0x81, 0x02,             /*     Input (Data, Var, Abs) */
    0x09, 0x31,             /*     Usage (Y) */
    0x26, 0x7F, 0x25,       /*     Logical Max (9599) */
    0x81, 0x02,             /*     Input (Data, Var, Abs) */
    0x09, 0x38,             /*     Usage (Wheel) */
    0x15, 0x81,             /*     Logical Min (-127) */
    0x25, 0x7F,             /*     Logical Max (127) */
    0x75, 0x08,             /*     Report Size (8) */
    0x81, 0x06,             /*     Input (Data, Var, Rel) */
    0xC0,                   /*   End Collection */
    0xC0,                   /* End Collection */

    /* ==================== Collection 3: Relative Mouse (4B payload) ==================== */
    0x05, 0x01,             /* Usage Page (Generic Desktop) */
    0x09, 0x02,             /* Usage (Mouse) */
    0xA1, 0x01,             /* Collection (Application) */
    0x85, BLE_HID_RPT_ID_MOUSE,
    0x09, 0x01,             /*   Usage (Pointer) */
    0xA1, 0x00,             /*   Collection (Physical) */
    0x05, 0x09,             /*     Usage Page (Button) */
    0x19, 0x01,             /*     Usage Min (1) */
    0x29, 0x03,             /*     Usage Max (3) */
    0x15, 0x00,             /*     Logical Min (0) */
    0x25, 0x01,             /*     Logical Max (1) */
    0x75, 0x01,             /*     Report Size (1) */
    0x95, 0x03,             /*     Report Count (3) */
    0x81, 0x02,             /*     Input (Data, Var, Abs) */
    0x95, 0x05,             /*     Report Count (5) */
    0x81, 0x03,             /*     Input (Const, Var, Abs) */
    0x05, 0x01,             /*     Usage Page (Generic Desktop) */
    0x09, 0x30,             /*     Usage (X) */
    0x09, 0x31,             /*     Usage (Y) */
    0x09, 0x38,             /*     Usage (Wheel) */
    0x15, 0x81,             /*     Logical Min (-127) */
    0x25, 0x7F,             /*     Logical Max (127) */
    0x75, 0x08,             /*     Report Size (8) */
    0x95, 0x03,             /*     Report Count (3) */
    0x81, 0x06,             /*     Input (Data, Var, Rel) */
    0xC0,                   /*   End Collection */
    0xC0,                   /* End Collection */

    /* ==================== Collection 3: Standard Keyboard (8B in / 1B out) ==================== */
    0x05, 0x01,             /* Usage Page (Generic Desktop) */
    0x09, 0x06,             /* Usage (Keyboard) */
    0xA1, 0x01,             /* Collection (Application) */
    0x85, BLE_HID_RPT_ID_KEYBOARD,
    0x05, 0x07,             /*   Usage Page (Keyboard/Keypad) */
    0x19, 0xE0,             /*   Usage Min (Left Control) */
    0x29, 0xE7,             /*   Usage Max (Right GUI) */
    0x15, 0x00,             /*   Logical Min (0) */
    0x25, 0x01,             /*   Logical Max (1) */
    0x75, 0x01,             /*   Report Size (1) */
    0x95, 0x08,             /*   Report Count (8) */
    0x81, 0x02,             /*   Input (Data, Var, Abs) - Modifiers */
    0x95, 0x01,             /*   Report Count (1) */
    0x75, 0x08,             /*   Report Size (8) */
    0x81, 0x03,             /*   Input (Const, Var, Abs) - Reserved */
    0x95, 0x05,             /*   Report Count (5) */
    0x75, 0x01,             /*   Report Size (1) */
    0x05, 0x08,             /*   Usage Page (LEDs) */
    0x19, 0x01,             /*   Usage Min (Num Lock) */
    0x29, 0x05,             /*   Usage Max (Kana) */
    0x91, 0x02,             /*   Output (Data, Var, Abs) - LEDs */
    0x95, 0x01,             /*   Report Count (1) */
    0x75, 0x03,             /*   Report Size (3) */
    0x91, 0x03,             /*   Output (Const, Var, Abs) - LED pad */
    0x95, 0x06,             /*   Report Count (6) */
    0x75, 0x08,             /*   Report Size (8) */
    0x15, 0x00,             /*   Logical Min (0) */
    0x25, 0x65,             /*   Logical Max (101) */
    0x05, 0x07,             /*   Usage Page (Keyboard/Keypad) */
    0x19, 0x00,             /*   Usage Min (0) */
    0x29, 0x65,             /*   Usage Max (101) */
    0x81, 0x00,             /*   Input (Data, Array) - Keycodes */
    0xC0                    /* End Collection */
};

const size_t g_ble_hid_report_map_len = sizeof(g_ble_hid_report_map);

_Static_assert(sizeof(g_ble_hid_report_map) <= 512,
               "BLE GATT Report Map attribute must not exceed 512 bytes");

void hid_desc_inspect(const uint8_t *desc, size_t len, hid_iface_meta_t *out_meta)
{
    if (out_meta == NULL) {
        return;
    }
    memset(out_meta, 0, sizeof(*out_meta));
    if (desc == NULL || len == 0) {
        return;
    }

    uint32_t usage_page = 0;
    uint32_t logical_max = 0;
    uint8_t cur_report_id = 0;
    uint32_t local_usages[16];
    size_t local_usage_cnt = 0;
    int collection_depth = 0;

    size_t i = 0;
    while (i < len) {
        uint8_t prefix = desc[i++];
        if (prefix == 0xFE) {
            /* Long item */
            if (i + 2 > len) break;
            uint8_t dsz = desc[i];
            i += 2 + dsz;
            continue;
        }
        uint8_t bsize = prefix & 0x03U;
        if (bsize == 3U) bsize = 4U;
        uint8_t btype = (prefix >> 2) & 0x03U;
        uint8_t btag  = (prefix >> 4) & 0x0FU;

        if (i + bsize > len) break;
        uint32_t uval = 0;
        for (uint8_t k = 0; k < bsize; k++) {
            uval |= ((uint32_t)desc[i + k]) << (8U * k);
        }
        i += bsize;

        if (btype == 1U) { /* Global */
            switch (btag) {
            case 0x0: usage_page = uval; break;
            case 0x2: logical_max = uval; break;
            case 0x8:
                cur_report_id = (uint8_t)(uval & 0xFFU);
                out_meta->has_report_id = true;
                break;
            default: break;
            }
        } else if (btype == 2U) { /* Local */
            if (btag == 0x0 && local_usage_cnt < 16U) {
                local_usages[local_usage_cnt++] = uval;
            }
        } else if (btype == 0U) { /* Main */
            if (btag == 0xA) { /* Collection */
                uint32_t top_usage = (local_usage_cnt > 0) ? local_usages[0] : 0;
                if (collection_depth == 0 && uval == 0x01U) {
                    /* Top-level Application Collection */
                    if (usage_page == 0x0DU && top_usage == 0x04U) {
                        out_meta->kind = HID_IFACE_KIND_TOUCHSCREEN;
                    } else if (out_meta->kind == HID_IFACE_KIND_OTHER) {
                        if (usage_page == 0x01U && top_usage == 0x02U) {
                            out_meta->kind = HID_IFACE_KIND_MOUSE;
                        } else if (usage_page == 0x01U && top_usage == 0x06U) {
                            out_meta->kind = HID_IFACE_KIND_KEYBOARD;
                        }
                    }
                } else if (usage_page == 0x0DU && top_usage == 0x22U && uval == 0x02U) {
                    /* Logical Finger collection inside Touchscreen */
                    if (out_meta->touch_slots < 255U) {
                        out_meta->touch_slots++;
                    }
                }
                collection_depth++;
            } else if (btag == 0xC) { /* End Collection */
                if (collection_depth > 0) {
                    collection_depth--;
                }
            } else if (btag == 0x8) { /* Input */
                if (out_meta->input_report_id == 0 && cur_report_id != 0) {
                    out_meta->input_report_id = cur_report_id;
                }
                for (size_t u = 0; u < local_usage_cnt; u++) {
                    if (usage_page == 0x01U && local_usages[u] == 0x30U) { /* X */
                        if (out_meta->logical_max_x == 0 && logical_max <= 65535U) {
                            out_meta->logical_max_x = (uint16_t)logical_max;
                        }
                        if (out_meta->kind == HID_IFACE_KIND_MOUSE && (uval & 0x04U) == 0U) {
                            out_meta->mouse_is_absolute = true;
                        }
                    } else if (usage_page == 0x01U && local_usages[u] == 0x31U) { /* Y */
                        if (out_meta->logical_max_y == 0 && logical_max <= 65535U) {
                            out_meta->logical_max_y = (uint16_t)logical_max;
                        }
                    }
                }
            } else if (btag == 0xB) { /* Feature */
                for (size_t u = 0; u < local_usage_cnt; u++) {
                    if (usage_page == 0x0DU && local_usages[u] == 0x55U) {
                        out_meta->feat_max_contacts_id = cur_report_id;
                    } else if (usage_page == 0x0DU && local_usages[u] == 0x52U) {
                        out_meta->feat_dev_mode_id = cur_report_id;
                    }
                }
            }
            local_usage_cnt = 0;
        }
    }
}

static uint16_t scale_coord(uint16_t val, uint16_t src_max, uint16_t dst_max)
{
    if (src_max == 0 || src_max == dst_max) {
        return (val > dst_max) ? dst_max : val;
    }
    if (val >= src_max) {
        return dst_max;
    }
    return (uint16_t)(((uint32_t)val * (uint32_t)dst_max) / (uint32_t)src_max);
}

bool touch_hid_decode_report(const hid_iface_meta_t *meta,
                             const uint8_t *report, size_t len,
                             touch_frame_t *out_frame)
{
    if (meta == NULL || report == NULL || out_frame == NULL ||
        meta->kind != HID_IFACE_KIND_TOUCHSCREEN) {
        return false;
    }

    size_t off = 0;
    if (meta->has_report_id) {
        if (len < 1 || (meta->input_report_id != 0 && report[0] != meta->input_report_id)) {
            return false;
        }
        off = 1;
    }

    const uint8_t slots = (meta->touch_slots > 0 && meta->touch_slots <= TOUCH_MAX_CONTACTS)
                              ? meta->touch_slots
                              : TOUCH_MAX_CONTACTS;

    /* Expected layout matching wch.cn 27c0:0859 (5B per slot + 2B scan_time + 1B contact_count) */
    const size_t min_expected = off + (size_t)slots * 5U + 3U;
    if (len < min_expected) {
        return false;
    }

    memset(out_frame, 0, sizeof(*out_frame));

    const uint16_t src_max_x = (meta->logical_max_x > 0) ? meta->logical_max_x : BLE_HID_TOUCH_LOGICAL_MAX_X;
    const uint16_t src_max_y = (meta->logical_max_y > 0) ? meta->logical_max_y : BLE_HID_TOUCH_LOGICAL_MAX_Y;

    for (uint8_t s = 0; s < slots; s++) {
        const uint8_t *p = &report[off + (size_t)s * 5U];
        const uint8_t flags = p[0];
        const bool tip = (flags & 0x01U) != 0U;
        const uint8_t cid = (uint8_t)((flags >> 4) & 0x0FU);
        const uint16_t raw_x = (uint16_t)p[1] | ((uint16_t)p[2] << 8);
        const uint16_t raw_y = (uint16_t)p[3] | ((uint16_t)p[4] << 8);

        /* Skip completely empty slots */
        if (!tip && cid == 0 && raw_x == 0 && raw_y == 0) {
            continue;
        }

        touch_contact_t *c = &out_frame->contacts[out_frame->count++];
        c->tip_switch = tip;
        c->contact_id = cid;
        c->x = scale_coord(raw_x, src_max_x, BLE_HID_TOUCH_LOGICAL_MAX_X);
        c->y = scale_coord(raw_y, src_max_y, BLE_HID_TOUCH_LOGICAL_MAX_Y);
    }

    const size_t tail = off + (size_t)slots * 5U;
    out_frame->scan_time = (uint16_t)report[tail] | ((uint16_t)report[tail + 1] << 8);
    out_frame->reported_contact_cnt = report[tail + 2];
    return true;
}

static void pack_ble_touch_frame(const touch_contact_t *items, size_t item_cnt,
                                 uint16_t scan_time, uint8_t contact_count_field,
                                 uint8_t out_frame[BLE_HID_TOUCH_FRAME_LEN])
{
    memset(out_frame, 0, BLE_HID_TOUCH_FRAME_LEN);
    const size_t n = (item_cnt > BLE_HID_TOUCH_SLOTS_PER_FRAME)
                         ? BLE_HID_TOUCH_SLOTS_PER_FRAME
                         : item_cnt;
    for (size_t i = 0; i < n; i++) {
        uint8_t *p = &out_frame[i * 5U];
        p[0] = (uint8_t)((items[i].tip_switch ? 0x01U : 0x00U) |
                         ((items[i].contact_id & 0x0FU) << 4));
        p[1] = (uint8_t)(items[i].x & 0xFFU);
        p[2] = (uint8_t)((items[i].x >> 8) & 0xFFU);
        p[3] = (uint8_t)(items[i].y & 0xFFU);
        p[4] = (uint8_t)((items[i].y >> 8) & 0xFFU);
    }
    out_frame[25] = (uint8_t)(scan_time & 0xFFU);
    out_frame[26] = (uint8_t)((scan_time >> 8) & 0xFFU);
    out_frame[27] = contact_count_field;
}

size_t touch_hid_encode_ble_frames(touch_ble_tracker_t *tracker,
                                   const touch_frame_t *frame,
                                   uint8_t out_frames[2][BLE_HID_TOUCH_FRAME_LEN])
{
    if (tracker == NULL || frame == NULL || out_frames == NULL) {
        return 0;
    }

    /*
     * Build unified list of contacts to emit:
     * 1. All contacts present in the incoming USB report (pressed or explicit lift)
     * 2. Any contact_id that was pressed in the previous frame but vanished without an explicit tip=0
     */
    touch_contact_t emit[TOUCH_MAX_CONTACTS];
    size_t emit_cnt = 0;
    uint16_t cur_active_mask = 0;
    uint16_t seen_in_report_mask = 0;

    for (uint8_t i = 0; i < frame->count && emit_cnt < TOUCH_MAX_CONTACTS; i++) {
        const touch_contact_t *c = &frame->contacts[i];
        const uint8_t cid = c->contact_id & 0x0FU;
        seen_in_report_mask |= (uint16_t)(1U << cid);

        if (c->tip_switch) {
            cur_active_mask |= (uint16_t)(1U << cid);
            tracker->last_x[cid] = c->x;
            tracker->last_y[cid] = c->y;
            emit[emit_cnt++] = *c;
        } else if ((tracker->prev_active_mask & (uint16_t)(1U << cid)) != 0U) {
            /* Explicit finger lift for previously pressed contact */
            emit[emit_cnt++] = *c;
        }
    }

    /* Synthesize lift events for previously pressed contacts omitted from current report */
    uint16_t vanished = (uint16_t)(tracker->prev_active_mask & ~seen_in_report_mask);
    for (uint8_t cid = 0; cid < 16U && vanished != 0U && emit_cnt < TOUCH_MAX_CONTACTS; cid++) {
        if ((vanished & (uint16_t)(1U << cid)) != 0U) {
            touch_contact_t lift = {
                .tip_switch = false,
                .contact_id = cid,
                .x = tracker->last_x[cid],
                .y = tracker->last_y[cid],
            };
            emit[emit_cnt++] = lift;
            vanished &= (uint16_t)~(1U << cid);
        }
    }

    const bool had_prev = (tracker->prev_active_mask != 0U);
    tracker->prev_active_mask = cur_active_mask;
    tracker->last_scan_time = frame->scan_time;

    if (emit_cnt == 0 && !had_prev) {
        return 0;
    }

    if (emit_cnt <= BLE_HID_TOUCH_SLOTS_PER_FRAME) {
        pack_ble_touch_frame(emit, emit_cnt, frame->scan_time, (uint8_t)emit_cnt, out_frames[0]);
        return 1;
    }

    /* Hybrid Multi-Touch split across 2 reports:
     * Frame 0 reports total contact count (emit_cnt) + first 5 contacts.
     * Frame 1 reports contact_count = 0 (Hybrid continuation) + remaining contacts. */
    pack_ble_touch_frame(emit, BLE_HID_TOUCH_SLOTS_PER_FRAME,
                         frame->scan_time, (uint8_t)emit_cnt, out_frames[0]);
    pack_ble_touch_frame(&emit[BLE_HID_TOUCH_SLOTS_PER_FRAME],
                         emit_cnt - BLE_HID_TOUCH_SLOTS_PER_FRAME,
                         frame->scan_time, 0, out_frames[1]);
    return 2;
}

size_t touch_hid_encode_ble_release_all(touch_ble_tracker_t *tracker,
                                        uint8_t out_frame[BLE_HID_TOUCH_FRAME_LEN])
{
    if (tracker == NULL || out_frame == NULL || tracker->prev_active_mask == 0U) {
        return 0;
    }
    touch_contact_t lifts[BLE_HID_TOUCH_SLOTS_PER_FRAME];
    size_t cnt = 0;
    for (uint8_t cid = 0; cid < 16U && cnt < BLE_HID_TOUCH_SLOTS_PER_FRAME; cid++) {
        if ((tracker->prev_active_mask & (uint16_t)(1U << cid)) != 0U) {
            lifts[cnt].tip_switch = false;
            lifts[cnt].contact_id = cid;
            lifts[cnt].x = tracker->last_x[cid];
            lifts[cnt].y = tracker->last_y[cid];
            cnt++;
        }
    }
    tracker->prev_active_mask = 0U;
    tracker->last_scan_time++;
    pack_ble_touch_frame(lifts, cnt, tracker->last_scan_time, (uint8_t)cnt, out_frame);
    return 1;
}

bool hid_mouse_to_ble_frame(const hid_iface_meta_t *meta,
                            const uint8_t *report, size_t len,
                            uint8_t out_frame[BLE_HID_MOUSE_FRAME_LEN])
{
    if (meta == NULL || report == NULL || out_frame == NULL ||
        meta->kind != HID_IFACE_KIND_MOUSE || meta->mouse_is_absolute) {
        return false;
    }
    size_t off = meta->has_report_id ? 1U : 0U;
    if (len < off + 3U) {
        return false;
    }
    out_frame[0] = report[off] & 0x07U;
    out_frame[1] = report[off + 1U];
    out_frame[2] = report[off + 2U];
    out_frame[3] = (len >= off + 4U) ? report[off + 3U] : 0U;
    return true;
}

bool hid_abs_mouse_decode_report(const hid_iface_meta_t *meta,
                                 const uint8_t *report, size_t len,
                                 uint8_t out_ble_abs[BLE_HID_ABS_MOUSE_FRAME_LEN],
                                 touch_frame_t *out_touch_frame)
{
    if (meta == NULL || report == NULL ||
        meta->kind != HID_IFACE_KIND_MOUSE || !meta->mouse_is_absolute) {
        return false;
    }

    size_t off = 0;
    if (meta->has_report_id) {
        if (len < 1 || (meta->input_report_id != 0 && report[0] != meta->input_report_id)) {
            return false;
        }
        off = 1;
    }
    if (len < off + 5U) {
        return false;
    }

    const uint8_t buttons = report[off] & 0x07U;
    const uint16_t raw_x = (uint16_t)report[off + 1U] | ((uint16_t)report[off + 2U] << 8);
    const uint16_t raw_y = (uint16_t)report[off + 3U] | ((uint16_t)report[off + 4U] << 8);
    const uint8_t wheel = (len >= off + 6U) ? report[off + 5U] : 0U;

    const uint16_t src_max_x = (meta->logical_max_x > 0) ? meta->logical_max_x : BLE_HID_TOUCH_LOGICAL_MAX_X;
    const uint16_t src_max_y = (meta->logical_max_y > 0) ? meta->logical_max_y : BLE_HID_TOUCH_LOGICAL_MAX_Y;
    const uint16_t x = scale_coord(raw_x, src_max_x, BLE_HID_TOUCH_LOGICAL_MAX_X);
    const uint16_t y = scale_coord(raw_y, src_max_y, BLE_HID_TOUCH_LOGICAL_MAX_Y);

    if (out_ble_abs != NULL) {
        out_ble_abs[0] = buttons;
        out_ble_abs[1] = (uint8_t)(x & 0xFFU);
        out_ble_abs[2] = (uint8_t)((x >> 8) & 0xFFU);
        out_ble_abs[3] = (uint8_t)(y & 0xFFU);
        out_ble_abs[4] = (uint8_t)((y >> 8) & 0xFFU);
        out_ble_abs[5] = wheel;
    }

    if (out_touch_frame != NULL) {
        memset(out_touch_frame, 0, sizeof(*out_touch_frame));
        const bool tip = (buttons & 0x01U) != 0U;
        out_touch_frame->count = 1;
        out_touch_frame->reported_contact_cnt = tip ? 1 : 0;
        out_touch_frame->contacts[0].tip_switch = tip;
        out_touch_frame->contacts[0].contact_id = 0;
        out_touch_frame->contacts[0].x = x;
        out_touch_frame->contacts[0].y = y;
    }
    return true;
}

void touch_primary_to_ble_abs_mouse(const touch_frame_t *frame,
                                    uint16_t *last_x, uint16_t *last_y,
                                    uint8_t out_ble_abs[BLE_HID_ABS_MOUSE_FRAME_LEN])
{
    if (frame == NULL || out_ble_abs == NULL) {
        return;
    }
    uint8_t buttons = 0;
    uint16_t x = (last_x != NULL) ? *last_x : 0;
    uint16_t y = (last_y != NULL) ? *last_y : 0;

    for (uint8_t i = 0; i < frame->count; i++) {
        if (frame->contacts[i].tip_switch) {
            buttons = 0x01U;
            x = frame->contacts[i].x;
            y = frame->contacts[i].y;
            break;
        }
    }
    if (buttons == 0 && frame->count > 0) {
        x = frame->contacts[0].x;
        y = frame->contacts[0].y;
    }
    if (last_x != NULL) *last_x = x;
    if (last_y != NULL) *last_y = y;

    out_ble_abs[0] = buttons;
    out_ble_abs[1] = (uint8_t)(x & 0xFFU);
    out_ble_abs[2] = (uint8_t)((x >> 8) & 0xFFU);
    out_ble_abs[3] = (uint8_t)(y & 0xFFU);
    out_ble_abs[4] = (uint8_t)((y >> 8) & 0xFFU);
    out_ble_abs[5] = 0;
}

bool hid_kbd_to_ble_frame(const hid_iface_meta_t *meta,
                          const uint8_t *report, size_t len,
                          uint8_t out_frame[BLE_HID_KBD_FRAME_LEN])
{
    if (meta == NULL || report == NULL || out_frame == NULL ||
        meta->kind != HID_IFACE_KIND_KEYBOARD) {
        return false;
    }
    size_t off = meta->has_report_id ? 1U : 0U;
    if (len < off + BLE_HID_KBD_FRAME_LEN) {
        return false;
    }
    memcpy(out_frame, &report[off], BLE_HID_KBD_FRAME_LEN);
    return true;
}
