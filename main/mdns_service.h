#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "app_types.h"

#ifdef ESP_PLATFORM
#include "esp_err.h"
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define MDNS_SERVICE_TYPE_USBIP     "_usbip"
#define MDNS_SERVICE_TYPE_UHID      "_uhid"
#define MDNS_SERVICE_TYPE_HTTP      "_http"
#define MDNS_SERVICE_PROTO_TCP      "_tcp"

#define MDNS_SERVICE_HOSTNAME_MAX   32
#define MDNS_SERVICE_INSTANCE_MAX   48
#define MDNS_SERVICE_ID_MAX         8
#define MDNS_SERVICE_MAX_TXT_ITEMS  10

typedef struct {
    char key[16];
    char value[64];
} mdns_service_txt_entry_t;

typedef struct {
    size_t count;
    mdns_service_txt_entry_t items[MDNS_SERVICE_MAX_TXT_ITEMS];
} mdns_service_txt_set_t;

/* ---------- Pure-logic helpers (host-testable without ESP-IDF) ---------- */

/**
 * Format deterministic mDNS hostname ("esp32-usbtx-xxxx"), DNS-SD instance name
 * ("ESP32 USB Transmitter XXXX"), and short 4-hex device ID ("xxxx") from a 6-byte MAC.
 */
void mdns_service_format_identity(const uint8_t mac[6],
                                  char *hostname, size_t hostname_sz,
                                  char *instance, size_t instance_sz,
                                  char *id_hex, size_t id_hex_sz);

/**
 * Sanitize a free-form USB descriptor string for DNS-SD TXT records:
 * keeps printable ASCII (0x20..0x7E), collapses/trims surrounding spaces.
 */
void mdns_service_sanitize_txt_value(const char *src, char *dst, size_t dst_sz);

/**
 * Build DNS-SD TXT records for the active Wi-Fi bridge service
 * (`_usbip._tcp` in WIFI_USBIP mode, `_uhid._tcp` in WIFI_HID mode).
 * Returns the number of TXT entries populated (0 for non-Wi-Fi modes).
 */
size_t mdns_service_build_bridge_txt(const app_status_t *st,
                                     const char *id_hex,
                                     mdns_service_txt_set_t *out);

/**
 * Build DNS-SD TXT records for the embedded HTTP Web UI (`_http._tcp`).
 */
size_t mdns_service_build_http_txt(app_mode_t mode,
                                   const char *id_hex,
                                   mdns_service_txt_set_t *out);

/** Return the DNS-SD service type ("_usbip" or "_uhid") for a Wi-Fi mode, or NULL. */
const char *mdns_service_type_for_mode(app_mode_t mode);

/** Return the TCP port for a Wi-Fi mode's bridge service, or 0. */
uint16_t mdns_service_port_for_mode(app_mode_t mode);

#ifdef ESP_PLATFORM

/**
 * Initialize the ESP-IDF mDNS responder (idempotent) with deterministic hostname
 * (`esp32-usbtx-xxxx`) and publish active DNS-SD services (`_http._tcp` + `_usbip._tcp` or `_uhid._tcp`).
 */
esp_err_t mdns_service_start(void);

/**
 * Stop the mDNS responder and emit goodbye packets (TTL=0) before shutting down Wi-Fi / rebooting.
 */
void mdns_service_stop(void);

/**
 * Pause or resume advertising bridge services (e.g. pause during SoftAP provisioning so
 * LAN clients immediately receive goodbye packets and do not connect to stale entries).
 */
void mdns_service_set_paused(bool paused);

/**
 * Synchronize published DNS-SD service type and TXT records with current `ui_screen` status
 * (mode switches, USB device attach/detach, HID interface count updates).
 * Thread-safe and no-op if mDNS is not started.
 */
void mdns_service_sync_status(void);

/**
 * Copy the active mDNS hostname without ".local" suffix (e.g. "esp32-usbtx-a1b2").
 * Returns true if initialized and copied.
 */
bool mdns_service_get_hostname(char *buf, size_t buf_sz);

#endif /* ESP_PLATFORM */

#ifdef __cplusplus
}
#endif
