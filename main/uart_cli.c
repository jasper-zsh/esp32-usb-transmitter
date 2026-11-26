#include "uart_cli.h"
#include "app_config.h"
#include "board.h"
#include "mdns_service.h"
#include "ui_screen.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/uart.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_system.h"

static const char *TAG = "uart_cli";
static app_control_ops_t s_ops;

static int tokenize_line(char *line, char *argv[], int max_args)
{
    int argc = 0;
    char *p = line;
    while (*p != '\0' && argc < max_args) {
        while (*p != '\0' && isspace((unsigned char)*p)) {
            p++;
        }
        if (*p == '\0') {
            break;
        }
        if (*p == '"' || *p == '\'') {
            const char q = *p++;
            argv[argc++] = p;
            while (*p != '\0' && *p != q) {
                p++;
            }
            if (*p == q) {
                *p++ = '\0';
            }
        } else {
            argv[argc++] = p;
            while (*p != '\0' && !isspace((unsigned char)*p)) {
                p++;
            }
            if (*p != '\0') {
                *p++ = '\0';
            }
        }
    }
    return argc;
}

static void print_help(void)
{
    printf("\n=== %s USB Transmitter CLI (UART0) ===\n", BOARD_NAME);
    printf("  status                        Show runtime status\n");
    printf("  mode <usbip|hid|ble>          Switch mode (persisted in NVS)\n");
    printf("  wifi list                     List prioritized Wi-Fi SSIDs (NVS)\n");
    printf("  wifi add <prio> <ssid> [pass] Add/update SSID (prio 1=highest..99)\n");
    printf("  wifi del <ssid>               Remove SSID from NVS\n");
    printf("  wifi scan                     Force immediate priority AP rescan\n");
    printf("  wifi setup                    Toggle SoftAP Captive Portal setup\n");
    printf("  ble clear                     Clear BLE bonds & re-advertise\n");
    printf("  cfg reset                     Reset NVS config (re-apply seed)\n");
    printf("  reboot                        Software restart\n\n");
}

static void cmd_status(void)
{
    app_status_t st;
    ui_screen_get_status(&st);
    printf("\nMode   : %s (%s)\n", app_mode_name(st.mode), app_mode_cli_name(st.mode));
    if (app_mode_is_wifi(st.mode)) {
        char mdns_raw[MDNS_SERVICE_HOSTNAME_MAX] = {0};
        const char *svc = mdns_service_type_for_mode(st.mode);
        printf("Wi-Fi  : state=%d ssid=%s prio=%u rssi=%d ip=%s\n",
               (int)st.wifi_state, st.wifi_ssid, (unsigned)st.wifi_priority,
               (int)st.wifi_rssi, st.ip_addr);
        if (mdns_service_get_hostname(mdns_raw, sizeof(mdns_raw))) {
            printf("mDNS   : %s.local (%s._tcp:%u)\n",
                   mdns_raw, svc ? svc : "-", (unsigned)mdns_service_port_for_mode(st.mode));
        }
        printf("Client : connected=%s peer=%s\n",
               st.bridge_client_connected ? "yes" : "no", st.bridge_client_ip);
    } else {
        printf("BLE    : state=%d enc=%s bonds=%u peer=%s\n",
               (int)st.ble_state, st.ble_encrypted ? "yes" : "no",
               (unsigned)st.ble_bond_count, st.ble_peer_addr);
    }
    printf("USB    : attached=%s vid=%04x pid=%04x ifaces=%u hid=%u touch=%s(%u,%uB) prod=%s\n",
           st.usb_attached ? "yes" : "no",
           (unsigned)st.usb_vid, (unsigned)st.usb_pid,
           (unsigned)st.usb_num_ifaces, (unsigned)st.usb_hid_ifaces,
           st.usb_touch_found ? "yes" : "no",
           (unsigned)st.usb_touch_slots, (unsigned)st.usb_touch_rdesc_len,
           st.usb_product);
    printf("Stats  : pkts=%lu fwd=%lu rx=%lu rate=%uHz touch=%u(pk=%u,ok=%lu,err=%lu) (%u,%u) last=IF%u:%02x(%uB)\n\n",
           (unsigned long)st.tx_packets, (unsigned long)st.fwd_packets,
           (unsigned long)st.rx_packets, (unsigned)st.hid_rate_hz,
           (unsigned)st.touch_contacts, (unsigned)st.touch_peak_contacts,
           (unsigned long)st.touch_decode_ok, (unsigned long)st.touch_decode_fail,
           (unsigned)st.touch_x, (unsigned)st.touch_y,
           (unsigned)st.last_hid_iface, (unsigned)st.last_hid_head[0],
           (unsigned)st.last_hid_len);
}

static void cmd_wifi_list(void)
{
    app_config_t cfg;
    app_config_get(&cfg);
    printf("\nConfigured Wi-Fi profiles (%u / %d, 1=highest priority):\n",
           (unsigned)cfg.wifi_count, APP_MAX_WIFI_PROFILES);
    for (int i = 0; i < cfg.wifi_count; i++) {
        const wifi_profile_t *p = &cfg.wifi_profiles[i];
        printf("  [P%02u] %-32s %s (%s)\n",
               (unsigned)p->priority,
               p->ssid,
               p->password[0] ? "WPA/PSK" : "OPEN",
               p->enabled ? "enabled" : "disabled");
    }
    printf("\n");
}

static void handle_command(char *line)
{
    char *argv[6] = {0};
    int argc = tokenize_line(line, argv, 6);
    if (argc == 0) {
        return;
    }

    if (strcmp(argv[0], "help") == 0 || strcmp(argv[0], "?") == 0) {
        print_help();
    } else if (strcmp(argv[0], "status") == 0) {
        cmd_status();
    } else if (strcmp(argv[0], "mode") == 0 && argc >= 2) {
        app_mode_t target;
        if (strcmp(argv[1], "usbip") == 0) {
            target = APP_MODE_WIFI_USBIP;
        } else if (strcmp(argv[1], "hid") == 0) {
            target = APP_MODE_WIFI_HID;
        } else if (strcmp(argv[1], "ble") == 0) {
            target = APP_MODE_BLE_HID;
        } else {
            printf("Unknown mode '%s'. Use: usbip | hid | ble\n", argv[1]);
            return;
        }
        printf("Switching mode -> %s\n", app_mode_name(target));
        if (s_ops.request_mode_switch) {
            s_ops.request_mode_switch(target);
        }
    } else if (strcmp(argv[0], "wifi") == 0 && argc >= 2) {
        if (strcmp(argv[1], "list") == 0) {
            cmd_wifi_list();
        } else if (strcmp(argv[1], "add") == 0 && argc >= 4) {
            int prio = atoi(argv[2]);
            if (prio < 1 || prio > 99) {
                printf("Priority must be 1..99 (1 = highest)\n");
                return;
            }
            const char *pass = (argc >= 5) ? argv[4] : "";
            esp_err_t err = app_config_wifi_upsert((uint8_t)prio, argv[3], pass, true);
            printf("wifi add '%s' (P%d): %s\n", argv[3], prio, esp_err_to_name(err));
            if (err == ESP_OK && s_ops.request_wifi_rescan) {
                s_ops.request_wifi_rescan();
            }
        } else if (strcmp(argv[1], "del") == 0 && argc >= 3) {
            esp_err_t err = app_config_wifi_delete(argv[2]);
            printf("wifi del '%s': %s\n", argv[2], esp_err_to_name(err));
        } else if (strcmp(argv[1], "scan") == 0) {
            if (s_ops.request_wifi_rescan) {
                s_ops.request_wifi_rescan();
                printf("Triggered priority Wi-Fi rescan\n");
            } else {
                printf("Wi-Fi is not active in current mode\n");
            }
        } else if (strcmp(argv[1], "setup") == 0) {
            if (s_ops.request_wifi_prov_toggle) {
                s_ops.request_wifi_prov_toggle();
                printf("Toggled SoftAP provisioning\n");
            } else {
                printf("Wi-Fi is not active in current mode\n");
            }
        } else {
            printf("Usage: wifi list | wifi add <prio> <ssid> [pass] | wifi del <ssid> | wifi scan | wifi setup\n");
        }
    } else if (strcmp(argv[0], "ble") == 0 && argc >= 2 && strcmp(argv[1], "clear") == 0) {
        if (s_ops.request_ble_clear_bonds) {
            s_ops.request_ble_clear_bonds();
            printf("Cleared BLE bonds\n");
        } else {
            printf("BLE is not active in current mode\n");
        }
    } else if (strcmp(argv[0], "cfg") == 0 && argc >= 2 && strcmp(argv[1], "reset") == 0) {
        esp_err_t err = app_config_factory_reset();
        printf("Factory reset NVS: %s. Rebooting...\n", esp_err_to_name(err));
        vTaskDelay(pdMS_TO_TICKS(200));
        esp_restart();
    } else if (strcmp(argv[0], "reboot") == 0) {
        printf("Rebooting...\n");
        vTaskDelay(pdMS_TO_TICKS(100));
        esp_restart();
    } else {
        printf("Unknown command '%s'. Type 'help'.\n", argv[0]);
    }
}

static void cli_task(void *arg)
{
    (void)arg;
    char line[192];
    size_t pos = 0;

    while (true) {
        uint8_t ch = 0;
        int n = uart_read_bytes(UART_NUM_0, &ch, 1, pdMS_TO_TICKS(100));
        if (n <= 0) {
            continue;
        }
        if (ch == '\r' || ch == '\n') {
            if (pos > 0) {
                line[pos] = '\0';
                printf("\n");
                handle_command(line);
                pos = 0;
            }
        } else if (ch == '\b' || ch == 0x7F) {
            if (pos > 0) {
                pos--;
            }
        } else if (ch >= 0x20 && ch < 0x7F) {
            if (pos + 1 < sizeof(line)) {
                line[pos++] = (char)ch;
            }
        }
    }
}

esp_err_t uart_cli_start(const app_control_ops_t *ops)
{
    if (ops != NULL) {
        s_ops = *ops;
    }
    if (!uart_is_driver_installed(UART_NUM_0)) {
        ESP_RETURN_ON_ERROR(uart_driver_install(UART_NUM_0, 512, 0, 0, NULL, 0),
                            TAG, "uart0 driver install failed");
    }
    BaseType_t ok = xTaskCreate(cli_task, "uart_cli", 5120, NULL, 2, NULL);
    ESP_RETURN_ON_FALSE(ok == pdPASS, ESP_ERR_NO_MEM, TAG, "create cli_task failed");
    ESP_LOGI(TAG, "UART0 CLI ready (type 'help')");
    return ESP_OK;
}
