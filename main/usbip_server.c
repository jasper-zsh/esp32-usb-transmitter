#include "usbip_server.h"
#include "app_types.h"
#include "ui_screen.h"
#include "usb_host_mgr.h"
#include "usbip_proto.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "lwip/tcp.h"

static const char *TAG = "usbip_srv";

#define USBIP_MAX_INFLIGHT          32
#define USBIP_TX_QUEUE_LEN          96
#define USBIP_MAX_URB_DATA          4096

#define USBIP_HANDSHAKE_RCVTIMEO_S  5
#define USBIP_TX_SNDTIMEO_S         3
#define USBIP_TCP_KEEPIDLE_S        5
#define USBIP_TCP_KEEPINTVL_S       2
#define USBIP_TCP_KEEPCNT           3
#define USBIP_UI_SYNC_INTERVAL_MS   50

typedef struct {
    bool in_use;
    bool unlinked;
    bool is_ctrl;
    bool resubmit_on_cancel;
    uint8_t clear_halt_ep;
    uint32_t session_id;
    uint32_t seqnum;
    uint32_t devid;
    uint32_t direction;
    uint32_t ep;
    uint8_t ep_addr;
    int32_t requested_len;
    usb_transfer_t *xfer;
} usbip_urb_slot_t;

typedef enum {
    USBIP_TX_RET_SUBMIT_XFER = 1,
    USBIP_TX_RET_SUBMIT_ERR,
    USBIP_TX_RET_UNLINK,
    USBIP_TX_RESUBMIT_IN,
} usbip_tx_kind_t;

typedef struct {
    usbip_tx_kind_t kind;
    uint32_t session_id;
    uint32_t seqnum;
    uint32_t devid;
    uint32_t direction;
    uint32_t ep;
    uint8_t ep_addr;
    uint8_t clear_halt_ep;
    bool need_pipe_clear;
    bool is_ctrl;
    int32_t status;
    int32_t req_len;
    usbip_urb_slot_t *slot;
    usb_transfer_t *xfer;
} usbip_tx_msg_t;

static SemaphoreHandle_t s_tx_mutex = NULL;
static SemaphoreHandle_t s_urb_mutex = NULL;
static QueueHandle_t s_tx_queue = NULL;
static TaskHandle_t s_task = NULL;
static TaskHandle_t s_tx_task = NULL;
static portMUX_TYPE s_stat_mux = portMUX_INITIALIZER_UNLOCKED;

static volatile bool s_running = false;
static volatile int s_listen_sock = -1;
static volatile int s_client_sock = -1;
static volatile bool s_imported = false;
static volatile bool s_session_active = false;
static volatile uint32_t s_session_id = 0;

static uint32_t s_pending_tx = 0;
static uint32_t s_pending_rx = 0;
static uint32_t s_pending_urb_err = 0;
static uint32_t s_pending_ep_rec = 0;

static usbip_urb_slot_t s_urbs[USBIP_MAX_INFLIGHT];

/* ---------- UI & Diagnostic Telemetry ---------- */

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

typedef struct {
    uint32_t tx;
    uint32_t rx;
    uint32_t urb_err;
    uint32_t ep_rec;
} usbip_stat_delta_t;

static void apply_stats_mutator(app_status_t *st, void *ctx)
{
    const usbip_stat_delta_t *d = (const usbip_stat_delta_t *)ctx;
    st->tx_packets += d->tx;
    st->rx_packets += d->rx;
    st->usbip_urb_errors += d->urb_err;
    st->usbip_ep_recoveries += d->ep_rec;
}

static void bump_stats(uint32_t tx, uint32_t rx, uint32_t urb_err, uint32_t ep_rec)
{
    portENTER_CRITICAL(&s_stat_mux);
    s_pending_tx += tx;
    s_pending_rx += rx;
    s_pending_urb_err += urb_err;
    s_pending_ep_rec += ep_rec;
    portEXIT_CRITICAL(&s_stat_mux);
}

static void flush_stats_to_ui(void)
{
    usbip_stat_delta_t d;
    portENTER_CRITICAL(&s_stat_mux);
    d.tx = s_pending_tx;
    d.rx = s_pending_rx;
    d.urb_err = s_pending_urb_err;
    d.ep_rec = s_pending_ep_rec;
    s_pending_tx = 0;
    s_pending_rx = 0;
    s_pending_urb_err = 0;
    s_pending_ep_rec = 0;
    portEXIT_CRITICAL(&s_stat_mux);

    if (d.tx != 0 || d.rx != 0 || d.urb_err != 0 || d.ep_rec != 0) {
        ui_screen_update(apply_stats_mutator, &d);
    }
}

/* ---------- Socket Helpers ---------- */

static void trigger_client_shutdown_async(void)
{
    const int sock = s_client_sock;
    if (sock >= 0) {
        shutdown(sock, SHUT_RDWR);
    }
}

static bool send_all(int sock, const uint8_t *buf, size_t len)
{
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = send(sock, buf + sent, len - sent, 0);
        if (n <= 0) {
            return false;
        }
        sent += (size_t)n;
    }
    return true;
}

static bool recv_exact(int sock, uint8_t *buf, size_t len)
{
    size_t got = 0;
    while (got < len) {
        ssize_t n = recv(sock, buf + got, len - got, 0);
        if (n <= 0) {
            return false;
        }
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

static void send_ret_submit_sock(uint32_t session_id, uint32_t seqnum, uint32_t devid,
                                 uint32_t direction, uint32_t ep,
                                 int32_t status, const uint8_t *in_data,
                                 int32_t actual_len)
{
    xSemaphoreTake(s_tx_mutex, portMAX_DELAY);
    const int sock = s_client_sock;
    if (sock >= 0 && s_imported && session_id == s_session_id) {
        uint8_t hdr[USBIP_URB_HEADER_SIZE];
        usbip_pack_ret_submit(hdr, seqnum, devid, direction, ep, status, actual_len);
        bool ok = send_all(sock, hdr, sizeof(hdr));
        if (ok && direction == USBIP_DIR_IN && actual_len > 0 && in_data != NULL) {
            ok = send_all(sock, in_data, (size_t)actual_len);
        }
        if (!ok) {
            ESP_LOGW(TAG, "USB/IP TX RET_SUBMIT send failed (errno=%d) - closing session", errno);
            shutdown(sock, SHUT_RDWR);
        }
    }
    xSemaphoreGive(s_tx_mutex);
    bump_stats(1, 0, 0, 0);
}

static void send_ret_unlink_sock(uint32_t session_id, uint32_t seqnum, uint32_t devid,
                                 uint32_t direction, uint32_t ep,
                                 int32_t status)
{
    xSemaphoreTake(s_tx_mutex, portMAX_DELAY);
    const int sock = s_client_sock;
    if (sock >= 0 && s_imported && session_id == s_session_id) {
        uint8_t hdr[USBIP_URB_HEADER_SIZE];
        usbip_pack_ret_unlink(hdr, seqnum, devid, direction, ep, status);
        if (!send_all(sock, hdr, sizeof(hdr))) {
            ESP_LOGW(TAG, "USB/IP TX RET_UNLINK send failed (errno=%d) - closing session", errno);
            shutdown(sock, SHUT_RDWR);
        }
    }
    xSemaphoreGive(s_tx_mutex);
}

static void enqueue_tx_err(uint32_t session_id, uint32_t seqnum, uint32_t devid,
                           uint32_t direction, uint32_t ep, int32_t status)
{
    if (s_tx_queue == NULL) {
        return;
    }
    usbip_tx_msg_t msg;
    memset(&msg, 0, sizeof(msg));
    msg.kind = USBIP_TX_RET_SUBMIT_ERR;
    msg.session_id = session_id;
    msg.seqnum = seqnum;
    msg.devid = devid;
    msg.direction = direction;
    msg.ep = ep;
    msg.status = status;
    if (xQueueSend(s_tx_queue, &msg, pdMS_TO_TICKS(100)) != pdTRUE) {
        ESP_LOGW(TAG, "USB/IP TX queue full (err reply) - closing session");
        trigger_client_shutdown_async();
    }
}

static void enqueue_tx_unlink(uint32_t session_id, uint32_t seqnum, uint32_t devid,
                              uint32_t direction, uint32_t ep, int32_t status)
{
    if (s_tx_queue == NULL) {
        return;
    }
    usbip_tx_msg_t msg;
    memset(&msg, 0, sizeof(msg));
    msg.kind = USBIP_TX_RET_UNLINK;
    msg.session_id = session_id;
    msg.seqnum = seqnum;
    msg.devid = devid;
    msg.direction = direction;
    msg.ep = ep;
    msg.status = status;
    if (xQueueSend(s_tx_queue, &msg, pdMS_TO_TICKS(100)) != pdTRUE) {
        ESP_LOGW(TAG, "USB/IP TX queue full (unlink reply) - closing session");
        trigger_client_shutdown_async();
    }
}

/* ---------- Non-Blocking USB Host Completion Callback (runs on usb_cli) ---------- */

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
    const uint32_t session_id = slot->session_id;
    const uint32_t seqnum = slot->seqnum;
    const uint32_t devid = slot->devid;
    const uint32_t direction = slot->direction;
    const uint32_t ep = slot->ep;
    const uint8_t ep_addr = slot->ep_addr;
    const uint8_t clear_halt_ep = slot->clear_halt_ep;
    const int32_t req_len = slot->requested_len;

    /*
     * If a sibling URB on the same endpoint was UNLINKed and flushed this non-unlinked
     * Interrupt/Bulk IN URB before it transferred any bytes, offload an in-place resubmit
     * to usbip_tx_task instead of reporting a spurious -ECONNRESET to the host.
     */
    const bool can_resubmit =
        !was_unlinked &&
        slot->resubmit_on_cancel &&
        !is_ctrl &&
        direction == USBIP_DIR_IN &&
        xfer->status == USB_TRANSFER_STATUS_CANCELED &&
        xfer->actual_num_bytes == 0 &&
        s_imported &&
        (session_id == s_session_id);

    if (can_resubmit) {
        slot->resubmit_on_cancel = false;
        /* Keep slot->in_use = true and slot->xfer = xfer until usbip_tx_task handles it */
        xSemaphoreGive(s_urb_mutex);

        usbip_tx_msg_t msg;
        memset(&msg, 0, sizeof(msg));
        msg.kind = USBIP_TX_RESUBMIT_IN;
        msg.session_id = session_id;
        msg.seqnum = seqnum;
        msg.devid = devid;
        msg.direction = direction;
        msg.ep = ep;
        msg.ep_addr = ep_addr;
        msg.req_len = req_len;
        msg.slot = slot;
        msg.xfer = xfer;

        if (s_tx_queue == NULL || xQueueSend(s_tx_queue, &msg, 0) != pdTRUE) {
            xSemaphoreTake(s_urb_mutex, portMAX_DELAY);
            if (slot->xfer == xfer) {
                slot->in_use = false;
                slot->xfer = NULL;
            }
            xSemaphoreGive(s_urb_mutex);
            (void)usb_host_transfer_free(xfer);
            trigger_client_shutdown_async();
        }
        return;
    }

    slot->in_use = false;
    slot->xfer = NULL;
    slot->resubmit_on_cancel = false;
    xSemaphoreGive(s_urb_mutex);

    if (was_unlinked || !s_imported || session_id != s_session_id) {
        (void)usb_host_transfer_free(xfer);
        return;
    }

    const int32_t status = usb_status_to_linux_errno(xfer->status);
    usbip_tx_msg_t msg;
    memset(&msg, 0, sizeof(msg));
    msg.kind = USBIP_TX_RET_SUBMIT_XFER;
    msg.session_id = session_id;
    msg.seqnum = seqnum;
    msg.devid = devid;
    msg.direction = direction;
    msg.ep = ep;
    msg.ep_addr = ep_addr;
    msg.is_ctrl = is_ctrl;
    msg.status = status;
    msg.req_len = req_len;
    msg.clear_halt_ep = (is_ctrl && xfer->status == USB_TRANSFER_STATUS_COMPLETED) ? clear_halt_ep : 0U;
    msg.need_pipe_clear = (!is_ctrl && ep_addr != 0U && usbip_status_needs_pipe_clear(status));
    msg.xfer = xfer;

    /* NEVER block inside usb_cli; queue is sized > max inflight URBs */
    if (s_tx_queue == NULL || xQueueSend(s_tx_queue, &msg, 0) != pdTRUE) {
        (void)usb_host_transfer_free(xfer);
        trigger_client_shutdown_async();
    }
}

/* ---------- Dedicated TX & Endpoint-Recovery Task (decoupled from usb_cli) ---------- */

static void handle_tx_resubmit_in(const usbip_tx_msg_t *msg)
{
    usbip_urb_slot_t *slot = msg->slot;
    usb_transfer_t *xfer = msg->xfer;
    if (slot == NULL || xfer == NULL) {
        if (xfer != NULL) {
            (void)usb_host_transfer_free(xfer);
        }
        return;
    }

    xSemaphoreTake(s_urb_mutex, portMAX_DELAY);
    const bool still_valid =
        slot->in_use &&
        !slot->unlinked &&
        (slot->xfer == xfer) &&
        s_imported &&
        (slot->session_id == s_session_id) &&
        (msg->session_id == s_session_id);
    if (!still_valid) {
        if (slot->xfer == xfer) {
            slot->in_use = false;
            slot->xfer = NULL;
        }
        xSemaphoreGive(s_urb_mutex);
        (void)usb_host_transfer_free(xfer);
        return;
    }
    xSemaphoreGive(s_urb_mutex);

    esp_err_t err = usb_host_transfer_submit(xfer);
    if (err == ESP_ERR_INVALID_STATE && usb_host_mgr_has_device()) {
        if (usb_host_mgr_raw_endpoint_clear(msg->ep_addr) == ESP_OK) {
            bump_stats(0, 0, 0, 1);
            err = usb_host_transfer_submit(xfer);
        }
    }
    if (err != ESP_OK) {
        xSemaphoreTake(s_urb_mutex, portMAX_DELAY);
        if (slot->xfer == xfer) {
            slot->in_use = false;
            slot->xfer = NULL;
        }
        xSemaphoreGive(s_urb_mutex);
        (void)usb_host_transfer_free(xfer);
        bump_stats(0, 0, 1, 0);
        send_ret_submit_sock(msg->session_id, msg->seqnum, msg->devid,
                             msg->direction, msg->ep, USBIP_ERR_ECONNRESET, NULL, 0);
    }
}

static void drain_tx_queue(void)
{
    if (s_tx_queue == NULL) {
        return;
    }
    usbip_tx_msg_t msg;
    while (xQueueReceive(s_tx_queue, &msg, 0) == pdTRUE) {
        if (msg.kind == USBIP_TX_RESUBMIT_IN && msg.slot != NULL) {
            xSemaphoreTake(s_urb_mutex, portMAX_DELAY);
            if (msg.slot->xfer == msg.xfer) {
                msg.slot->in_use = false;
                msg.slot->xfer = NULL;
            }
            xSemaphoreGive(s_urb_mutex);
        }
        if (msg.xfer != NULL) {
            (void)usb_host_transfer_free(msg.xfer);
        }
    }
}

static void usbip_tx_task(void *arg)
{
    (void)arg;
    int64_t last_ui_sync_ms = 0;
    int64_t last_err_log_ms = 0;

    while (s_running) {
        usbip_tx_msg_t msg;
        if (xQueueReceive(s_tx_queue, &msg, pdMS_TO_TICKS(USBIP_UI_SYNC_INTERVAL_MS)) == pdTRUE) {
            if (msg.kind == USBIP_TX_RESUBMIT_IN) {
                handle_tx_resubmit_in(&msg);
            } else if (msg.kind == USBIP_TX_RET_SUBMIT_XFER) {
                usb_transfer_t *xfer = msg.xfer;
                if (xfer != NULL) {
                    if (s_imported && msg.session_id == s_session_id) {
                        /*
                         * 1. After device ACKs CLEAR_FEATURE(ENDPOINT_HALT), sync host DWC2
                         *    data toggle to DATA0 and clear pipe BEFORE returning RET_SUBMIT.
                         * 2. After transient bus errors (ERROR / OVERFLOW / TIMED_OUT), DWC2
                         *    leaves the pipe HALTED; clear it back to ACTIVE (preserving data
                         *    toggle) BEFORE returning RET_SUBMIT so the host's retry succeeds.
                         */
                        if (msg.clear_halt_ep != 0U) {
                            esp_err_t cerr = usb_host_mgr_raw_endpoint_clear_halt(msg.clear_halt_ep);
                            if (cerr == ESP_OK) {
                                bump_stats(0, 0, 0, 1);
                            }
                            ESP_LOGI(TAG, "USB/IP CLEAR_FEATURE(HALT) EP 0x%02x -> HCD reset toggle+clear (%s)",
                                     (unsigned)msg.clear_halt_ep, esp_err_to_name(cerr));
                        } else if (msg.need_pipe_clear) {
                            bump_stats(0, 0, 1, 0);
                            esp_err_t cerr = usb_host_mgr_raw_endpoint_clear(msg.ep_addr);
                            if (cerr == ESP_OK) {
                                bump_stats(0, 0, 0, 1);
                            }
                            const int64_t now_ms = esp_timer_get_time() / 1000LL;
                            if (now_ms - last_err_log_ms >= 2000LL) {
                                ESP_LOGW(TAG, "USB/IP EP 0x%02x transient err=%ld -> HCD pipe clear (%s)",
                                         (unsigned)msg.ep_addr, (long)msg.status, esp_err_to_name(cerr));
                                last_err_log_ms = now_ms;
                            }
                        } else if (msg.status != 0 && msg.status != USBIP_ERR_ECONNRESET) {
                            bump_stats(0, 0, 1, 0);
                        }

                        int32_t actual = 0;
                        const uint8_t *payload_ptr = xfer->data_buffer;
                        if (msg.is_ctrl) {
                            actual = xfer->actual_num_bytes - (int32_t)USB_SETUP_PACKET_SIZE;
                            if (actual < 0) actual = 0;
                            payload_ptr = xfer->data_buffer + USB_SETUP_PACKET_SIZE;
                        } else {
                            actual = xfer->actual_num_bytes;
                        }
                        if (actual > msg.req_len) {
                            actual = msg.req_len;
                        }
                        if (msg.direction == USBIP_DIR_OUT && msg.status == 0) {
                            actual = msg.req_len;
                        }
                        send_ret_submit_sock(msg.session_id, msg.seqnum, msg.devid,
                                             msg.direction, msg.ep, msg.status,
                                             payload_ptr, actual);
                    }
                    (void)usb_host_transfer_free(xfer);
                }
            } else if (msg.kind == USBIP_TX_RET_SUBMIT_ERR) {
                if (msg.status != 0) {
                    bump_stats(0, 0, 1, 0);
                }
                send_ret_submit_sock(msg.session_id, msg.seqnum, msg.devid,
                                     msg.direction, msg.ep, msg.status, NULL, 0);
            } else if (msg.kind == USBIP_TX_RET_UNLINK) {
                send_ret_unlink_sock(msg.session_id, msg.seqnum, msg.devid,
                                     msg.direction, msg.ep, msg.status);
            }
        }

        const int64_t now_ms = esp_timer_get_time() / 1000LL;
        if (now_ms - last_ui_sync_ms >= USBIP_UI_SYNC_INTERVAL_MS) {
            flush_stats_to_ui();
            last_ui_sync_ms = now_ms;
        }
    }

    drain_tx_queue();
    flush_stats_to_ui();
    s_tx_task = NULL;
    vTaskDelete(NULL);
}

/* ---------- URB Slot Management ---------- */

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
            s_urbs[i].resubmit_on_cancel = false;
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

    /* Wait briefly for USB host callbacks & TX queue items to complete and free transfers */
    for (int w = 0; w < 50; w++) {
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

/* ---------- URB Submit & Unlink Handlers (run on usbip_srv) ---------- */

static void handle_cmd_submit(uint32_t session_id, const usbip_urb_header_t *hdr,
                              const uint8_t *out_data)
{
    usb_host_client_handle_t client_hdl = NULL;
    usb_device_handle_t dev_hdl = NULL;
    uint8_t mps0 = 64;
    if (!usb_host_mgr_raw_get_handles(&client_hdl, &dev_hdl, &mps0)) {
        enqueue_tx_err(session_id, hdr->seqnum, hdr->devid, hdr->direction, hdr->ep,
                       USBIP_ERR_ENODEV);
        return;
    }

    const int32_t req_len = (hdr->u.cmd_submit.transfer_buffer_length > 0)
                                ? hdr->u.cmd_submit.transfer_buffer_length
                                : 0;
    if (req_len > USBIP_MAX_URB_DATA) {
        enqueue_tx_err(session_id, hdr->seqnum, hdr->devid, hdr->direction, hdr->ep,
                       USBIP_ERR_EOVERFLOW);
        return;
    }

    /* EP0 Control request */
    if (hdr->ep == 0) {
        usb_setup_packet_t setup;
        memcpy(&setup, hdr->u.cmd_submit.setup, USB_SETUP_PACKET_SIZE);

        /* Intercept Standard Requests managed by ESP-IDF usb_host stack */
        const uint8_t req_type = setup.bmRequestType & USB_BM_REQUEST_TYPE_TYPE_MASK;
        const uint8_t recip = setup.bmRequestType & USB_BM_REQUEST_TYPE_RECIP_MASK;
        uint8_t clear_halt_ep = 0;

        if (req_type == USB_BM_REQUEST_TYPE_TYPE_STANDARD) {
            if (setup.bRequest == USB_B_REQUEST_SET_ADDRESS) {
                enqueue_tx_err(session_id, hdr->seqnum, hdr->devid, hdr->direction, 0, 0);
                return;
            }
            if (setup.bRequest == USB_B_REQUEST_SET_CONFIGURATION &&
                recip == USB_BM_REQUEST_TYPE_RECIP_DEVICE) {
                /* ESP-IDF already selected active config on enumeration; claim all interfaces */
                (void)usb_host_mgr_raw_claim_all();
                enqueue_tx_err(session_id, hdr->seqnum, hdr->devid, hdr->direction, 0, 0);
                return;
            }
            if (setup.bRequest == USB_B_REQUEST_SET_INTERFACE &&
                recip == USB_BM_REQUEST_TYPE_RECIP_INTERFACE) {
                esp_err_t err = usb_host_mgr_raw_set_interface((uint8_t)setup.wIndex,
                                                               (uint8_t)setup.wValue);
                enqueue_tx_err(session_id, hdr->seqnum, hdr->devid, hdr->direction, 0,
                               (err == ESP_OK) ? 0 : USBIP_ERR_EPIPE);
                return;
            }
            if (usbip_setup_is_clear_endpoint_halt(hdr->u.cmd_submit.setup, &clear_halt_ep)) {
                /*
                 * Forward CLEAR_FEATURE(ENDPOINT_HALT) to the physical device first;
                 * usbip_tx_task will halt/flush/reset_data_toggle/clear the DWC2 pipe
                 * AFTER the device ACKs and BEFORE sending RET_SUBMIT back to the host.
                 */
            }
        }

        const size_t total_len = USB_SETUP_PACKET_SIZE + (size_t)req_len;
        if (total_len > CONFIG_USB_HOST_CONTROL_TRANSFER_MAX_SIZE) {
            ESP_LOGW(TAG, "Control URB len %u exceeds max %d",
                     (unsigned)total_len, CONFIG_USB_HOST_CONTROL_TRANSFER_MAX_SIZE);
            enqueue_tx_err(session_id, hdr->seqnum, hdr->devid, hdr->direction, 0,
                           USBIP_ERR_EOVERFLOW);
            return;
        }
        const size_t alloc_len = USB_SETUP_PACKET_SIZE +
                                 (((size_t)req_len + mps0 - 1U) / mps0) * mps0;

        xSemaphoreTake(s_urb_mutex, portMAX_DELAY);
        usbip_urb_slot_t *slot = alloc_urb_slot();
        if (slot == NULL) {
            xSemaphoreGive(s_urb_mutex);
            enqueue_tx_err(session_id, hdr->seqnum, hdr->devid, hdr->direction, 0,
                           USBIP_ERR_EPROTO);
            return;
        }
        usb_transfer_t *xfer = NULL;
        esp_err_t err = usb_host_transfer_alloc(alloc_len > 64 ? alloc_len : 64, 0, &xfer);
        if (err != ESP_OK) {
            slot->in_use = false;
            xSemaphoreGive(s_urb_mutex);
            enqueue_tx_err(session_id, hdr->seqnum, hdr->devid, hdr->direction, 0,
                           USBIP_ERR_EPROTO);
            return;
        }
        memcpy(xfer->data_buffer, &setup, USB_SETUP_PACKET_SIZE);
        if (hdr->direction == USBIP_DIR_OUT && req_len > 0 && out_data != NULL) {
            memcpy(xfer->data_buffer + USB_SETUP_PACKET_SIZE, out_data, (size_t)req_len);
        }

        slot->is_ctrl = true;
        slot->clear_halt_ep = clear_halt_ep;
        slot->session_id = session_id;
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
            enqueue_tx_err(session_id, hdr->seqnum, hdr->devid, hdr->direction, 0,
                           USBIP_ERR_EPROTO);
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
        enqueue_tx_err(session_id, hdr->seqnum, hdr->devid, hdr->direction, hdr->ep,
                       USBIP_ERR_EPROTO);
        return;
    }

    usb_transfer_t *xfer = NULL;
    esp_err_t err = usb_host_transfer_alloc(submit_len > 0 ? submit_len : mps, 0, &xfer);
    if (err != ESP_OK) {
        slot->in_use = false;
        xSemaphoreGive(s_urb_mutex);
        enqueue_tx_err(session_id, hdr->seqnum, hdr->devid, hdr->direction, hdr->ep,
                       USBIP_ERR_EPROTO);
        return;
    }
    if (hdr->direction == USBIP_DIR_OUT && req_len > 0 && out_data != NULL) {
        memcpy(xfer->data_buffer, out_data, (size_t)req_len);
    }

    slot->is_ctrl = false;
    slot->session_id = session_id;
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
    if (err == ESP_ERR_INVALID_STATE && usb_host_mgr_has_device()) {
        /*
         * Defense-in-depth: if the DWC2 pipe is still HALTED (e.g., host retried before
         * usbip_tx_task cleared it, or retried after STALL without CLEAR_FEATURE),
         * clear the host pipe back to ACTIVE and retry submit once.
         */
        if (usb_host_mgr_raw_endpoint_clear(ep_addr) == ESP_OK) {
            bump_stats(0, 0, 0, 1);
            err = usb_host_transfer_submit(xfer);
        }
    }
    if (err != ESP_OK) {
        xSemaphoreTake(s_urb_mutex, portMAX_DELAY);
        slot->in_use = false;
        slot->xfer = NULL;
        xSemaphoreGive(s_urb_mutex);
        (void)usb_host_transfer_free(xfer);
        enqueue_tx_err(session_id, hdr->seqnum, hdr->devid, hdr->direction, hdr->ep,
                       USBIP_ERR_EPROTO);
    }
}

static void handle_cmd_unlink(uint32_t session_id, const usbip_urb_header_t *hdr)
{
    uint8_t ep_to_reset = 0;
    bool found = false;

    xSemaphoreTake(s_urb_mutex, portMAX_DELAY);
    for (int i = 0; i < USBIP_MAX_INFLIGHT; i++) {
        if (s_urbs[i].in_use && s_urbs[i].seqnum == hdr->u.cmd_unlink.unlink_seqnum) {
            s_urbs[i].unlinked = true;
            s_urbs[i].resubmit_on_cancel = false;
            ep_to_reset = s_urbs[i].ep_addr;
            found = true;
            break;
        }
    }
    /* Protect sibling non-unlinked IN URBs on the same endpoint from being killed by flush */
    if (found && ep_to_reset != 0U) {
        for (int i = 0; i < USBIP_MAX_INFLIGHT; i++) {
            if (s_urbs[i].in_use && !s_urbs[i].unlinked &&
                !s_urbs[i].is_ctrl &&
                s_urbs[i].direction == USBIP_DIR_IN &&
                s_urbs[i].ep_addr == ep_to_reset) {
                s_urbs[i].resubmit_on_cancel = true;
            }
        }
    }
    xSemaphoreGive(s_urb_mutex);

    if (found && ep_to_reset != 0U) {
        (void)usb_host_mgr_raw_endpoint_reset(ep_to_reset);
    }
    enqueue_tx_unlink(session_id, hdr->seqnum, hdr->devid, hdr->direction, hdr->ep,
                      found ? USBIP_ERR_ECONNRESET : 0);
}

/* ---------- Client Session & TCP Server Task ---------- */

static void handle_client_session(int csock, const char *peer_ip)
{
    /* Bound handshake receive wait so stalled probes cannot wedge the accept loop */
    struct timeval hs_to = { .tv_sec = USBIP_HANDSHAKE_RCVTIMEO_S, .tv_usec = 0 };
    setsockopt(csock, SOL_SOCKET, SO_RCVTIMEO, &hs_to, sizeof(hs_to));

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

    /* Disable SO_RCVTIMEO for active session; TCP keepalive (5s + 2s*3) detects dead peers */
    struct timeval no_to = { .tv_sec = 0, .tv_usec = 0 };
    setsockopt(csock, SOL_SOCKET, SO_RCVTIMEO, &no_to, sizeof(no_to));

    /* Claim all interfaces before entering URB loop */
    (void)usb_host_mgr_raw_claim_all();

    s_session_active = true;
    xSemaphoreTake(s_tx_mutex, portMAX_DELAY);
    const uint32_t session_id = ++s_session_id;
    s_client_sock = csock;
    s_imported = true;
    xSemaphoreGive(s_tx_mutex);
    set_usbip_ui(true, peer_ip);
    ESP_LOGI(TAG, "USB/IP client imported busid=%s (%04x:%04x) from %s (sess=%lu)",
             dev.busid, (unsigned)dev.idVendor, (unsigned)dev.idProduct,
             peer_ip, (unsigned long)session_id);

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
        bump_stats(0, 1, 0, 0);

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
            handle_cmd_submit(session_id, &hdr, (out_len > 0) ? out_buf : NULL);
        } else if (hdr.command == USBIP_CMD_UNLINK) {
            handle_cmd_unlink(session_id, &hdr);
        }
    }

    free(out_buf);

    /*
     * Shut down socket first (outside s_tx_mutex) so usbip_tx_task unblocks immediately
     * if it is mid-send, then take s_tx_mutex to clear s_client_sock before close(csock).
     */
    s_imported = false;
    shutdown(csock, SHUT_RDWR);

    xSemaphoreTake(s_tx_mutex, portMAX_DELAY);
    s_session_id++;
    s_client_sock = -1;
    xSemaphoreGive(s_tx_mutex);

    cancel_all_inflight_urbs();
    usb_host_mgr_raw_release_all();
    flush_stats_to_ui();
    set_usbip_ui(false, "");
    s_session_active = false;
    ESP_LOGI(TAG, "USB/IP session ended (%s, sess=%lu)", peer_ip, (unsigned long)session_id);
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
        int keepidle = USBIP_TCP_KEEPIDLE_S;
        int keepintvl = USBIP_TCP_KEEPINTVL_S;
        int keepcnt = USBIP_TCP_KEEPCNT;
        setsockopt(csock, SOL_SOCKET, SO_KEEPALIVE, &keepalive, sizeof(keepalive));
        setsockopt(csock, IPPROTO_TCP, TCP_KEEPIDLE, &keepidle, sizeof(keepidle));
        setsockopt(csock, IPPROTO_TCP, TCP_KEEPINTVL, &keepintvl, sizeof(keepintvl));
        setsockopt(csock, IPPROTO_TCP, TCP_KEEPCNT, &keepcnt, sizeof(keepcnt));

        struct timeval snd_to = { .tv_sec = USBIP_TX_SNDTIMEO_S, .tv_usec = 0 };
        setsockopt(csock, SOL_SOCKET, SO_SNDTIMEO, &snd_to, sizeof(snd_to));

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
    if (s_tx_queue == NULL) {
        s_tx_queue = xQueueCreate(USBIP_TX_QUEUE_LEN, sizeof(usbip_tx_msg_t));
    }
    ESP_RETURN_ON_FALSE(s_tx_mutex && s_urb_mutex && s_tx_queue,
                        ESP_ERR_NO_MEM, TAG, "sync/queue alloc failed");

    memset(s_urbs, 0, sizeof(s_urbs));
    s_running = true;

    BaseType_t ok_tx = xTaskCreatePinnedToCore(usbip_tx_task, "usbip_tx", 4096, NULL, 8, &s_tx_task, 1);
    if (ok_tx != pdPASS) {
        s_running = false;
        return ESP_ERR_NO_MEM;
    }

    BaseType_t ok_srv = xTaskCreatePinnedToCore(usbip_server_task, "usbip_srv", 6144, NULL, 7, &s_task, 1);
    if (ok_srv != pdPASS) {
        s_running = false;
        for (int i = 0; i < 30 && s_tx_task != NULL; i++) {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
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
    trigger_client_shutdown_async();
    if (s_listen_sock >= 0) {
        shutdown(s_listen_sock, SHUT_RDWR);
        close(s_listen_sock);
        s_listen_sock = -1;
    }
    for (int i = 0; i < 60 && (s_task != NULL || s_tx_task != NULL); i++) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    cancel_all_inflight_urbs();
    drain_tx_queue();
    usb_host_mgr_raw_release_all();
    flush_stats_to_ui();
    set_usbip_ui(false, "");
    s_session_active = false;
}

bool usbip_server_has_client(void)
{
    return s_imported;
}

void usbip_server_on_usb_event(bool attached)
{
    if (!attached && (s_imported || s_session_active)) {
        ESP_LOGW(TAG, "USB device detached during USB/IP session - closing client");
        s_imported = false;
        trigger_client_shutdown_async();
        /* Wait briefly for handle_client_session() to cancel URBs and release interfaces before device_close */
        for (int i = 0; i < 50 && s_session_active; i++) {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
    }
}

void usbip_server_on_wifi_disconnected(void)
{
    if (s_imported || s_session_active) {
        ESP_LOGW(TAG, "Wi-Fi STA disconnected during USB/IP session - closing client");
        s_imported = false;
        trigger_client_shutdown_async();
    }
}
