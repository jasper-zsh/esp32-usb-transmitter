#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "wifi_priority.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef bool (*wifi_busy_check_cb_t)(void);
typedef void (*wifi_got_ip_cb_t)(const char *ip_str);
typedef void (*wifi_prov_state_cb_t)(bool active);
typedef void (*wifi_disconnected_cb_t)(void);

/**
 * Initialize Wi-Fi STA + SoftAP provisioning manager.
 * LAN service discovery is handled separately via standard mDNS / DNS-SD (`mdns_service`).
 *
 * Provisioning rules:
 *  - Empty NVS (0 Wi-Fi profiles): automatically opens Open SoftAP Captive Portal (`USBTX-Setup-XXXX`).
 *  - Non-empty NVS: stays in pure STA mode; user can toggle SoftAP on/off anytime via BOOT long press (3s).
 */
esp_err_t wifi_mgr_start(wifi_busy_check_cb_t busy_cb,
                         wifi_got_ip_cb_t got_ip_cb,
                         wifi_prov_state_cb_t prov_cb);

/** Register optional callback fired when an established STA link disconnects. */
void wifi_mgr_set_disconnect_cb(wifi_disconnected_cb_t cb);

/** Trigger an immediate full scan and switch to the highest-priority visible SSID (STA mode). */
void wifi_mgr_request_rescan(void);

/** Toggle SoftAP Captive Portal provisioning on/off (bound to BOOT 3s long press in Wi-Fi modes). */
void wifi_mgr_toggle_provisioning(void);

/** Stop SoftAP/DNS cleanly if active (e.g. before rebooting into BLE mode). */
void wifi_mgr_stop_provisioning_sync(void);

/** Returns true while SoftAP Captive Portal provisioning is active. */
bool wifi_mgr_is_provisioning(void);

/** Request an asynchronous nearby-AP scan to refresh the cached scan list for the Web UI. */
esp_err_t wifi_mgr_request_scan_refresh(void);

/**
 * Request an APSTA test-connection (or STA connect) to `preferred_ssid` (or best saved profile if NULL/empty).
 * In provisioning mode, succeeds -> holds SoftAP 3s so Web UI shows new IP -> switches back to pure STA.
 * On failure, keeps SoftAP active and publishes the failure reason to UI & `/api/status`.
 */
esp_err_t wifi_mgr_request_connect(const char *preferred_ssid);

/** Refresh provisioning inactivity timer when HTTP requests arrive. */
void wifi_mgr_touch_prov_activity(void);

/** Thread-safe copy of the most recent deduplicated, RSSI-sorted nearby AP scan cache. */
size_t wifi_mgr_get_cached_scan(wifi_scanned_ap_t *out_aps, size_t max_aps);

/** Returns true if STA currently holds a valid IPv4 address. */
bool wifi_mgr_is_connected(void);

/** Copy current IPv4 string into buf (returns false if disconnected). */
bool wifi_mgr_get_ip(char *buf, size_t buf_sz);

#ifdef __cplusplus
}
#endif
