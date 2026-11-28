#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define USBIP_VERSION           0x0111U

#define USBIP_OP_REQ_DEVLIST    0x8005U
#define USBIP_OP_REP_DEVLIST    0x0005U
#define USBIP_OP_REQ_IMPORT     0x8003U
#define USBIP_OP_REP_IMPORT     0x0003U

#define USBIP_CMD_SUBMIT        0x0001U
#define USBIP_CMD_UNLINK        0x0002U
#define USBIP_RET_SUBMIT        0x0003U
#define USBIP_RET_UNLINK        0x0004U

#define USBIP_DIR_OUT           0U
#define USBIP_DIR_IN            1U

/* Matches Linux enum usb_device_speed */
#define USBIP_SPEED_LOW         1U
#define USBIP_SPEED_FULL        2U
#define USBIP_SPEED_HIGH        3U

#define USBIP_OP_COMMON_SIZE    8U
#define USBIP_USB_DEVICE_SIZE   312U
#define USBIP_USB_IFACE_SIZE    4U
#define USBIP_URB_HEADER_SIZE   48U
#define USBIP_BUSID_SIZE        32U
#define USBIP_PATH_SIZE         256U

/* Standard Linux negative errno values returned in USBIP_RET_SUBMIT / RET_UNLINK */
#define USBIP_ERR_EPIPE         (-32)
#define USBIP_ERR_EPROTO        (-71)
#define USBIP_ERR_EOVERFLOW     (-75)
#define USBIP_ERR_ECONNRESET    (-104)
#define USBIP_ERR_ETIMEDOUT     (-110)
#define USBIP_ERR_ENODEV        (-19)

typedef struct {
    char path[USBIP_PATH_SIZE];
    char busid[USBIP_BUSID_SIZE];
    uint32_t busnum;
    uint32_t devnum;
    uint32_t speed;
    uint16_t idVendor;
    uint16_t idProduct;
    uint16_t bcdDevice;
    uint8_t bDeviceClass;
    uint8_t bDeviceSubClass;
    uint8_t bDeviceProtocol;
    uint8_t bConfigurationValue;
    uint8_t bNumConfigurations;
    uint8_t bNumInterfaces;
} usbip_device_info_t;

typedef struct {
    uint8_t bInterfaceClass;
    uint8_t bInterfaceSubClass;
    uint8_t bInterfaceProtocol;
    uint8_t padding;
} usbip_iface_info_t;

typedef struct {
    uint16_t version;
    uint16_t code;
    uint32_t status;
} usbip_op_common_t;

typedef struct {
    uint32_t command;
    uint32_t seqnum;
    uint32_t devid;
    uint32_t direction;
    uint32_t ep;
    union {
        struct {
            uint32_t transfer_flags;
            int32_t transfer_buffer_length;
            int32_t start_frame;
            int32_t number_of_packets;
            int32_t interval;
            uint8_t setup[8];
        } cmd_submit;
        struct {
            uint32_t unlink_seqnum;
        } cmd_unlink;
        struct {
            int32_t status;
            int32_t actual_length;
            int32_t start_frame;
            int32_t number_of_packets;
            int32_t error_count;
        } ret_submit;
        struct {
            int32_t status;
        } ret_unlink;
    } u;
} usbip_urb_header_t;

void usbip_pack_op_common(uint8_t out[USBIP_OP_COMMON_SIZE],
                          uint16_t version, uint16_t code, uint32_t status);
void usbip_unpack_op_common(const uint8_t in[USBIP_OP_COMMON_SIZE],
                            usbip_op_common_t *out);

void usbip_pack_device_info(uint8_t out[USBIP_USB_DEVICE_SIZE],
                            const usbip_device_info_t *dev);
void usbip_pack_iface_info(uint8_t out[USBIP_USB_IFACE_SIZE],
                           const usbip_iface_info_t *iface);

/**
 * Pack OP_REP_DEVLIST (for 0 or 1 device) into out_buf.
 * Returns total bytes written, or 0 if out_buf is too small.
 */
size_t usbip_pack_rep_devlist(uint8_t *out_buf, size_t out_cap,
                              const usbip_device_info_t *dev,
                              const usbip_iface_info_t *ifaces,
                              size_t iface_count);

/**
 * Pack OP_REP_IMPORT into out_buf (pass dev == NULL on failure status != 0).
 * Returns total bytes written, or 0 if out_buf is too small.
 */
size_t usbip_pack_rep_import(uint8_t *out_buf, size_t out_cap,
                             uint32_t status, const usbip_device_info_t *dev);

bool usbip_unpack_urb_header(const uint8_t in[USBIP_URB_HEADER_SIZE],
                             usbip_urb_header_t *out);

void usbip_pack_ret_submit(uint8_t out[USBIP_URB_HEADER_SIZE],
                           uint32_t seqnum, uint32_t devid,
                           uint32_t direction, uint32_t ep,
                           int32_t status, int32_t actual_length);

void usbip_pack_ret_unlink(uint8_t out[USBIP_URB_HEADER_SIZE],
                           uint32_t seqnum, uint32_t devid,
                           uint32_t direction, uint32_t ep,
                           int32_t status);

/**
 * Inspect an 8-byte USB SETUP packet to check whether it is Standard
 * CLEAR_FEATURE(ENDPOINT_HALT) targeting a non-EP0 endpoint.
 * If true and out_ep_addr != NULL, writes the target endpoint address (wIndex & 0xFF).
 */
bool usbip_setup_is_clear_endpoint_halt(const uint8_t setup[8], uint8_t *out_ep_addr);

/**
 * Decide whether a non-EP0 Linux errno status reported by DWC2 HCD requires clearing
 * the host-side halted pipe without resetting device data toggle (transient bus errors,
 * NOT STALL/-EPIPE and NOT ENODEV/-ENODEV and NOT CANCELED/-ECONNRESET).
 */
bool usbip_status_needs_pipe_clear(int32_t usbip_errno);

#ifdef __cplusplus
}
#endif
