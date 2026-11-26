#include "ble_hid.h"
#include "board.h"
#include "ui_screen.h"

#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_check.h"
#include "esp_log.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "host/ble_hs.h"
#include "host/ble_store.h"
#include "host/util/util.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"

/* Provided by NimBLE NVS store component */
void ble_store_config_init(void);

static const char *TAG = "ble_hid";

#define BLE_HID_DEVICE_NAME     "ESP32-Touch"
#define BLE_HID_APPEARANCE      0x03C5 /* Digitizer Tablet / Touchscreen */

/* Standard 16-bit Bluetooth SIG Service & Characteristic UUIDs */
#define UUID16_SVC_DIS          0x180A
#define UUID16_SVC_BAS          0x180F
#define UUID16_SVC_HIDS         0x1812

#define UUID16_CHR_MANUF_NAME   0x2A29
#define UUID16_CHR_PNP_ID       0x2A50
#define UUID16_CHR_BATT_LEVEL   0x2A19

#define UUID16_CHR_HID_INFO     0x2A4A
#define UUID16_CHR_REPORT_MAP   0x2A4B
#define UUID16_CHR_HID_CTRL_PT  0x2A4C
#define UUID16_CHR_REPORT       0x2A4D
#define UUID16_CHR_PROTO_MODE   0x2A4E

#define UUID16_DSC_REPORT_REF   0x2908

/* Report Reference descriptor values: {report_id, report_type (1=In, 2=Out, 3=Feat)} */
static const uint8_t s_ref_touch_in[2]     = { BLE_HID_RPT_ID_TOUCH_INPUT,     0x01 };
static const uint8_t s_ref_touch_max[2]    = { BLE_HID_RPT_ID_TOUCH_MAX_FEAT,  0x03 };
static const uint8_t s_ref_touch_mode[2]   = { BLE_HID_RPT_ID_TOUCH_MODE_FEAT, 0x03 };
static const uint8_t s_ref_abs_mouse_in[2] = { BLE_HID_RPT_ID_ABS_MOUSE,       0x01 };
static const uint8_t s_ref_mouse_in[2]     = { BLE_HID_RPT_ID_MOUSE,           0x01 };
static const uint8_t s_ref_kbd_in[2]       = { BLE_HID_RPT_ID_KEYBOARD,        0x01 };
static const uint8_t s_ref_kbd_out[2]      = { BLE_HID_RPT_ID_KEYBOARD,        0x02 };

/* Static HID / DIS / BAS values */
static const uint8_t s_hid_info[4]  = { 0x11, 0x01, 0x00, 0x03 }; /* HID 1.11, RemoteWake | NormallyConnectable */
static const uint8_t s_pnp_id[7]    = { 0x02, 0xC0, 0x27, 0x59, 0x08, 0x50, 0x01 }; /* USB VID 27C0 PID 0859 v0150 */
static const char   *s_manuf_name   = BOARD_NAME;

static uint8_t s_protocol_mode = 0x01; /* Report Protocol Mode */
static uint8_t s_battery_level = 100;
static uint8_t s_feat_max_contacts = TOUCH_MAX_CONTACTS; /* 10 */
static uint8_t s_feat_dev_mode[2] = { 0x02, 0x00 };      /* Multi-Touch mode */
static uint8_t s_last_touch_report[BLE_HID_TOUCH_FRAME_LEN];
static uint8_t s_last_abs_mouse_report[BLE_HID_ABS_MOUSE_FRAME_LEN];
static uint8_t s_last_mouse_report[BLE_HID_MOUSE_FRAME_LEN];
static uint8_t s_last_kbd_report[BLE_HID_KBD_FRAME_LEN];
static uint8_t s_kbd_leds = 0;

/* Characteristic value handles populated by NimBLE */
static uint16_t s_hdl_touch_in     = 0;
static uint16_t s_hdl_abs_mouse_in = 0;
static uint16_t s_hdl_mouse_in     = 0;
static uint16_t s_hdl_kbd_in       = 0;
static uint16_t s_hdl_batt_lvl     = 0;

/* Connection state */
static uint8_t  s_own_addr_type = BLE_OWN_ADDR_PUBLIC;
static uint16_t s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
static bool     s_touch_notify = false;
static bool     s_abs_mouse_notify = false;
static bool     s_mouse_notify = false;
static bool     s_kbd_notify   = false;
static bool     s_host_wants_mt = false;
static bool     s_encrypted    = false;

typedef struct {
    ble_state_t state;
    bool encrypted;
    uint8_t bonds;
    const char *peer;
} ble_ui_ctx_t;

static void ble_ui_mutator(app_status_t *st, void *ctx)
{
    const ble_ui_ctx_t *b = (const ble_ui_ctx_t *)ctx;
    st->ble_state = b->state;
    st->ble_encrypted = b->encrypted;
    st->ble_bond_count = b->bonds;
    if (b->peer != NULL) {
        strlcpy(st->ble_peer_addr, b->peer, sizeof(st->ble_peer_addr));
    }
}

static uint8_t count_bonds(void)
{
    ble_addr_t peers[CONFIG_BT_NIMBLE_MAX_BONDS];
    int num = 0;
    if (ble_store_util_bonded_peers(peers, &num, CONFIG_BT_NIMBLE_MAX_BONDS) == 0 && num > 0) {
        return (uint8_t)num;
    }
    return 0;
}

static void publish_ble_ui(const char *peer_str)
{
    ble_state_t st = BLE_STATE_ADVERTISING;
    if (s_conn_handle != BLE_HS_CONN_HANDLE_NONE) {
        st = (s_touch_notify || s_abs_mouse_notify || s_mouse_notify || s_kbd_notify)
                 ? BLE_STATE_SUBSCRIBED
                 : BLE_STATE_CONNECTED;
    }
    ble_ui_ctx_t ctx = {
        .state = st,
        .encrypted = s_encrypted,
        .bonds = count_bonds(),
        .peer = peer_str,
    };
    ui_screen_update(ble_ui_mutator, &ctx);
}

static int gatt_static_read_cb(uint16_t conn_handle, uint16_t attr_handle,
                               struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    const uint16_t uuid16 = ble_uuid_u16(ctxt->chr->uuid);
    switch (uuid16) {
    case UUID16_CHR_MANUF_NAME:
        return os_mbuf_append(ctxt->om, s_manuf_name, strlen(s_manuf_name)) == 0
                   ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
    case UUID16_CHR_PNP_ID:
        return os_mbuf_append(ctxt->om, s_pnp_id, sizeof(s_pnp_id)) == 0
                   ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
    case UUID16_CHR_BATT_LEVEL:
        return os_mbuf_append(ctxt->om, &s_battery_level, sizeof(s_battery_level)) == 0
                   ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
    case UUID16_CHR_HID_INFO:
        return os_mbuf_append(ctxt->om, s_hid_info, sizeof(s_hid_info)) == 0
                   ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
    case UUID16_CHR_REPORT_MAP:
        return os_mbuf_append(ctxt->om, g_ble_hid_report_map, (uint16_t)g_ble_hid_report_map_len) == 0
                   ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
    case UUID16_CHR_PROTO_MODE:
        if (ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR) {
            return os_mbuf_append(ctxt->om, &s_protocol_mode, 1) == 0
                       ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
        }
        if (ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR) {
            uint16_t out_len = 0;
            (void)ble_hs_mbuf_to_flat(ctxt->om, &s_protocol_mode, 1, &out_len);
            return 0;
        }
        return BLE_ATT_ERR_UNLIKELY;
    case UUID16_CHR_HID_CTRL_PT:
        /* Accept suspend / exit suspend silently */
        return 0;
    default:
        (void)arg;
        return BLE_ATT_ERR_UNLIKELY;
    }
}

static int gatt_report_ref_cb(uint16_t conn_handle, uint16_t attr_handle,
                              struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    const uint8_t *ref = (const uint8_t *)arg;
    return os_mbuf_append(ctxt->om, ref, 2) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
}

static int gatt_report_access_cb(uint16_t conn_handle, uint16_t attr_handle,
                                 struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)conn_handle;
    (void)attr_handle;
    const uintptr_t tag = (uintptr_t)arg;

    if (ctxt->op == BLE_GATT_ACCESS_OP_READ_CHR) {
        switch (tag) {
        case BLE_HID_RPT_ID_TOUCH_INPUT:
            return os_mbuf_append(ctxt->om, s_last_touch_report, sizeof(s_last_touch_report)) == 0
                       ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
        case BLE_HID_RPT_ID_TOUCH_MAX_FEAT:
            /* Hosts querying Contact Count Maximum (e.g. Linux hid-multitouch, Windows) want Multi-Touch */
            s_host_wants_mt = true;
            return os_mbuf_append(ctxt->om, &s_feat_max_contacts, 1) == 0
                       ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
        case BLE_HID_RPT_ID_TOUCH_MODE_FEAT:
            return os_mbuf_append(ctxt->om, s_feat_dev_mode, sizeof(s_feat_dev_mode)) == 0
                       ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
        case BLE_HID_RPT_ID_ABS_MOUSE:
            return os_mbuf_append(ctxt->om, s_last_abs_mouse_report, sizeof(s_last_abs_mouse_report)) == 0
                       ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
        case BLE_HID_RPT_ID_MOUSE:
            return os_mbuf_append(ctxt->om, s_last_mouse_report, sizeof(s_last_mouse_report)) == 0
                       ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
        case BLE_HID_RPT_ID_KEYBOARD:
            return os_mbuf_append(ctxt->om, s_last_kbd_report, sizeof(s_last_kbd_report)) == 0
                       ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
        case 0x101: /* Keyboard Output LEDs */
            return os_mbuf_append(ctxt->om, &s_kbd_leds, 1) == 0
                       ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
        default:
            return BLE_ATT_ERR_UNLIKELY;
        }
    } else if (ctxt->op == BLE_GATT_ACCESS_OP_WRITE_CHR) {
        uint16_t out_len = 0;
        switch (tag) {
        case BLE_HID_RPT_ID_TOUCH_MODE_FEAT:
            (void)ble_hs_mbuf_to_flat(ctxt->om, s_feat_dev_mode, sizeof(s_feat_dev_mode), &out_len);
            if (out_len >= 1) {
                s_host_wants_mt = (s_feat_dev_mode[0] == 0x02U);
            }
            ESP_LOGI(TAG, "Host set Touch Device Mode: %u, id=%u (mt=%d)",
                     (unsigned)s_feat_dev_mode[0], (unsigned)s_feat_dev_mode[1], (int)s_host_wants_mt);
            return 0;
        case BLE_HID_RPT_ID_TOUCH_MAX_FEAT:
            (void)ble_hs_mbuf_to_flat(ctxt->om, &s_feat_max_contacts, 1, &out_len);
            return 0;
        case 0x101:
            (void)ble_hs_mbuf_to_flat(ctxt->om, &s_kbd_leds, 1, &out_len);
            return 0;
        default:
            return 0;
        }
    }
    return BLE_ATT_ERR_UNLIKELY;
}

static const struct ble_gatt_svc_def s_gatt_svcs[] = {
    /* Device Information Service (0x180A) */
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = BLE_UUID16_DECLARE(UUID16_SVC_DIS),
        .characteristics = (struct ble_gatt_chr_def[]) {
            {
                .uuid = BLE_UUID16_DECLARE(UUID16_CHR_MANUF_NAME),
                .access_cb = gatt_static_read_cb,
                .flags = BLE_GATT_CHR_F_READ,
            },
            {
                .uuid = BLE_UUID16_DECLARE(UUID16_CHR_PNP_ID),
                .access_cb = gatt_static_read_cb,
                .flags = BLE_GATT_CHR_F_READ,
            },
            { 0 }
        },
    },
    /* Battery Service (0x180F) */
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = BLE_UUID16_DECLARE(UUID16_SVC_BAS),
        .characteristics = (struct ble_gatt_chr_def[]) {
            {
                .uuid = BLE_UUID16_DECLARE(UUID16_CHR_BATT_LEVEL),
                .access_cb = gatt_static_read_cb,
                .val_handle = &s_hdl_batt_lvl,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY,
            },
            { 0 }
        },
    },
    /* HID Service (0x1812) */
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = BLE_UUID16_DECLARE(UUID16_SVC_HIDS),
        .characteristics = (struct ble_gatt_chr_def[]) {
            {
                .uuid = BLE_UUID16_DECLARE(UUID16_CHR_HID_INFO),
                .access_cb = gatt_static_read_cb,
                .flags = BLE_GATT_CHR_F_READ,
            },
            {
                .uuid = BLE_UUID16_DECLARE(UUID16_CHR_REPORT_MAP),
                .access_cb = gatt_static_read_cb,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_READ_ENC,
            },
            {
                .uuid = BLE_UUID16_DECLARE(UUID16_CHR_HID_CTRL_PT),
                .access_cb = gatt_static_read_cb,
                .flags = BLE_GATT_CHR_F_WRITE_NO_RSP,
            },
            {
                .uuid = BLE_UUID16_DECLARE(UUID16_CHR_PROTO_MODE),
                .access_cb = gatt_static_read_cb,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE_NO_RSP,
            },
            /* TouchScreen Input Report (ID 0x0D) */
            {
                .uuid = BLE_UUID16_DECLARE(UUID16_CHR_REPORT),
                .access_cb = gatt_report_access_cb,
                .arg = (void *)(uintptr_t)BLE_HID_RPT_ID_TOUCH_INPUT,
                .val_handle = &s_hdl_touch_in,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_READ_ENC | BLE_GATT_CHR_F_NOTIFY,
                .descriptors = (struct ble_gatt_dsc_def[]) {
                    {
                        .uuid = BLE_UUID16_DECLARE(UUID16_DSC_REPORT_REF),
                        .att_flags = BLE_ATT_F_READ | BLE_ATT_F_READ_ENC,
                        .access_cb = gatt_report_ref_cb,
                        .arg = (void *)s_ref_touch_in,
                    },
                    { 0 }
                },
            },
            /* TouchScreen Feature Report: Contact Count Max (ID 0x0A) */
            {
                .uuid = BLE_UUID16_DECLARE(UUID16_CHR_REPORT),
                .access_cb = gatt_report_access_cb,
                .arg = (void *)(uintptr_t)BLE_HID_RPT_ID_TOUCH_MAX_FEAT,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_READ_ENC |
                         BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_ENC,
                .descriptors = (struct ble_gatt_dsc_def[]) {
                    {
                        .uuid = BLE_UUID16_DECLARE(UUID16_DSC_REPORT_REF),
                        .att_flags = BLE_ATT_F_READ | BLE_ATT_F_READ_ENC,
                        .access_cb = gatt_report_ref_cb,
                        .arg = (void *)s_ref_touch_max,
                    },
                    { 0 }
                },
            },
            /* TouchScreen Feature Report: Device Mode (ID 0x21) */
            {
                .uuid = BLE_UUID16_DECLARE(UUID16_CHR_REPORT),
                .access_cb = gatt_report_access_cb,
                .arg = (void *)(uintptr_t)BLE_HID_RPT_ID_TOUCH_MODE_FEAT,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_READ_ENC |
                         BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_ENC,
                .descriptors = (struct ble_gatt_dsc_def[]) {
                    {
                        .uuid = BLE_UUID16_DECLARE(UUID16_DSC_REPORT_REF),
                        .att_flags = BLE_ATT_F_READ | BLE_ATT_F_READ_ENC,
                        .access_cb = gatt_report_ref_cb,
                        .arg = (void *)s_ref_touch_mode,
                    },
                    { 0 }
                },
            },
            /* Absolute Mouse Input Report (ID 0x08, macOS / single-touch pointer) */
            {
                .uuid = BLE_UUID16_DECLARE(UUID16_CHR_REPORT),
                .access_cb = gatt_report_access_cb,
                .arg = (void *)(uintptr_t)BLE_HID_RPT_ID_ABS_MOUSE,
                .val_handle = &s_hdl_abs_mouse_in,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_READ_ENC | BLE_GATT_CHR_F_NOTIFY,
                .descriptors = (struct ble_gatt_dsc_def[]) {
                    {
                        .uuid = BLE_UUID16_DECLARE(UUID16_DSC_REPORT_REF),
                        .att_flags = BLE_ATT_F_READ | BLE_ATT_F_READ_ENC,
                        .access_cb = gatt_report_ref_cb,
                        .arg = (void *)s_ref_abs_mouse_in,
                    },
                    { 0 }
                },
            },
            /* Mouse Input Report (ID 0x07) */
            {
                .uuid = BLE_UUID16_DECLARE(UUID16_CHR_REPORT),
                .access_cb = gatt_report_access_cb,
                .arg = (void *)(uintptr_t)BLE_HID_RPT_ID_MOUSE,
                .val_handle = &s_hdl_mouse_in,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_READ_ENC | BLE_GATT_CHR_F_NOTIFY,
                .descriptors = (struct ble_gatt_dsc_def[]) {
                    {
                        .uuid = BLE_UUID16_DECLARE(UUID16_DSC_REPORT_REF),
                        .att_flags = BLE_ATT_F_READ | BLE_ATT_F_READ_ENC,
                        .access_cb = gatt_report_ref_cb,
                        .arg = (void *)s_ref_mouse_in,
                    },
                    { 0 }
                },
            },
            /* Keyboard Input Report (ID 0x01) */
            {
                .uuid = BLE_UUID16_DECLARE(UUID16_CHR_REPORT),
                .access_cb = gatt_report_access_cb,
                .arg = (void *)(uintptr_t)BLE_HID_RPT_ID_KEYBOARD,
                .val_handle = &s_hdl_kbd_in,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_READ_ENC | BLE_GATT_CHR_F_NOTIFY,
                .descriptors = (struct ble_gatt_dsc_def[]) {
                    {
                        .uuid = BLE_UUID16_DECLARE(UUID16_DSC_REPORT_REF),
                        .att_flags = BLE_ATT_F_READ | BLE_ATT_F_READ_ENC,
                        .access_cb = gatt_report_ref_cb,
                        .arg = (void *)s_ref_kbd_in,
                    },
                    { 0 }
                },
            },
            /* Keyboard LED Output Report (ID 0x01) */
            {
                .uuid = BLE_UUID16_DECLARE(UUID16_CHR_REPORT),
                .access_cb = gatt_report_access_cb,
                .arg = (void *)(uintptr_t)0x101,
                .flags = BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_READ_ENC |
                         BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_NO_RSP | BLE_GATT_CHR_F_WRITE_ENC,
                .descriptors = (struct ble_gatt_dsc_def[]) {
                    {
                        .uuid = BLE_UUID16_DECLARE(UUID16_DSC_REPORT_REF),
                        .att_flags = BLE_ATT_F_READ | BLE_ATT_F_READ_ENC,
                        .access_cb = gatt_report_ref_cb,
                        .arg = (void *)s_ref_kbd_out,
                    },
                    { 0 }
                },
            },
            { 0 }
        },
    },
    { 0 }
};

static int ble_gap_event_cb(struct ble_gap_event *event, void *arg);

static void ble_hid_start_advertising(void)
{
    struct ble_hs_adv_fields fields;
    memset(&fields, 0, sizeof(fields));
    fields.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    fields.name = (uint8_t *)BLE_HID_DEVICE_NAME;
    fields.name_len = strlen(BLE_HID_DEVICE_NAME);
    fields.name_is_complete = 1;
    fields.appearance = BLE_HID_APPEARANCE;
    fields.appearance_is_present = 1;

    static const ble_uuid16_t hid_uuids[] = { BLE_UUID16_INIT(UUID16_SVC_HIDS) };
    fields.uuids16 = (ble_uuid16_t *)hid_uuids;
    fields.num_uuids16 = 1;
    fields.uuids16_is_complete = 1;

    int rc = ble_gap_adv_set_fields(&fields);
    if (rc != 0) {
        ESP_LOGE(TAG, "ble_gap_adv_set_fields failed: rc=%d", rc);
        return;
    }

    struct ble_gap_adv_params adv_params;
    memset(&adv_params, 0, sizeof(adv_params));
    adv_params.conn_mode = BLE_GAP_CONN_MODE_UND;
    adv_params.disc_mode = BLE_GAP_DISC_MODE_GEN;
    adv_params.itvl_min = BLE_GAP_ADV_FAST_INTERVAL1_MIN;
    adv_params.itvl_max = BLE_GAP_ADV_FAST_INTERVAL1_MAX;

    rc = ble_gap_adv_start(s_own_addr_type, NULL, BLE_HS_FOREVER,
                           &adv_params, ble_gap_event_cb, NULL);
    if (rc != 0 && rc != BLE_HS_EALREADY) {
        ESP_LOGE(TAG, "ble_gap_adv_start failed: rc=%d", rc);
    } else {
        ESP_LOGI(TAG, "BLE HOGP advertising as '%s' (ReportMap=%u B)",
                 BLE_HID_DEVICE_NAME, (unsigned)g_ble_hid_report_map_len);
    }
    publish_ble_ui("");
}

static void format_peer_addr(const ble_addr_t *addr, char *buf, size_t sz)
{
    snprintf(buf, sz, "%02X:%02X:%02X:%02X:%02X:%02X",
             addr->val[5], addr->val[4], addr->val[3],
             addr->val[2], addr->val[1], addr->val[0]);
}

static int ble_gap_event_cb(struct ble_gap_event *event, void *arg)
{
    (void)arg;
    struct ble_gap_conn_desc desc;

    switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (event->connect.status == 0) {
            s_conn_handle = event->connect.conn_handle;
            s_encrypted = false;
            char peer_str[20] = "Connected";
            if (ble_gap_conn_find(s_conn_handle, &desc) == 0) {
                format_peer_addr(&desc.peer_id_addr, peer_str, sizeof(peer_str));
                s_encrypted = desc.sec_state.encrypted;
            }
            ESP_LOGI(TAG, "BLE peer connected: %s (handle=%u)", peer_str, (unsigned)s_conn_handle);
            /* Initiate security / bonding required by BlueZ HOG & macOS/Windows */
            (void)ble_gap_security_initiate(s_conn_handle);
            publish_ble_ui(peer_str);
        } else {
            s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
            ble_hid_start_advertising();
        }
        return 0;

    case BLE_GAP_EVENT_DISCONNECT:
        ESP_LOGI(TAG, "BLE disconnected (reason=0x%02x)", (unsigned)event->disconnect.reason);
        s_conn_handle = BLE_HS_CONN_HANDLE_NONE;
        s_touch_notify = false;
        s_abs_mouse_notify = false;
        s_mouse_notify = false;
        s_kbd_notify = false;
        s_host_wants_mt = false;
        s_encrypted = false;
        ble_hid_start_advertising();
        return 0;

    case BLE_GAP_EVENT_ENC_CHANGE:
        if (event->enc_change.status == 0 && ble_gap_conn_find(event->enc_change.conn_handle, &desc) == 0) {
            s_encrypted = desc.sec_state.encrypted;
            char peer_str[20];
            format_peer_addr(&desc.peer_id_addr, peer_str, sizeof(peer_str));
            ESP_LOGI(TAG, "BLE encryption changed: enc=%d bonded=%d",
                     desc.sec_state.encrypted, desc.sec_state.bonded);
            if (s_encrypted) {
                /* Request fast 7.5ms - 11.25ms connection interval for smooth touch dragging */
                struct ble_gap_upd_params params = {
                    .itvl_min = 6,   /* 6 * 1.25ms = 7.5ms */
                    .itvl_max = 9,   /* 9 * 1.25ms = 11.25ms */
                    .latency = 0,
                    .supervision_timeout = 400,
                    .min_ce_len = 0,
                    .max_ce_len = 0,
                };
                (void)ble_gap_update_params(event->enc_change.conn_handle, &params);
            }
            publish_ble_ui(peer_str);
        }
        return 0;

    case BLE_GAP_EVENT_SUBSCRIBE:
        if (event->subscribe.attr_handle == s_hdl_touch_in) {
            s_touch_notify = event->subscribe.cur_notify != 0;
            ESP_LOGI(TAG, "BLE Touch notify=%d", s_touch_notify);
        } else if (event->subscribe.attr_handle == s_hdl_abs_mouse_in) {
            s_abs_mouse_notify = event->subscribe.cur_notify != 0;
            ESP_LOGI(TAG, "BLE AbsMouse notify=%d", s_abs_mouse_notify);
        } else if (event->subscribe.attr_handle == s_hdl_mouse_in) {
            s_mouse_notify = event->subscribe.cur_notify != 0;
            ESP_LOGI(TAG, "BLE Mouse notify=%d", s_mouse_notify);
        } else if (event->subscribe.attr_handle == s_hdl_kbd_in) {
            s_kbd_notify = event->subscribe.cur_notify != 0;
            ESP_LOGI(TAG, "BLE Kbd notify=%d", s_kbd_notify);
        }
        publish_ble_ui(NULL);
        return 0;

    case BLE_GAP_EVENT_REPEAT_PAIRING:
        if (ble_gap_conn_find(event->repeat_pairing.conn_handle, &desc) == 0) {
            (void)ble_store_util_delete_peer(&desc.peer_id_addr);
        }
        return BLE_GAP_REPEAT_PAIRING_RETRY;

    case BLE_GAP_EVENT_MTU:
        ESP_LOGI(TAG, "BLE MTU updated: %u", (unsigned)event->mtu.value);
        return 0;

    default:
        return 0;
    }
}

static void ble_on_reset(int reason)
{
    ESP_LOGW(TAG, "NimBLE host reset: reason=%d", reason);
}

static void ble_on_sync(void)
{
    int rc = ble_hs_util_ensure_addr(0);
    if (rc != 0) {
        ESP_LOGE(TAG, "ble_hs_util_ensure_addr failed: %d", rc);
        return;
    }
    rc = ble_hs_id_infer_auto(0, &s_own_addr_type);
    if (rc != 0) {
        ESP_LOGE(TAG, "ble_hs_id_infer_auto failed: %d", rc);
        return;
    }
    ble_hid_start_advertising();
}

static void nimble_host_task(void *param)
{
    (void)param;
    nimble_port_run();
    nimble_port_freertos_deinit();
}

esp_err_t ble_hid_start(void)
{
    ESP_RETURN_ON_ERROR(nimble_port_init(), TAG, "nimble_port_init failed");

    ble_hs_cfg.reset_cb = ble_on_reset;
    ble_hs_cfg.sync_cb = ble_on_sync;
    ble_hs_cfg.store_status_cb = ble_store_util_status_rr;

    /* Just Works Bonding + LE Secure Connections (required by BlueZ HOGP) */
    ble_hs_cfg.sm_io_cap = BLE_SM_IO_CAP_NO_IO;
    ble_hs_cfg.sm_bonding = 1;
    ble_hs_cfg.sm_mitm = 0;
    ble_hs_cfg.sm_sc = 1;
    ble_hs_cfg.sm_our_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;

    ble_svc_gap_init();
    ble_svc_gatt_init();

    int rc = ble_gatts_count_cfg(s_gatt_svcs);
    ESP_RETURN_ON_FALSE(rc == 0, ESP_FAIL, TAG, "ble_gatts_count_cfg failed: %d", rc);
    rc = ble_gatts_add_svcs(s_gatt_svcs);
    ESP_RETURN_ON_FALSE(rc == 0, ESP_FAIL, TAG, "ble_gatts_add_svcs failed: %d", rc);

    rc = ble_svc_gap_device_name_set(BLE_HID_DEVICE_NAME);
    ESP_RETURN_ON_FALSE(rc == 0, ESP_FAIL, TAG, "set device name failed: %d", rc);
    (void)ble_svc_gap_device_appearance_set(BLE_HID_APPEARANCE);

    ble_store_config_init();
    nimble_port_freertos_init(nimble_host_task);
    return ESP_OK;
}

bool ble_hid_is_ready(void)
{
    return (s_conn_handle != BLE_HS_CONN_HANDLE_NONE) &&
           (s_touch_notify || s_abs_mouse_notify || s_mouse_notify);
}

bool ble_hid_host_wants_multitouch(void)
{
    return s_host_wants_mt;
}

static esp_err_t send_notify(uint16_t val_handle, bool subscribed,
                             const uint8_t *data, size_t len)
{
    const uint16_t conn_hdl = s_conn_handle;
    if (conn_hdl == BLE_HS_CONN_HANDLE_NONE || !subscribed || val_handle == 0) {
        return ESP_ERR_INVALID_STATE;
    }
    struct os_mbuf *om = ble_hs_mbuf_from_flat(data, (uint16_t)len);
    if (om == NULL) {
        return ESP_ERR_NO_MEM;
    }
    int rc = ble_gatts_notify_custom(conn_hdl, val_handle, om);
    return (rc == 0) ? ESP_OK : ESP_FAIL;
}

esp_err_t ble_hid_send_touch(const uint8_t frame[BLE_HID_TOUCH_FRAME_LEN])
{
    memcpy(s_last_touch_report, frame, BLE_HID_TOUCH_FRAME_LEN);
    return send_notify(s_hdl_touch_in, s_touch_notify, frame, BLE_HID_TOUCH_FRAME_LEN);
}

esp_err_t ble_hid_send_abs_mouse(const uint8_t frame[BLE_HID_ABS_MOUSE_FRAME_LEN])
{
    memcpy(s_last_abs_mouse_report, frame, BLE_HID_ABS_MOUSE_FRAME_LEN);
    return send_notify(s_hdl_abs_mouse_in, s_abs_mouse_notify, frame, BLE_HID_ABS_MOUSE_FRAME_LEN);
}

esp_err_t ble_hid_send_mouse(const uint8_t frame[BLE_HID_MOUSE_FRAME_LEN])
{
    memcpy(s_last_mouse_report, frame, BLE_HID_MOUSE_FRAME_LEN);
    return send_notify(s_hdl_mouse_in, s_mouse_notify, frame, BLE_HID_MOUSE_FRAME_LEN);
}

esp_err_t ble_hid_send_keyboard(const uint8_t frame[BLE_HID_KBD_FRAME_LEN])
{
    memcpy(s_last_kbd_report, frame, BLE_HID_KBD_FRAME_LEN);
    return send_notify(s_hdl_kbd_in, s_kbd_notify, frame, BLE_HID_KBD_FRAME_LEN);
}

void ble_hid_clear_bonds(void)
{
    ESP_LOGW(TAG, "Clearing all BLE bonds from NVS");
    const uint16_t conn_hdl = s_conn_handle;
    bool was_connected = (conn_hdl != BLE_HS_CONN_HANDLE_NONE);
    if (was_connected) {
        int rc = ble_gap_terminate(conn_hdl, BLE_ERR_REM_USER_CONN_TERM);
        if (rc != 0) {
            was_connected = false;
        }
    } else {
        (void)ble_gap_adv_stop();
    }
    (void)ble_store_clear();
    ui_screen_toast("BLE Bonds Cleared", 2000);
    if (!was_connected) {
        ble_hid_start_advertising();
    }
}
