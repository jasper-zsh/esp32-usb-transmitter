#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Framed binary protocol for Universal USB HID passthrough over Wi-Fi TCP (port 5555).
 * Shared between ESP32-S3 firmware (wifi_hid_bridge.c) and Linux host daemon (host/linux/uhid_bridge.py).
 *
 * Frame layout (little-endian):
 *   [0..1] magic = {'U', 'H'}
 *   [2]    version = 1
 *   [3]    msg_type
 *   [4..7] payload_len (uint32_t LE, <= UHID_PROTO_MAX_PAYLOAD)
 *   [8..]  payload[payload_len]
 */

#define UHID_PROTO_MAGIC_0          0x55U /* 'U' */
#define UHID_PROTO_MAGIC_1          0x48U /* 'H' */
#define UHID_PROTO_VERSION          1U
#define UHID_PROTO_HEADER_SIZE      8U
#define UHID_PROTO_MAX_PAYLOAD      4096U

typedef enum {
    UHID_MSG_DEV_ATTACH     = 0x01, /* ESP->Host: iface(1) vid(2) pid(2) bcd(2) nlen(1) name rlen(2) rdesc */
    UHID_MSG_DEV_DETACH     = 0x02, /* ESP->Host: iface(1) */
    UHID_MSG_INPUT_REPORT   = 0x03, /* ESP->Host: iface(1) raw_hid_report... */
    UHID_MSG_OUTPUT_REPORT  = 0x04, /* Host->ESP: iface(1) rtype(1) rnum(1) data... */
    UHID_MSG_GET_REPORT_REQ = 0x05, /* Host->ESP: iface(1) req_id(4) rnum(1) rtype(1) */
    UHID_MSG_GET_REPORT_RSP = 0x06, /* ESP->Host: iface(1) req_id(4) err(2) data... */
    UHID_MSG_PING           = 0x07, /* either: seq(4) */
    UHID_MSG_PONG           = 0x08, /* either: seq(4) */
} uhid_msg_type_t;

/* Report types matching Linux UHID_FEATURE_REPORT / UHID_OUTPUT_REPORT / UHID_INPUT_REPORT */
#define UHID_RTYPE_FEATURE  0U
#define UHID_RTYPE_OUTPUT   1U
#define UHID_RTYPE_INPUT    2U

#ifdef __cplusplus
}
#endif
