#include "usbip_server.h"
#include "app_types.h"
#include "ui_screen.h"
#include "usb_host_mgr.h"
#include "usbip_proto.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_check.h"
#include "esp_log.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "lwip/tcp.h"

static const char *TAG = "usbip_srv";

#define USBIP_MAX_INFLIGHT      16
#define USBIP_MAX_URB_DATA      4096

typedef struct {
    bool in_use;
    bool unlinked;
    bool is_ctrl;
    uint32_t seqnum;
    uint32_t devid;
    uint32_t direction;
    uint32_t ep;
    uint8_t ep_addr;
    int32_t requested_len;
    usb_transfer_t *xfer;
} usbip_urb_slot_t;

static SemaphoreHandle_t s_tx_mutex = NULL;
static SemaphoreHandle_t s_urb_mutex = NULL;
static TaskHandle_t s_task = NULL;
static volatile bool s_running = false;
static volatile int s_listen_sock = -1;
static volatile int s_client_sock = -1;
static volatile bool s_imported = false;

static usbip_urb_slot_t s_urbs[USBIP_MAX_INFLIGHT];

typedef struct {
    bool connected;
    const char *ip;
} usbip_ui_ctx_t;

static void usbip_ui_mutator(app_status_t *st, void *ctx)
{
    const usbip_ui_ctx_t *u = (const usbip_ui_ctx_t *)ctx;
    st->bridge_client_connected = u->connected;
    if (u->ip != NULL) {
        strlcpy(st->bridge_client_ip, u->ip, sizeof(st->bridge_client_ip));
    } else {
        st->bridge_client_ip[0] = '\0';
    }
}

static void set_usbip_ui(bool connected, const char *ip)
{
    usbip_ui_ctx_t ctx = { .connected = connected, .ip = ip };
    ui_screen_update(usbip_ui_mutator, &ctx);
}

static void inc_tx_mutator(app_status_t *st, void *ctx)
{
    (void)ctx;
    st->tx_packets++;
}

static void inc_rx_mutator(app_status_t *st, void *ctx)
{
    (void)ctx;
    st->rx_packets++;
}

static bool send_all(int sock, const uint8_t *buf, size_t len)
{
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(sock, buf + sent, len - sent, 0);
        if (n <= 0) return false;
        sent += (size_t)n;
    }
    return true;
}

static bool recv_exact(int sock, uint8_t *buf, size_t len)
{
    size_t got = 0;
    while (got < len) {
        ssize_t n = recv(sock, buf + got, len - got, 0);
        if (n <= 0) return false;
        got += (size_t)n;
    }
    return true;
}

static int32_t usb_status_to_linux_errno(usb_transfer_status_t st)
{
    switch (st) {
    case USB_TRANSFER_STATUS_COMPLETED: return 0;
    case USB_TRANSFER_STATUS_STALL:     return USBIP_ERR_EPIPE;
    case USB_TRANSFER_STATUS_TIMED_OUT: return USBIP_ERR_ETIMEDOUT;
    case USB_TRANSFER_STATUS_CANCELED:  return USBIP_ERR_ECONNRESET;
    case USB_TRANSFER_STATUS_OVERFLOW:  return USBIP_ERR_EOVERFLOW;
    case USB_TRANSFER_STATUS_NO_DEVICE: return USBIP_ERR_ENODEV;
    default:                            return USBIP_ERR_EPROTO;
    }
}

static void send_ret_submit_locked_tx(uint32_t seqnum, uint32_t devid,
                                      uint32_t direction, uint32_t ep,
                                      int32_t status, const uint8_t *in_data,
                                      int32_t actual_len)
{
    xSemaphoreTake(s_tx_mutex, portMAX_DELAY);
    int sock = s_client_sock;
    if (sock >= 0 && s_imported) {
        uint8_t hdr[USBIP_URB_HEADER_SIZE];
        usbip_pack_ret_submit(hdr, seqnum, devid, direction, ep, status, actual_len);
        bool ok = send_all(sock, hdr, sizeof(hdr));
        if (ok && direction == USBIP_DIR_IN && actual_len > 0 && in_data != NULL) {
            ok = send_all(sock, in_data, (size_t)actual_len);
        }
        if (!ok) {
            shutdown(sock, SHUT_RDWR);
        }
    }
    xSemaphoreGive(s_tx_mutex);
    ui_screen_update(inc_tx_mutator, NULL);
}

static void send_ret_unlink_locked_tx(uint32_t seqnum, uint32_t devid,
                                      uint32_t direction, uint32_t ep,
                                      int32_t status)
{
    xSemaphoreTake(s_tx_mutex, portMAX_DELAY);
    int sock = s_client_sock;
    if (sock >= 0 && s_imported) {
        uint8_t hdr[USBIP_URB_HEADER_SIZE];
        usbip_pack_ret_unlink(hdr, seqnum, devid, direction, ep, status);
        if (!send_all(sock, hdr, sizeof(hdr))) {
            shutdown(sock, SHUT_RDWR);
        }
    }
    xSemaphoreGive(s_tx_mutex);
}

static void urb_transfer_cb(usb_transfer_t *xfer)
{
    usbip_urb_slot_t *slot = (usbip_urb_slot_t *)xfer->context;
    if (slot == NULL) {
        (void)usb_host_transfer_free(xfer);
        return;
    }

    xSemaphoreTake(s_urb_mutex, portMAX_DELAY);
    const bool was_unlinked = slot->unlinked;
    const bool is_ctrl = slot->is_ctrl;
    const uint32_t seqnum = slot->seqnum;
    const uint32_t devid = slot->devid;
    const uint32_t direction = slot->direction;
    const uint32_t ep = slot->ep;
    const int32_t req_len = slot->requested_len;

    slot->in_use = false;
    slot->xfer = NULL;
    xSemaphoreGive(s_urb_mutex);

    if (!was_unlinked && s_imported) {
        int32_t status = usb_status_to_linux_errno(xfer->status);
        int32_t actual = 0;
        const uint8_t *payload_ptr = xfer->data_buffer;

        if (is_ctrl) {
            actual = xfer->actual_num_bytes - (int32_t)USB_SETUP_PACKET_SIZE;
            if (actual < 0) actual = 0;
            payload_ptr = xfer->data_buffer + USB_SETUP_PACKET_SIZE;
        } else {
            actual = xfer->actual_num_bytes;
        }
        if (actual > req_len) {
            actual = req_len;
        }
        if (direction == USBIP_DIR_OUT && status == 0) {
            actual = req_len;
        }
        send_ret_submit_locked_tx(seqnum, devid, direction, ep, status, payload_ptr, actual);
    }

    (void)usb_host_transfer_free(xfer);
}

static usbip_urb_slot_t *alloc_urb_slot(void)
{
    for (int i = 0; i < USBIP_MAX_INFLIGHT; i++) {
        if (!s_urbs[i].in_use) {
            memset(&s_urbs[i], 0, sizeof(s_urbs[i]));
            s_urbs[i].in_use = true;
            return &s_urbs[i];
        }
    }
    return NULL;
}

static void cancel_all_inflight_urbs(void)
{
    uint8_t eps_to_reset[USBIP_MAX_INFLIGHT];
    size_t ep_cnt = 0;

    xSemaphoreTake(s_urb_mutex, portMAX_DELAY);
    for (int i = 0; i < USBIP_MAX_INFLIGHT; i++) {
        if (s_urbs[i].in_use) {
            s_urbs[i].unlinked = true;
            uint8_t ep = s_urbs[i].ep_addr;
            if (ep != 0) {
                bool dup = false;
                for (size_t k = 0; k < ep_cnt; k++) {
                    if (eps_to_reset[k] == ep) { dup = true; break; }
                }
                if (!dup && ep_cnt < USBIP_MAX_INFLIGHT) {
                    eps_to_reset[ep_cnt++] = ep;
                }
            }
        }
    }
    xSemaphoreGive(s_urb_mutex);

    for (size_t k = 0; k < ep_cnt; k++) {
        (void)usb_host_mgr_raw_endpoint_reset(eps_to_reset[k]);
    }

    /* Wait briefly for USB host callbacks to complete and free transfers */
    for (int w = 0; w < 40; w++) {
        bool any = false;
        xSemaphoreTake(s_urb_mutex, portMAX_DELAY);
        for (int i = 0; i < USBIP_MAX_INFLIGHT; i++) {
            if (s_urbs[i].in_use) { any = true; break; }
        }
        xSemaphoreGive(s_urb_mutex);
        if (!any) break;
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}

static void handle_cmd_submit(const usbip_urb_header_t *hdr, const uint8_t *out_data)
{
    usb_host_client_handle_t client_hdl = NULL;
    usb_device_handle_t dev_hdl = NULL;
    uint8_t mps0 = 64;
    if (!usb_host_mgr_raw_get_handles(&client_hdl, &dev_hdl, &mps0)) {
        send_ret_submit_locked_tx(hdr->seqnum, hdr->devid, hdr->direction, hdr->ep,
                                  USBIP_ERR_ENODEV, NULL, 0);
        return;
    }

    const int32_t req_len = (hdr->u.cmd_submit.transfer_buffer_length > 0)
                                ? hdr->u.cmd_submit.transfer_buffer_length
                                : 0;
    if (req_len > USBIP_MAX_URB_DATA) {
        send_ret_submit_locked_tx(hdr->seqnum, hdr->devid, hdr->direction, hdr->ep,
                                  USBIP_ERR_EOVERFLOW, NULL, 0);
        return;
    }

    /* EP0 Control request */
    if (hdr->ep == 0) {
        usb_setup_packet_t setup;
        memcpy(&setup, hdr->u.cmd_submit.setup, USB_SETUP_PACKET_SIZE);

        /* Intercept Standard Requests managed by ESP-IDF usb_host stack */
        const uint8_t req_type = setup.bmRequestType & USB_BM_REQUEST_TYPE_TYPE_MASK;
        const uint8_t recip = setup.bmRequestType & USB_BM_REQUEST_TYPE_RECIP_MASK;
        if (req_type == USB_BM_REQUEST_TYPE_TYPE_STANDARD) {
            if (setup.bRequest == USB_B_REQUEST_SET_ADDRESS) {
                send_ret_submit_locked_tx(hdr->seqnum, hdr->devid, hdr->direction, 0, 0, NULL, 0);
                return;
            }
            if (setup.bRequest == USB_B_REQUEST_SET_CONFIGURATION &&
                recip == USB_BM_REQUEST_TYPE_RECIP_DEVICE) {
                /* ESP-IDF already selected active config on enumeration; claim all interfaces */
                (void)usb_host_mgr_raw_claim_all();
                send_ret_submit_locked_tx(hdr->seqnum, hdr->devid, hdr->direction, 0, 0, NULL, 0);
                return;
            }
            if (setup.bRequest == USB_B_REQUEST_SET_INTERFACE &&
                recip == USB_BM_REQUEST_TYPE_RECIP_INTERFACE) {
                esp_err_t err = usb_host_mgr_raw_set_interface((uint8_t)setup.wIndex,
                                                               (uint8_t)setup.wValue);
                send_ret_submit_locked_tx(hdr->seqnum, hdr->devid, hdr->direction, 0,
                                          (err == ESP_OK) ? 0 : USBIP_ERR_EPIPE, NULL, 0);
                return;
            }
            if (setup.bRequest == USB_B_REQUEST_CLEAR_FEATURE &&
                recip == USB_BM_REQUEST_TYPE_RECIP_ENDPOINT &&
                setup.wValue == 0 /* ENDPOINT_HALT */) {
                (void)usb_host_mgr_raw_endpoint_reset((uint8_t)(setup.wIndex & 0xFFU));
                /* Also forward CLEAR_FEATURE to device below */
            }
        }

        const size_t total_len = USB_SETUP_PACKET_SIZE + (size_t)req_len;
        if (total_len > CONFIG_USB_HOST_CONTROL_TRANSFER_MAX_SIZE) {
            ESP_LOGW(TAG, "Control URB len %u exceeds max %d",
                     (unsigned)total_len, CONFIG_USB_HOST_CONTROL_TRANSFER_MAX_SIZE);
            send_ret_submit_locked_tx(hdr->seqnum, hdr->devid, hdr->direction, 0,
                                      USBIP_ERR_EOVERFLOW, NULL, 0);
            return;
        }
        const size_t alloc_len = USB_SETUP_PACKET_SIZE +
                                 (((size_t)req_len + mps0 - 1U) / mps0) * mps0;

        xSemaphoreTake(s_urb_mutex, portMAX_DELAY);
        usbip_urb_slot_t *slot = alloc_urb_slot();
        if (slot == NULL) {
            xSemaphoreGive(s_urb_mutex);
            send_ret_submit_locked_tx(hdr->seqnum, hdr->devid, hdr->direction, 0,
                                      USBIP_ERR_EPROTO, NULL, 0);
            return;
        }
        usb_transfer_t *xfer = NULL;
        esp_err_t err = usb_host_transfer_alloc(alloc_len > 64 ? alloc_len : 64, 0, &xfer);
        if (err != ESP_OK) {
            slot->in_use = false;
            xSemaphoreGive(s_urb_mutex);
            send_ret_submit_locked_tx(hdr->seqnum, hdr->devid, hdr->direction, 0,
                                      USBIP_ERR_EPROTO, NULL, 0);
            return;
        }
        memcpy(xfer->data_buffer, &setup, USB_SETUP_PACKET_SIZE);
        if (hdr->direction == USBIP_DIR_OUT && req_len > 0 && out_data != NULL) {
            memcpy(xfer->data_buffer + USB_SETUP_PACKET_SIZE, out_data, (size_t)req_len);
        }
        slot->is_ctrl = true;
        slot->seqnum = hdr->seqnum;
        slot->devid = hdr->devid;
        slot->direction = hdr->direction;
        slot->ep = 0;
        slot->ep_addr = 0;
        slot->requested_len = req_len;
        slot->xfer = xfer;

        xfer->device_handle = dev_hdl;
        xfer->bEndpointAddress = 0;
        xfer->num_bytes = (int)total_len;
        xfer->callback = urb_transfer_cb;
        xfer->context = slot;
        xSemaphoreGive(s_urb_mutex);

        err = usb_host_transfer_submit_control(client_hdl, xfer);
        if (err != ESP_OK) {
            xSemaphoreTake(s_urb_mutex, portMAX_DELAY);
            slot->in_use = false;
            slot->xfer = NULL;
            xSemaphoreGive(s_urb_mutex);
            (void)usb_host_transfer_free(xfer);
            send_ret_submit_locked_tx(hdr->seqnum, hdr->devid, hdr->direction, 0,
                                      USBIP_ERR_EPROTO, NULL, 0);
        }
        return;
    }

    /* Non-EP0 Bulk / Interrupt URB */
    const uint8_t ep_addr = (uint8_t)((hdr->ep & 0x0FU) |
                                      ((hdr->direction == USBIP_DIR_IN) ? 0x80U : 0x00U));
    uint16_t mps = 64;
    if (!usb_host_mgr_raw_find_ep_mps(ep_addr, &mps, NULL) || mps == 0) {
        mps = 64;
    }

    /* ESP-IDF requirement: non-control IN num_bytes MUST be an integer multiple of MPS */
    size_t submit_len = (size_t)req_len;
    if (hdr->direction == USBIP_DIR_IN) {
        if (submit_len == 0) {
            submit_len = mps;
        } else {
            submit_len = ((submit_len + mps - 1U) / mps) * mps;
        }
    }

    xSemaphoreTake(s_urb_mutex, portMAX_DELAY);
    usbip_urb_slot_t *slot = alloc_urb_slot();
    if (slot == NULL) {
        xSemaphoreGive(s_urb_mutex);
        send_ret_submit_locked_tx(hdr->seqnum, hdr->devid, hdr->direction, hdr->ep,
                                  USBIP_ERR_EPROTO, NULL, 0);
        return;
    }

    usb_transfer_t *xfer = NULL;
    esp_err_t err = usb_host_transfer_alloc(submit_len > 0 ? submit_len : mps, 0, &xfer);
    if (err != ESP_OK) {
        slot->in_use = false;
        xSemaphoreGive(s_urb_mutex);
        send_ret_submit_locked_tx(hdr->seqnum, hdr->devid, hdr->direction, hdr->ep,
                                  USBIP_ERR_EPROTO, NULL, 0);
        return;
    }
    if (hdr->direction == USBIP_DIR_OUT && req_len > 0 && out_data != NULL) {
        memcpy(xfer->data_buffer, out_data, (size_t)req_len);
    }

    slot->is_ctrl = false;
    slot->seqnum = hdr->seqnum;
    slot->devid = hdr->devid;
    slot->direction = hdr->direction;
    slot->ep = hdr->ep;
    slot->ep_addr = ep_addr;
    slot->requested_len = req_len;
    slot->xfer = xfer;

    xfer->device_handle = dev_hdl;
    xfer->bEndpointAddress = ep_addr;
    xfer->num_bytes = (int)submit_len;
    if (hdr->direction == USBIP_DIR_OUT && (hdr->u.cmd_submit.transfer_flags & 0x40U /* URB_ZERO_PACKET */)) {
        xfer->flags = USB_TRANSFER_FLAG_ZERO_PACK;
    }
    xfer->callback = urb_transfer_cb;
    xfer->context = slot;
    xSemaphoreGive(s_urb_mutex);

    err = usb_host_transfer_submit(xfer);
    if (err != ESP_OK) {
        xSemaphoreTake(s_urb_mutex, portMAX_DELAY);
        slot->in_use = false;
        slot->xfer = NULL;
        xSemaphoreGive(s_urb_mutex);
        (void)usb_host_transfer_free(xfer);
        send_ret_submit_locked_tx(hdr->seqnum, hdr->devid, hdr->direction, hdr->ep,
                                  USBIP_ERR_EPROTO, NULL, 0);
    }
}

static void handle_cmd_unlink(const usbip_urb_header_t *hdr)
{
    uint8_t ep_to_reset = 0;
    bool found = false;

    xSemaphoreTake(s_urb_mutex, portMAX_DELAY);
    for (int i = 0; i < USBIP_MAX_INFLIGHT; i++) {
        if (s_urbs[i].in_use && s_urbs[i].seqnum == hdr->u.cmd_unlink.unlink_seqnum) {
            s_urbs[i].unlinked = true;
            ep_to_reset = s_urbs[i].ep_addr;
            found = true;
            break;
        }
    }
    xSemaphoreGive(s_urb_mutex);

    if (found && ep_to_reset != 0) {
        (void)usb_host_mgr_raw_endpoint_reset(ep_to_reset);
    }
    send_ret_unlink_locked_tx(hdr->seqnum, hdr->devid, hdr->direction, hdr->ep,
                              found ? USBIP_ERR_ECONNRESET : 0);
}

static void handle_client_session(int csock, const char *peer_ip)
{
    uint8_t op_raw[USBIP_OP_COMMON_SIZE];
    if (!recv_exact(csock, op_raw, sizeof(op_raw))) {
        return;
    }
    usbip_op_common_t op;
    usbip_unpack_op_common(op_raw, &op);

    if (op.code == USBIP_OP_REQ_DEVLIST) {
        usbip_device_info_t dev;
        usbip_iface_info_t ifaces[USB_HOST_MAX_USBIP_IFACES];
        size_t iface_cnt = 0;
        bool has_dev = usb_host_mgr_get_raw_dev_info(&dev, ifaces, USB_HOST_MAX_USBIP_IFACES, &iface_cnt);

        uint8_t rep[USBIP_OP_COMMON_SIZE + 4 + USBIP_USB_DEVICE_SIZE +
                    USB_HOST_MAX_USBIP_IFACES * USBIP_USB_IFACE_SIZE];
        size_t rep_len = usbip_pack_rep_devlist(rep, sizeof(rep),
                                                has_dev ? &dev : NULL,
                                                ifaces, iface_cnt);
        if (rep_len > 0) {
            (void)send_all(csock, rep, rep_len);
        }
        return;
    }

    if (op.code != USBIP_OP_REQ_IMPORT) {
        ESP_LOGW(TAG, "Unsupported USB/IP op code 0x%04x from %s", (unsigned)op.code, peer_ip);
        return;
    }

    char busid[USBIP_BUSID_SIZE + 1];
    memset(busid, 0, sizeof(busid));
    if (!recv_exact(csock, (uint8_t *)busid, USBIP_BUSID_SIZE)) {
        return;
    }

    usbip_device_info_t dev;
    bool has_dev = usb_host_mgr_get_raw_dev_info(&dev, NULL, 0, NULL);
    bool busid_ok = has_dev && (strcmp(busid, dev.busid) == 0);

    uint8_t rep[USBIP_OP_COMMON_SIZE + USBIP_USB_DEVICE_SIZE];
    size_t rep_len = usbip_pack_rep_import(rep, sizeof(rep),
                                           busid_ok ? 0U : 1U,
                                           busid_ok ? &dev : NULL);
    if (rep_len == 0 || !send_all(csock, rep, rep_len) || !busid_ok) {
        ESP_LOGW(TAG, "USB/IP IMPORT rejected for busid='%s' (has_dev=%d)", busid, has_dev);
        return;
    }

    /* Claim all interfaces before entering URB loop */
    (void)usb_host_mgr_raw_claim_all();

    xSemaphoreTake(s_tx_mutex, portMAX_DELAY);
    s_client_sock = csock;
    s_imported = true;
    xSemaphoreGive(s_tx_mutex);
    set_usbip_ui(true, peer_ip);
    ESP_LOGI(TAG, "USB/IP client imported busid=%s (%04x:%04x) from %s",
             dev.busid, (unsigned)dev.idVendor, (unsigned)dev.idProduct, peer_ip);

    uint8_t *out_buf = malloc(USBIP_MAX_URB_DATA);

    while (s_running && s_imported) {
        uint8_t urb_raw[USBIP_URB_HEADER_SIZE];
        if (!recv_exact(csock, urb_raw, sizeof(urb_raw))) {
            break;
        }
        usbip_urb_header_t hdr;
        if (!usbip_unpack_urb_header(urb_raw, &hdr)) {
            ESP_LOGW(TAG, "Unknown USB/IP URB command 0x%lx", (unsigned long)hdr.command);
            break;
        }
        ui_screen_update(inc_rx_mutator, NULL);

        if (hdr.command == USBIP_CMD_SUBMIT) {
            int32_t out_len = (hdr.direction == USBIP_DIR_OUT && hdr.u.cmd_submit.transfer_buffer_length > 0)
                                  ? hdr.u.cmd_submit.transfer_buffer_length
                                  : 0;
            if (out_len > USBIP_MAX_URB_DATA || out_buf == NULL) {
                break;
            }
            if (out_len > 0 && !recv_exact(csock, out_buf, (size_t)out_len)) {
                break;
            }
            handle_cmd_submit(&hdr, (out_len > 0) ? out_buf : NULL);
        } else if (hdr.command == USBIP_CMD_UNLINK) {
            handle_cmd_unlink(&hdr);
        }
    }

    free(out_buf);

    xSemaphoreTake(s_tx_mutex, portMAX_DELAY);
    s_imported = false;
    s_client_sock = -1;
    xSemaphoreGive(s_tx_mutex);

    cancel_all_inflight_urbs();
    usb_host_mgr_raw_release_all();
    set_usbip_ui(false, "");
    ESP_LOGI(TAG, "USB/IP session ended (%s)", peer_ip);
}

static void usbip_server_task(void *arg)
{
    (void)arg;
    int lsock = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (lsock < 0) {
        ESP_LOGE(TAG, "socket failed: errno=%d", errno);
        s_running = false;
        s_task = NULL;
        vTaskDelete(NULL);
        return;
    }

    int opt = 1;
    setsockopt(lsock, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(APP_USBIP_TCP_PORT);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);

    if (bind(lsock, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(lsock, 2) != 0) {
        ESP_LOGE(TAG, "bind/listen port %d failed: errno=%d", APP_USBIP_TCP_PORT, errno);
        close(lsock);
        s_running = false;
        s_task = NULL;
        vTaskDelete(NULL);
        return;
    }
    s_listen_sock = lsock;
    ESP_LOGI(TAG, "USB/IP v1.1.1 server listening on TCP %d", APP_USBIP_TCP_PORT);

    while (s_running) {
        struct sockaddr_in peer;
        socklen_t peer_len = sizeof(peer);
        int csock = accept(lsock, (struct sockaddr *)&peer, &peer_len);
        if (csock < 0) {
            if (!s_running) break;
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }

        int nodelay = 1;
        setsockopt(csock, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
        int keepalive = 1;
        setsockopt(csock, SOL_SOCKET, SO_KEEPALIVE, &keepalive, sizeof(keepalive));

        char peer_ip[20] = "";
        inet_ntop(AF_INET, &peer.sin_addr, peer_ip, sizeof(peer_ip));
        handle_client_session(csock, peer_ip);
        close(csock);
    }

    close(lsock);
    s_listen_sock = -1;
    s_task = NULL;
    vTaskDelete(NULL);
}

esp_err_t usbip_server_start(void)
{
    if (s_running) {
        return ESP_OK;
    }
    if (s_tx_mutex == NULL) {
        s_tx_mutex = xSemaphoreCreateMutex();
    }
    if (s_urb_mutex == NULL) {
        s_urb_mutex = xSemaphoreCreateMutex();
    }
    ESP_RETURN_ON_FALSE(s_tx_mutex && s_urb_mutex, ESP_ERR_NO_MEM, TAG, "mutex alloc failed");

    memset(s_urbs, 0, sizeof(s_urbs));
    s_running = true;
    BaseType_t ok = xTaskCreate(usbip_server_task, "usbip_srv", 6144, NULL, 7, &s_task);
    if (ok != pdPASS) {
        s_running = false;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void usbip_server_stop(void)
{
    if (!s_running) {
        return;
    }
    s_running = false;
    s_imported = false;
    if (s_client_sock >= 0) {
        shutdown(s_client_sock, SHUT_RDWR);
    }
    if (s_listen_sock >= 0) {
        shutdown(s_listen_sock, SHUT_RDWR);
        close(s_listen_sock);
        s_listen_sock = -1;
    }
    for (int i = 0; i < 40 && s_task != NULL; i++) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    cancel_all_inflight_urbs();
    usb_host_mgr_raw_release_all();
    set_usbip_ui(false, "");
}

bool usbip_server_has_client(void)
{
    return s_imported;
}

void usbip_server_on_usb_event(bool attached)
{
    if (!attached && s_imported) {
        ESP_LOGW(TAG, "USB device detached during USB/IP session - closing client");
        s_imported = false;
        if (s_client_sock >= 0) {
            shutdown(s_client_sock, SHUT_RDWR);
        }
    }
}
