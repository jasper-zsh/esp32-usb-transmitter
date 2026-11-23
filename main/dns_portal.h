#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef ESP_PLATFORM
#include "esp_err.h"
#endif

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Pure, host-testable Captive Portal DNS reply builder.
 *
 * - For standard IN-class A (1) or ANY (255) queries: answers with `ipv4` (TTL 60s).
 * - For other IN-class query types (e.g., AAAA=28, HTTPS=65): returns a clean
 *   NOERROR empty response (ANCOUNT=0) so phones immediately fall back to IPv4
 *   instead of stalling on DNS timeouts.
 * - Returns reply length in bytes (> 0), or -1 if the request should be ignored.
 */
int dns_portal_build_reply(const uint8_t *req, size_t req_len,
                           const uint8_t ipv4[4],
                           uint8_t *rsp, size_t rsp_cap);

#ifdef ESP_PLATFORM
/** Start UDP port 53 Captive Portal DNS responder pointing all A queries to `ipv4`. */
esp_err_t dns_portal_start(const uint8_t ipv4[4]);

/** Gracefully stop the DNS responder task and close its UDP socket. */
void dns_portal_stop(void);

/** Returns true while the Captive Portal DNS task is active. */
bool dns_portal_is_running(void);
#endif

#ifdef __cplusplus
}
#endif
