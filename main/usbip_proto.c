#include "usbip_proto.h"

#include <string.h>

static void put_be16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)((v >> 8) & 0xFFU);
    p[1] = (uint8_t)(v & 0xFFU);
}

static void put_be32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)((v >> 24) & 0xFFU);
    p[1] = (uint8_t)((v >> 16) & 0xFFU);
    p[2] = (uint8_t)((v >> 8) & 0xFFU);
    p[3] = (uint8_t)(v & 0xFFU);
}

static uint16_t get_be16(const uint8_t *p)
{
    return (uint16_t)(((uint16_t)p[0] << 8) | (uint16_t)p[1]);
}

static uint32_t get_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) |
           ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) |
           (uint32_t)p[3];
}

void usbip_pack_op_common(uint8_t out[USBIP_OP_COMMON_SIZE],
                          uint16_t version, uint16_t code, uint32_t status)
{
    put_be16(&out[0], version);
    put_be16(&out[2], code);
    put_be32(&out[4], status);
}

void usbip_unpack_op_common(const uint8_t in[USBIP_OP_COMMON_SIZE],
                            usbip_op_common_t *out)
{
    out->version = get_be16(&in[0]);
    out->code = get_be16(&in[2]);
    out->status = get_be32(&in[4]);
}

void usbip_pack_device_info(uint8_t out[USBIP_USB_DEVICE_SIZE],
                            const usbip_device_info_t *dev)
{
    memset(out, 0, USBIP_USB_DEVICE_SIZE);
    memcpy(&out[0], dev->path, USBIP_PATH_SIZE - 1);
    memcpy(&out[256], dev->busid, USBIP_BUSID_SIZE - 1);
    put_be32(&out[288], dev->busnum);
    put_be32(&out[292], dev->devnum);
    put_be32(&out[296], dev->speed);
    put_be16(&out[300], dev->idVendor);
    put_be16(&out[302], dev->idProduct);
    put_be16(&out[304], dev->bcdDevice);
    out[306] = dev->bDeviceClass;
    out[307] = dev->bDeviceSubClass;
    out[308] = dev->bDeviceProtocol;
    out[309] = dev->bConfigurationValue;
    out[310] = dev->bNumConfigurations;
    out[311] = dev->bNumInterfaces;
}

void usbip_pack_iface_info(uint8_t out[USBIP_USB_IFACE_SIZE],
                           const usbip_iface_info_t *iface)
{
    out[0] = iface->bInterfaceClass;
    out[1] = iface->bInterfaceSubClass;
    out[2] = iface->bInterfaceProtocol;
    out[3] = 0;
}

size_t usbip_pack_rep_devlist(uint8_t *out_buf, size_t out_cap,
                              const usbip_device_info_t *dev,
                              const usbip_iface_info_t *ifaces,
                              size_t iface_count)
{
    const uint32_t ndev = (dev != NULL) ? 1U : 0U;
    const size_t total = USBIP_OP_COMMON_SIZE + 4U +
                         (ndev ? (USBIP_USB_DEVICE_SIZE + iface_count * USBIP_USB_IFACE_SIZE) : 0U);
    if (out_buf == NULL || out_cap < total) {
        return 0;
    }

    usbip_pack_op_common(&out_buf[0], USBIP_VERSION, USBIP_OP_REP_DEVLIST, 0);
    put_be32(&out_buf[8], ndev);
    if (ndev == 1U) {
        usbip_pack_device_info(&out_buf[12], dev);
        size_t off = 12U + USBIP_USB_DEVICE_SIZE;
        for (size_t i = 0; i < iface_count; i++) {
            usbip_pack_iface_info(&out_buf[off], &ifaces[i]);
            off += USBIP_USB_IFACE_SIZE;
        }
    }
    return total;
}

size_t usbip_pack_rep_import(uint8_t *out_buf, size_t out_cap,
                             uint32_t status, const usbip_device_info_t *dev)
{
    const size_t total = (status == 0 && dev != NULL)
                             ? (USBIP_OP_COMMON_SIZE + USBIP_USB_DEVICE_SIZE)
                             : USBIP_OP_COMMON_SIZE;
    if (out_buf == NULL || out_cap < total) {
        return 0;
    }

    usbip_pack_op_common(&out_buf[0], USBIP_VERSION, USBIP_OP_REP_IMPORT, status);
    if (status == 0 && dev != NULL) {
        usbip_pack_device_info(&out_buf[USBIP_OP_COMMON_SIZE], dev);
    }
    return total;
}

bool usbip_unpack_urb_header(const uint8_t in[USBIP_URB_HEADER_SIZE],
                             usbip_urb_header_t *out)
{
    if (in == NULL || out == NULL) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    out->command = get_be32(&in[0]);
    out->seqnum = get_be32(&in[4]);
    out->devid = get_be32(&in[8]);
    out->direction = get_be32(&in[12]);
    out->ep = get_be32(&in[16]);

    if (out->command == USBIP_CMD_SUBMIT) {
        out->u.cmd_submit.transfer_flags = get_be32(&in[20]);
        out->u.cmd_submit.transfer_buffer_length = (int32_t)get_be32(&in[24]);
        out->u.cmd_submit.start_frame = (int32_t)get_be32(&in[28]);
        out->u.cmd_submit.number_of_packets = (int32_t)get_be32(&in[32]);
        out->u.cmd_submit.interval = (int32_t)get_be32(&in[36]);
        memcpy(out->u.cmd_submit.setup, &in[40], 8);
        return true;
    } else if (out->command == USBIP_CMD_UNLINK) {
        out->u.cmd_unlink.unlink_seqnum = get_be32(&in[20]);
        return true;
    }
    return false;
}

void usbip_pack_ret_submit(uint8_t out[USBIP_URB_HEADER_SIZE],
                           uint32_t seqnum, uint32_t devid,
                           uint32_t direction, uint32_t ep,
                           int32_t status, int32_t actual_length)
{
    memset(out, 0, USBIP_URB_HEADER_SIZE);
    put_be32(&out[0], USBIP_RET_SUBMIT);
    put_be32(&out[4], seqnum);
    put_be32(&out[8], devid);
    put_be32(&out[12], direction);
    put_be32(&out[16], ep);
    put_be32(&out[20], (uint32_t)status);
    put_be32(&out[24], (uint32_t)actual_length);
}

void usbip_pack_ret_unlink(uint8_t out[USBIP_URB_HEADER_SIZE],
                           uint32_t seqnum, uint32_t devid,
                           uint32_t direction, uint32_t ep,
                           int32_t status)
{
    memset(out, 0, USBIP_URB_HEADER_SIZE);
    put_be32(&out[0], USBIP_RET_UNLINK);
    put_be32(&out[4], seqnum);
    put_be32(&out[8], devid);
    put_be32(&out[12], direction);
    put_be32(&out[16], ep);
    put_be32(&out[20], (uint32_t)status);
}

bool usbip_setup_is_clear_endpoint_halt(const uint8_t setup[8], uint8_t *out_ep_addr)
{
    if (setup == NULL) {
        return false;
    }
    /* USB 2.0 §9.4.1 CLEAR_FEATURE(ENDPOINT_HALT):
     * bmRequestType = 0x02 (OUT | Standard | Endpoint)
     * bRequest      = 0x01 (CLEAR_FEATURE)
     * wValue (LE)   = 0x0000 (ENDPOINT_HALT)
     * wIndex (LE)   = endpoint address (non-zero endpoint number)
     * wLength (LE)  = 0x0000
     */
    const uint8_t bm_req_type = setup[0];
    const uint8_t b_request = setup[1];
    const uint16_t w_value = (uint16_t)setup[2] | ((uint16_t)setup[3] << 8);
    const uint16_t w_index = (uint16_t)setup[4] | ((uint16_t)setup[5] << 8);
    const uint16_t w_length = (uint16_t)setup[6] | ((uint16_t)setup[7] << 8);

    if (bm_req_type != 0x02U || b_request != 0x01U || w_value != 0U || w_length != 0U) {
        return false;
    }
    const uint8_t ep_addr = (uint8_t)(w_index & 0xFFU);
    if ((ep_addr & 0x0FU) == 0U) {
        return false;
    }
    if (out_ep_addr != NULL) {
        *out_ep_addr = ep_addr;
    }
    return true;
}

bool usbip_status_needs_pipe_clear(int32_t usbip_errno)
{
    switch (usbip_errno) {
    case USBIP_ERR_EPROTO:
    case USBIP_ERR_EOVERFLOW:
    case USBIP_ERR_ETIMEDOUT:
        return true;
    default:
        return false;
    }
}
