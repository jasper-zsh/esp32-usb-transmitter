#pragma once

/**
 * Optional compile-time seed for on-chip NVS Wi-Fi multi-SSID priority list.
 *
 * Usage:
 *   cp main/wifi_secrets.example.h main/wifi_secrets.h
 *   Edit main/wifi_secrets.h (git-ignored) and rebuild.
 *
 * Priority rule: smaller number = higher priority (1 = highest, 99 = lowest).
 * These entries are seeded into on-chip NVS only when NVS has no Wi-Fi profiles yet
 * (or after running `cfg reset` via UART0 CLI / HTTP API).
 */

#define WIFI_SEED_PROFILES \
    { .priority = 1, .ssid = "CAR-AP-SSID",   .password = "car-ap-password",   .enabled = true }, \
    { .priority = 2, .ssid = "PHONE-HOTSPOT", .password = "hotspot-password",  .enabled = true }, \
    { .priority = 3, .ssid = "HOME-LAB-WIFI", .password = "home-wifi-password",.enabled = true }
