#pragma once

#include "esp_err.h"
#include "app_types.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    void (*request_mode_switch)(app_mode_t new_mode);
    void (*request_wifi_rescan)(void);
    void (*request_wifi_prov_toggle)(void);
    void (*request_ble_clear_bonds)(void);
} app_control_ops_t;

/**
 * Start UART0 line-based configuration CLI (H3 header: TX=GPIO43, RX=GPIO44, 115200 8N1).
 * Works in ALL operating modes (including BLE_HID) for managing on-chip NVS without TF card.
 */
esp_err_t uart_cli_start(const app_control_ops_t *ops);

#ifdef __cplusplus
}
#endif
