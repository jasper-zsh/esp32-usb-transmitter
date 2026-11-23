#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "app_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Initialize on-chip NVS and load persisted configuration (mode + multi-SSID profiles).
 * Seeds default Wi-Fi profiles from local git-ignored wifi_secrets.h only if NVS has none.
 * Does NOT use TF card storage.
 */
esp_err_t app_config_init(void);

/** Thread-safe snapshot copy of current configuration. */
void app_config_get(app_config_t *out_cfg);

/** Get persisted operating mode. */
app_mode_t app_config_get_mode(void);

/** Persist operating mode to on-chip NVS immediately. */
esp_err_t app_config_set_mode(app_mode_t mode);

/**
 * Add or update a Wi-Fi SSID profile (matched by SSID) and persist to on-chip NVS.
 * priority: 1..99 (smaller value = higher priority).
 */
esp_err_t app_config_wifi_upsert(uint8_t priority, const char *ssid, const char *password, bool enabled);

/** Delete a Wi-Fi profile by exact SSID and persist to on-chip NVS. */
esp_err_t app_config_wifi_delete(const char *ssid);

/** Clear all NVS app settings and re-apply compile-time seed (if wifi_secrets.h exists). */
esp_err_t app_config_factory_reset(void);

#ifdef __cplusplus
}
#endif
