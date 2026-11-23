#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef bool (*wifi_busy_check_cb_t)(void);
typedef void (*wifi_got_ip_cb_t)(const char *ip_str);

/**
 * Initialize Wi-Fi STA and start the multi-SSID priority auto-connect / failback manager
 * plus UDP discovery beacon broadcaster (ports 3241 / 5556).
 */
esp_err_t wifi_mgr_start(wifi_busy_check_cb_t busy_cb, wifi_got_ip_cb_t got_ip_cb);

/** Trigger an immediate full scan and switch to the highest-priority visible SSID. */
void wifi_mgr_request_rescan(void);

/** Returns true if STA currently holds a valid IPv4 address. */
bool wifi_mgr_is_connected(void);

/** Copy current IPv4 string into buf (returns false if disconnected). */
bool wifi_mgr_get_ip(char *buf, size_t buf_sz);

#ifdef __cplusplus
}
#endif
