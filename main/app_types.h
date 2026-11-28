#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Operating modes selectable via BOOT button (GPIO0) and persisted in on-chip NVS. */
typedef enum {
    APP_MODE_WIFI_USBIP = 0, /**< Wi-Fi STA (multi-SSID) + USB/IP server (arbitrary FS/LS USB) */
    APP_MODE_WIFI_HID   = 1, /**< Wi-Fi STA (multi-SSID) + Universal USB HID over TCP -> Linux /dev/uhid */
    APP_MODE_BLE_HID    = 2, /**< NimBLE HOGP Peripheral (direct BLE HID Touch/Mouse/Kbd, Wi-Fi off) */
    APP_MODE_COUNT      = 3,
} app_mode_t;

static inline bool app_mode_is_wifi(app_mode_t mode)
{
    return (mode == APP_MODE_WIFI_USBIP) || (mode == APP_MODE_WIFI_HID);
}

static inline const char *app_mode_name(app_mode_t mode)
{
    switch (mode) {
    case APP_MODE_WIFI_USBIP: return "WIFI USB/IP";
    case APP_MODE_WIFI_HID:   return "WIFI HID";
    case APP_MODE_BLE_HID:    return "BLE HID";
    default:                  return "UNKNOWN";
    }
}

static inline const char *app_mode_cli_name(app_mode_t mode)
{
    switch (mode) {
    case APP_MODE_WIFI_USBIP: return "usbip";
    case APP_MODE_WIFI_HID:   return "hid";
    case APP_MODE_BLE_HID:    return "ble";
    default:                  return "unknown";
    }
}

#define APP_MAX_WIFI_PROFILES   8
#define APP_SSID_MAX_LEN        32
#define APP_PASS_MAX_LEN        64
#define APP_USB_STR_MAX_LEN     48

#define APP_USBIP_TCP_PORT      3240
#define APP_WIFI_HID_TCP_PORT   5555
#define APP_CONFIG_HTTP_PORT    80

typedef struct {
    uint8_t priority;                      /**< 1 = highest priority, 99 = lowest */
    bool enabled;
    char ssid[APP_SSID_MAX_LEN + 1];
    char password[APP_PASS_MAX_LEN + 1];
} wifi_profile_t;

typedef struct {
    app_mode_t mode;
    uint8_t wifi_count;
    wifi_profile_t wifi_profiles[APP_MAX_WIFI_PROFILES];
} app_config_t;

typedef enum {
    NET_STATE_OFF = 0,
    NET_STATE_NO_PROFILES,
    NET_STATE_SCANNING,
    NET_STATE_CONNECTING,
    NET_STATE_CONNECTED,
    NET_STATE_PROVISIONING,
} net_state_t;

typedef enum {
    BLE_STATE_OFF = 0,
    BLE_STATE_ADVERTISING,
    BLE_STATE_CONNECTED,
    BLE_STATE_SUBSCRIBED,
} ble_state_t;

#define APP_UI_MAX_TOUCH_PTS    10

#define APP_HID_KIND_BIT_TOUCH  (1U << 0)
#define APP_HID_KIND_BIT_MOUSE  (1U << 1)
#define APP_HID_KIND_BIT_KBD    (1U << 2)
#define APP_HID_KIND_BIT_OTHER  (1U << 3)

typedef struct {
    uint8_t id;
    uint16_t x;
    uint16_t y;
} ui_touch_pt_t;

typedef struct {
    app_mode_t mode;

    /* Network / BLE status */
    net_state_t wifi_state;
    char wifi_ssid[APP_SSID_MAX_LEN + 1];
    int8_t wifi_rssi;
    uint8_t wifi_priority;
    char ip_addr[20];

    /* SoftAP Captive Portal provisioning status */
    bool prov_active;
    bool prov_testing;
    bool prov_last_ok;
    uint8_t prov_ap_clients;
    char prov_ap_ssid[APP_SSID_MAX_LEN + 1];
    char prov_ap_ip[20];
    char prov_status_msg[40];

    ble_state_t ble_state;
    bool ble_encrypted;
    uint8_t ble_bond_count;
    char ble_peer_addr[20];

    /* Peer bridge status (Linux host attached to USB/IP or Wi-Fi HID) */
    bool bridge_client_connected;
    char bridge_client_ip[20];

    /* USB Host device status */
    bool usb_attached;
    uint8_t usb_dev_addr;
    uint16_t usb_vid;
    uint16_t usb_pid;
    uint8_t usb_num_ifaces;
    uint8_t usb_hid_ifaces;
    bool usb_touch_found;
    uint8_t usb_touch_slots;
    uint16_t usb_touch_rdesc_len;
    uint16_t usb_touch_max_x;
    uint16_t usb_touch_max_y;
    uint8_t usb_hid_kinds_mask;
    char usb_product[APP_USB_STR_MAX_LEN];

    /* Live USB Host root-port & enumeration diagnostics (when waiting for device) */
    uint8_t usb_diag_dp;
    uint8_t usb_diag_dm;
    uint8_t usb_diag_conn;
    uint8_t usb_diag_ena;
    uint8_t usb_lib_devs;
    uint8_t usb_enum_cnt;
    uint16_t usb_enum_vid;
    uint16_t usb_enum_pid;

    /* Live touch & HID telemetry */
    uint8_t touch_contacts;         /**< Currently pressed fingers (0..10) */
    uint8_t touch_reported_cnt;     /**< Raw Contact Count field from last touch report */
    uint8_t touch_peak_contacts;    /**< Peak simultaneous fingers in current/recent gesture */
    uint8_t touch_pts_count;        /**< Populated entries in touch_pts[] (live or held snapshot) */
    ui_touch_pt_t touch_pts[APP_UI_MAX_TOUCH_PTS];
    int64_t touch_last_active_ms;   /**< Timestamp of last frame with active fingers */
    uint16_t touch_x;               /**< Primary contact X (0..16383) */
    uint16_t touch_y;               /**< Primary contact Y (0..9599) */
    uint32_t touch_decode_ok;       /**< Successfully decoded multi-touch frames */
    uint32_t touch_decode_fail;     /**< Failed touch-interface decode attempts */

    uint32_t tx_packets;            /**< USB HID reports received (or USB/IP TX URBs) */
    uint32_t fwd_packets;           /**< Packets forwarded to BLE/Wi-Fi peer */
    uint32_t rx_packets;            /**< USB/IP RX URBs */
    uint32_t usbip_urb_errors;      /**< USB/IP non-COMPLETED URB error count */
    uint32_t usbip_ep_recoveries;   /**< USB/IP automatic DWC2 pipe halt recovery count */
    uint16_t hid_rate_hz;           /**< Smoothed live report rate (packets/sec) */
    uint8_t last_hid_iface;         /**< Interface number of most recent HID report */
    uint8_t last_hid_len;           /**< Byte length of most recent HID report */
    uint8_t last_hid_head[4];       /**< First 4 bytes of most recent HID report (head[0]=Report ID) */

    /* Transient UI toast */
    char toast[36];
    int64_t toast_until_ms;
} app_status_t;

#ifdef __cplusplus
}
#endif
