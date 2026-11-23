#pragma once

#include "esp_err.h"
#include "uart_cli.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Start lightweight HTTP configuration server (port 80) when in Wi-Fi modes.
 * Allows viewing status and managing prioritized SSIDs in on-chip NVS from any browser or curl.
 */
esp_err_t config_server_start(const app_control_ops_t *ops);

/** Stop HTTP configuration server if running. */
void config_server_stop(void);

#ifdef __cplusplus
}
#endif
