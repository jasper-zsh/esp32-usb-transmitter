#include "usb_host_mgr.h"
#include "mdns_service.h"
#include "uhid_proto.h"
#include "ui_screen.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "soc/usb_reg.h"
#include "soc/usb_struct.h"
#include "usb/usb_helpers.h"
#include "usb/usb_host.h"

static const char *TAG = "usb_host_mgr";

#define USB_DESC_TYPE_HID               0x21U
#define USB_DESC_TYPE_HID_REPORT        0x22U

#define USB_HID_REQ_GET_REPORT          0x01U
#define USB_HID_REQ_SET_REPORT          0x09U
#define USB_HID_REQ_SET_IDLE            0x0AU

typedef struct {
    bool active;
    bool claimed;
    uint8_t ep_in_addr;
    uint16_t ep_in_mps;
    usb_transfer_t *in_xfer;
    volatile bool xfer_in_flight;
    volatile bool needs_recovery;
    volatile bool was_stalled;
    uint8_t consecutive_errors;
    int64_t next_retry_ms;
    usb_hid_iface_info_t info;
} hid_iface_slot_t;

typedef struct {
    uint8_t iface_num;
    uint8_t alt_setting;
    bool claimed;
} raw_iface_slot_t;

static SemaphoreHandle_t s_mgr_mutex = NULL;
static SemaphoreHandle_t s_ctrl_lock = NULL;
static portMUX_TYPE s_ctrl_mux = portMUX_INITIALIZER_UNLOCKED;

static usb_host_client_handle_t s_client_hdl = NULL;
static usb_device_handle_t s_dev_hdl = NULL;
static uint8_t s_dev_addr = 0;
static uint8_t s_dev_mps0 = 64;
static usb_speed_t s_dev_speed = USB_SPEED_FULL;
static usb_device_desc_t s_dev_desc;
static char s_product_str[APP_USB_STR_MAX_LEN] = "";

static volatile usb_backend_mode_t s_backend = USB_BACKEND_NONE;
static usb_hid_callbacks_t s_hid_cbs;
static usb_raw_dev_event_cb_t s_raw_cb = NULL;

static hid_iface_slot_t s_hid_slots[USB_HOST_MAX_HID_IFACES];
static raw_iface_slot_t s_raw_ifaces[USB_HOST_MAX_USBIP_IFACES];
static size_t s_raw_iface_cnt = 0;

static void ascii_from_usb_str(const usb_str_desc_t *sdesc, char *out, size_t out_sz)
{
    if (out_sz == 0) return;
    out[0] = '\0';
    if (sdesc == NULL || sdesc->bLength < 2) {
        return;
    }
    size_t nchars = (size_t)(sdesc->bLength - 2U) / 2U;
    size_t j = 0;
    for (size_t i = 0; i < nchars && j + 1 < out_sz; i++) {
        uint16_t ch = sdesc->wData[i];
        out[j++] = (ch >= 0x20U && ch < 0x7FU) ? (char)ch : '?';
    }
    out[j] = '\0';
}

typedef struct {
    bool attached;
    uint8_t dev_addr;
    uint16_t vid;
    uint16_t pid;
    uint8_t num_ifaces;
    uint8_t hid_ifaces;
    bool touch_found;
    uint8_t touch_slots;
    uint16_t touch_rdesc_len;
    uint16_t touch_max_x;
    uint16_t touch_max_y;
    uint8_t hid_kinds_mask;
    const char *product;
} usb_ui_ctx_t;

static void usb_ui_mutator(app_status_t *st, void *ctx)
{
    const usb_ui_ctx_t *u = (const usb_ui_ctx_t *)ctx;
    st->usb_attached = u->attached;
    st->usb_dev_addr = u->dev_addr;
    st->usb_vid = u->vid;
    st->usb_pid = u->pid;
    st->usb_num_ifaces = u->num_ifaces;
    st->usb_hid_ifaces = u->hid_ifaces;
    st->usb_touch_found = u->touch_found;
    st->usb_touch_slots = u->touch_slots;
    st->usb_touch_rdesc_len = u->touch_rdesc_len;
    st->usb_touch_max_x = u->touch_max_x;
    st->usb_touch_max_y = u->touch_max_y;
    st->usb_hid_kinds_mask = u->hid_kinds_mask;
    if (u->product != NULL) {
        strlcpy(st->usb_product, u->product, sizeof(st->usb_product));
    } else {
        st->usb_product[0] = '\0';
    }
    if (!u->attached) {
        st->touch_contacts = 0;
        st->touch_reported_cnt = 0;
        st->touch_peak_contacts = 0;
        st->touch_pts_count = 0;
        st->touch_decode_ok = 0;
        st->touch_decode_fail = 0;
        st->hid_rate_hz = 0;
        st->last_hid_len = 0;
    }
}

static void publish_usb_ui(bool attached, uint8_t num_ifaces, uint8_t hid_ifaces)
{
    usb_ui_ctx_t ctx = {
        .attached = attached,
        .dev_addr = attached ? s_dev_addr : 0,
        .vid = attached ? s_dev_desc.idVendor : 0,
        .pid = attached ? s_dev_desc.idProduct : 0,
        .num_ifaces = attached ? num_ifaces : 0,
        .hid_ifaces = attached ? hid_ifaces : 0,
        .product = attached ? s_product_str : "",
    };
    if (attached) {
        for (int i = 0; i < USB_HOST_MAX_HID_IFACES; i++) {
            const hid_iface_slot_t *slot = &s_hid_slots[i];
            if (!slot->active) {
                continue;
            }
            switch (slot->info.meta.kind) {
            case HID_IFACE_KIND_TOUCHSCREEN:
                ctx.hid_kinds_mask |= APP_HID_KIND_BIT_TOUCH;
                if (!ctx.touch_found) {
                    ctx.touch_found = true;
                    ctx.touch_slots = slot->info.meta.touch_slots;
                    ctx.touch_rdesc_len = slot->info.rdesc_len;
                    ctx.touch_max_x = slot->info.meta.logical_max_x;
                    ctx.touch_max_y = slot->info.meta.logical_max_y;
                }
                break;
            case HID_IFACE_KIND_MOUSE:
                ctx.hid_kinds_mask |= APP_HID_KIND_BIT_MOUSE;
                break;
            case HID_IFACE_KIND_KEYBOARD:
                ctx.hid_kinds_mask |= APP_HID_KIND_BIT_KBD;
                break;
            default:
                ctx.hid_kinds_mask |= APP_HID_KIND_BIT_OTHER;
                break;
            }
        }
    }
    ui_screen_update(usb_ui_mutator, &ctx);
    mdns_service_sync_status();
}

typedef struct {
    SemaphoreHandle_t sem;
    bool caller_timed_out;
    bool completed;
    usb_transfer_status_t status;
    int actual;
} sync_ctrl_ctx_t;

static void sync_ctrl_cb(usb_transfer_t *xfer)
{
    sync_ctrl_ctx_t *ctx = (sync_ctrl_ctx_t *)xfer->context;
    if (ctx == NULL) {
        (void)usb_host_transfer_free(xfer);
        return;
    }

    bool orphan = false;
    portENTER_CRITICAL(&s_ctrl_mux);
    ctx->status = xfer->status;
    ctx->actual = xfer->actual_num_bytes;
    ctx->completed = true;
    orphan = ctx->caller_timed_out;
    portEXIT_CRITICAL(&s_ctrl_mux);

    if (orphan) {
        (void)usb_host_transfer_free(xfer);
        vSemaphoreDelete(ctx->sem);
        free(ctx);
    } else {
        xSemaphoreGive(ctx->sem);
    }
}

static esp_err_t do_sync_control(const usb_setup_packet_t *setup,
                                 uint8_t *data, size_t data_len,
                                 size_t *out_actual_data_len)
{
    if (s_dev_hdl == NULL || s_client_hdl == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (data_len > USB_HOST_MAX_RDESC_LEN) {
        return ESP_ERR_INVALID_SIZE;
    }

    xSemaphoreTake(s_ctrl_lock, portMAX_DELAY);

    sync_ctrl_ctx_t *ctx = calloc(1, sizeof(sync_ctrl_ctx_t));
    if (ctx == NULL) {
        xSemaphoreGive(s_ctrl_lock);
        return ESP_ERR_NO_MEM;
    }
    ctx->sem = xSemaphoreCreateBinary();
    if (ctx->sem == NULL) {
        free(ctx);
        xSemaphoreGive(s_ctrl_lock);
        return ESP_ERR_NO_MEM;
    }

    const bool is_in = (setup->bmRequestType & USB_BM_REQUEST_TYPE_DIR_IN) != 0;
    const int mps0 = (s_dev_mps0 > 0) ? (int)s_dev_mps0 : 64;
    /* ESP-IDF DWC2 requires Control IN data stage rounded up to EP0 MPS */
    const size_t xfer_data_len = (is_in && data_len > 0)
                                     ? (size_t)usb_round_up_to_mps((int)data_len, mps0)
                                     : data_len;
    const size_t total_len = USB_SETUP_PACKET_SIZE + xfer_data_len;
    const size_t alloc_len = (total_len < 64U) ? 64U : total_len;
    usb_transfer_t *xfer = NULL;
    esp_err_t err = usb_host_transfer_alloc(alloc_len, 0, &xfer);
    if (err != ESP_OK) {
        vSemaphoreDelete(ctx->sem);
        free(ctx);
        xSemaphoreGive(s_ctrl_lock);
        return err;
    }

    memcpy(xfer->data_buffer, setup, USB_SETUP_PACKET_SIZE);
    if (!is_in && data != NULL && data_len > 0) {
        memcpy(xfer->data_buffer + USB_SETUP_PACKET_SIZE, data, data_len);
    }

    xfer->device_handle = s_dev_hdl;
    xfer->bEndpointAddress = 0;
    xfer->num_bytes = (int)total_len;
    xfer->callback = sync_ctrl_cb;
    xfer->context = ctx;

    err = usb_host_transfer_submit_control(s_client_hdl, xfer);
    if (err != ESP_OK) {
        (void)usb_host_transfer_free(xfer);
        vSemaphoreDelete(ctx->sem);
        free(ctx);
        xSemaphoreGive(s_ctrl_lock);
        return err;
    }

    if (xSemaphoreTake(ctx->sem, pdMS_TO_TICKS(1500)) != pdTRUE) {
        /* Transfer ownership to sync_ctrl_cb if not yet completed -> never UAF an in-flight URB */
        bool already_done = false;
        portENTER_CRITICAL(&s_ctrl_mux);
        if (ctx->completed) {
            already_done = true;
        } else {
            ctx->caller_timed_out = true;
        }
        portEXIT_CRITICAL(&s_ctrl_mux);

        if (!already_done) {
            ESP_LOGW(TAG, "Control transfer timed out (req=0x%02x)", (unsigned)setup->bRequest);
            xSemaphoreGive(s_ctrl_lock);
            return ESP_ERR_TIMEOUT;
        }
        /* Completed right at timeout boundary; consume token and proceed normally */
        (void)xSemaphoreTake(ctx->sem, 0);
    }

    if (ctx->status != USB_TRANSFER_STATUS_COMPLETED) {
        err = (ctx->status == USB_TRANSFER_STATUS_STALL) ? ESP_ERR_NOT_SUPPORTED : ESP_FAIL;
    } else {
        int payload_bytes = ctx->actual - (int)USB_SETUP_PACKET_SIZE;
        if (payload_bytes < 0) payload_bytes = 0;
        if (is_in && data != NULL && payload_bytes > 0) {
            size_t copy_len = ((size_t)payload_bytes < data_len) ? (size_t)payload_bytes : data_len;
            memcpy(data, xfer->data_buffer + USB_SETUP_PACKET_SIZE, copy_len);
        }
        if (out_actual_data_len != NULL) {
            *out_actual_data_len = (size_t)payload_bytes;
        }
        err = ESP_OK;
    }

    (void)usb_host_transfer_free(xfer);
    vSemaphoreDelete(ctx->sem);
    free(ctx);
    xSemaphoreGive(s_ctrl_lock);
    return err;
}

static void signal_hid_recovery(void);

static int64_t hid_recovery_backoff_ms(uint8_t err_cnt)
{
    if (err_cnt <= 1U) {
        return 20LL;
    }
    if (err_cnt == 2U) {
        return 50LL;
    }
    if (err_cnt == 3U) {
        return 100LL;
    }
    return 200LL;
}

static void hid_in_transfer_cb(usb_transfer_t *xfer)
{
    hid_iface_slot_t *slot = (hid_iface_slot_t *)xfer->context;
    if (slot == NULL) {
        return;
    }

    if (xfer->status == USB_TRANSFER_STATUS_COMPLETED) {
        slot->consecutive_errors = 0;
        if (xfer->actual_num_bytes > 0 &&
            s_backend == USB_BACKEND_HID && s_hid_cbs.on_hid_report != NULL) {
            s_hid_cbs.on_hid_report(slot->info.iface_num, &slot->info.meta,
                                    xfer->data_buffer, (size_t)xfer->actual_num_bytes);
        }

        if (slot->active && s_backend == USB_BACKEND_HID && s_dev_hdl != NULL) {
            esp_err_t err = usb_host_transfer_submit(xfer);
            if (err == ESP_OK) {
                return;
            }
            ESP_LOGW(TAG, "HID resubmit failed (iface %u ep 0x%02x): %s -> scheduling recovery",
                     (unsigned)slot->info.iface_num, (unsigned)slot->ep_in_addr,
                     esp_err_to_name(err));
            if (slot->consecutive_errors < 20U) {
                slot->consecutive_errors++;
            }
            slot->was_stalled = false;
            slot->next_retry_ms = (esp_timer_get_time() / 1000LL) +
                                  hid_recovery_backoff_ms(slot->consecutive_errors);
            slot->needs_recovery = true;
            slot->xfer_in_flight = false;
            signal_hid_recovery();
            return;
        }

        slot->xfer_in_flight = false;
        return;
    }

    /*
     * On ESP32-S3 DWC2 HCD, any non-control pipe error (ERROR / OVERFLOW / STALL / TIMED_OUT —
     * e.g. triggered by an NVS flash erase pause during BLE bond clear/save or a USB bus glitch)
     * transitions the HCD pipe to HCD_PIPE_STATE_HALTED. ESP-IDF flushes pending URBs before
     * calling this callback but leaves the pipe HALTED, so immediately calling
     * usb_host_transfer_submit() here fails with ESP_ERR_INVALID_STATE and permanently stops
     * polling. Offload pipe clear (and CLEAR_FEATURE(ENDPOINT_HALT) on STALL) to usb_worker_task.
     */
    if (xfer->status != USB_TRANSFER_STATUS_NO_DEVICE &&
        slot->active && s_backend == USB_BACKEND_HID && s_dev_hdl != NULL) {
        ESP_LOGW(TAG, "HID iface %u EP 0x%02x xfer status=%d -> scheduling endpoint recovery",
                 (unsigned)slot->info.iface_num, (unsigned)slot->ep_in_addr, (int)xfer->status);
        if (slot->consecutive_errors < 20U) {
            slot->consecutive_errors++;
        }
        slot->was_stalled = (xfer->status == USB_TRANSFER_STATUS_STALL);
        slot->next_retry_ms = (esp_timer_get_time() / 1000LL) +
                              hid_recovery_backoff_ms(slot->consecutive_errors);
        slot->needs_recovery = true;
        slot->xfer_in_flight = false;
        signal_hid_recovery();
        return;
    }

    slot->xfer_in_flight = false;
}

static void stop_hid_backend_locked(bool notify_detach)
{
    for (int i = 0; i < USB_HOST_MAX_HID_IFACES; i++) {
        hid_iface_slot_t *slot = &s_hid_slots[i];
        if (!slot->active && !slot->claimed) {
            continue;
        }
        uint8_t iface_num = slot->info.iface_num;
        slot->active = false;
        slot->needs_recovery = false;
        slot->was_stalled = false;

        if (s_dev_hdl != NULL && slot->claimed && slot->ep_in_addr != 0) {
            (void)usb_host_endpoint_halt(s_dev_hdl, slot->ep_in_addr);
            (void)usb_host_endpoint_flush(s_dev_hdl, slot->ep_in_addr);
            (void)usb_host_endpoint_clear(s_dev_hdl, slot->ep_in_addr);
        }

        /* Release mutex briefly while letting client task drain canceled callbacks */
        for (int w = 0; w < 30 && slot->xfer_in_flight; w++) {
            xSemaphoreGive(s_mgr_mutex);
            vTaskDelay(pdMS_TO_TICKS(10));
            xSemaphoreTake(s_mgr_mutex, portMAX_DELAY);
        }

        if (slot->in_xfer != NULL) {
            (void)usb_host_transfer_free(slot->in_xfer);
            slot->in_xfer = NULL;
        }
        if (s_dev_hdl != NULL && slot->claimed) {
            (void)usb_host_interface_release(s_client_hdl, s_dev_hdl, iface_num);
            slot->claimed = false;
        }
        if (notify_detach && s_hid_cbs.on_hid_detach != NULL) {
            s_hid_cbs.on_hid_detach(iface_num);
        }
        memset(slot, 0, sizeof(*slot));
    }
}

static void activate_touchscreen_multitouch(uint8_t iface_num, const hid_iface_meta_t *meta)
{
    if (meta == NULL || meta->kind != HID_IFACE_KIND_TOUCHSCREEN) {
        return;
    }

    if (meta->feat_max_contacts_id != 0) {
        uint8_t max_buf[4] = {0};
        size_t max_got = 0;
        usb_setup_packet_t get_max = {
            .bmRequestType = USB_BM_REQUEST_TYPE_DIR_IN | USB_BM_REQUEST_TYPE_TYPE_CLASS | USB_BM_REQUEST_TYPE_RECIP_INTERFACE,
            .bRequest = USB_HID_REQ_GET_REPORT,
            .wValue = (uint16_t)((0x03U << 8) | meta->feat_max_contacts_id),
            .wIndex = iface_num,
            .wLength = 2,
        };
        esp_err_t merr = do_sync_control(&get_max, max_buf, 2, &max_got);
        ESP_LOGI(TAG, "HID IF%u GET_REPORT(MaxContacts 0x%02x) -> %s (len=%u, val=%u)",
                 (unsigned)iface_num, (unsigned)meta->feat_max_contacts_id, esp_err_to_name(merr),
                 (unsigned)max_got, (unsigned)((max_got >= 2) ? max_buf[1] : max_buf[0]));
    }

    if (meta->feat_dev_mode_id != 0) {
        /*
         * Match Linux hid-multitouch mt_set_modes(): directly write Device Mode = 0x02 (Multi-Input)
         * with Device Identifier = 0x00. Do NOT issue GET_REPORT(0x21) first — wch.cn 27c0:0859 does
         * not implement GET_REPORT(0x21) and echoes the raw USB SETUP header (a1 01 21), which would
         * corrupt Device Identifier to 0x21 (out of Logical Max 0x0A).
         */
        uint8_t mode_pkt[3] = { meta->feat_dev_mode_id, 0x02U, 0x00U };
        usb_setup_packet_t set_mode = {
            .bmRequestType = USB_BM_REQUEST_TYPE_DIR_OUT | USB_BM_REQUEST_TYPE_TYPE_CLASS | USB_BM_REQUEST_TYPE_RECIP_INTERFACE,
            .bRequest = USB_HID_REQ_SET_REPORT,
            .wValue = (uint16_t)((0x03U << 8) | meta->feat_dev_mode_id),
            .wIndex = iface_num,
            .wLength = 3,
        };
        esp_err_t serr = do_sync_control(&set_mode, mode_pkt, 3, NULL);
        if (serr != ESP_OK) {
            /* Fallback: some controllers omit Device Identifier and expect a 2-byte Feature report */
            set_mode.wLength = 2;
            serr = do_sync_control(&set_mode, mode_pkt, 2, NULL);
        }
        ESP_LOGI(TAG, "HID IF%u SET_REPORT(Multi-Input 0x%02x -> 0x02, id=0, len=%u) -> %s",
                 (unsigned)iface_num, (unsigned)meta->feat_dev_mode_id,
                 (unsigned)set_mode.wLength, esp_err_to_name(serr));
    }
}

static void start_hid_backend_locked(void)
{
    if (s_dev_hdl == NULL) {
        return;
    }

    const usb_config_desc_t *cfg = NULL;
    if (usb_host_get_active_config_descriptor(s_dev_hdl, &cfg) != ESP_OK || cfg == NULL) {
        ESP_LOGE(TAG, "Failed to get active config descriptor");
        return;
    }

    int offset = 0;
    const usb_standard_desc_t *cur = (const usb_standard_desc_t *)cfg;
    uint8_t hid_count = 0;

    while ((cur = usb_parse_next_descriptor_of_type(cur, cfg->wTotalLength,
                                                    USB_B_DESCRIPTOR_TYPE_INTERFACE,
                                                    &offset)) != NULL) {
        const usb_intf_desc_t *intf = (const usb_intf_desc_t *)cur;
        if (intf->bAlternateSetting != 0 || intf->bInterfaceClass != USB_CLASS_HID) {
            continue;
        }
        if (hid_count >= USB_HOST_MAX_HID_IFACES) {
            break;
        }

        /* Find HID class descriptor (report descriptor length) and Interrupt IN endpoint */
        uint16_t expected_rdesc_len = 0;
        uint8_t ep_in_addr = 0;
        uint16_t ep_in_mps = 64;

        int sub_off = offset;
        const usb_standard_desc_t *sub = cur;
        while ((sub = usb_parse_next_descriptor(sub, cfg->wTotalLength, &sub_off)) != NULL) {
            if (sub->bDescriptorType == USB_B_DESCRIPTOR_TYPE_INTERFACE) {
                break;
            }
            if (sub->bDescriptorType == USB_DESC_TYPE_HID && sub->bLength >= 9) {
                const uint8_t *raw = (const uint8_t *)sub;
                expected_rdesc_len = (uint16_t)raw[7] | ((uint16_t)raw[8] << 8);
            } else if (sub->bDescriptorType == USB_B_DESCRIPTOR_TYPE_ENDPOINT) {
                const usb_ep_desc_t *ep = (const usb_ep_desc_t *)sub;
                const uint8_t xfer_type = ep->bmAttributes & 0x03U;
                const bool is_in = (ep->bEndpointAddress & 0x80U) != 0U;
                if (xfer_type == USB_TRANSFER_TYPE_INTR && is_in && ep_in_addr == 0) {
                    ep_in_addr = ep->bEndpointAddress;
                    ep_in_mps = ep->wMaxPacketSize;
                }
            }
        }

        if (ep_in_addr == 0) {
            continue;
        }

        hid_iface_slot_t *slot = &s_hid_slots[hid_count];
        memset(slot, 0, sizeof(*slot));
        slot->info.iface_num = intf->bInterfaceNumber;
        slot->info.vid = s_dev_desc.idVendor;
        slot->info.pid = s_dev_desc.idProduct;
        slot->info.bcd_device = s_dev_desc.bcdDevice;
        strlcpy(slot->info.product, s_product_str, sizeof(slot->info.product));
        slot->ep_in_addr = ep_in_addr;
        slot->ep_in_mps = (ep_in_mps > 0) ? ep_in_mps : 64;

        esp_err_t err = usb_host_interface_claim(s_client_hdl, s_dev_hdl,
                                                 intf->bInterfaceNumber, 0);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Claim HID iface %u failed: %s",
                     (unsigned)intf->bInterfaceNumber, esp_err_to_name(err));
            continue;
        }
        slot->claimed = true;

        /* Release mutex around synchronous EP0 control transfers so client task won't deadlock */
        xSemaphoreGive(s_mgr_mutex);

        /* SET_IDLE(0) - standard usbhid init (ignore STALL) */
        usb_setup_packet_t set_idle = {
            .bmRequestType = USB_BM_REQUEST_TYPE_DIR_OUT | USB_BM_REQUEST_TYPE_TYPE_CLASS | USB_BM_REQUEST_TYPE_RECIP_INTERFACE,
            .bRequest = USB_HID_REQ_SET_IDLE,
            .wValue = 0,
            .wIndex = intf->bInterfaceNumber,
            .wLength = 0,
        };
        (void)do_sync_control(&set_idle, NULL, 0, NULL);

        /* Fetch full HID Report Descriptor (supports up to 1024B - e.g. 704B TouchScreen) */
        uint16_t fetch_len = (expected_rdesc_len > 0 && expected_rdesc_len <= USB_HOST_MAX_RDESC_LEN)
                                 ? expected_rdesc_len
                                 : (uint16_t)USB_HOST_MAX_RDESC_LEN;
        if (fetch_len > USB_HOST_MAX_RDESC_LEN) {
            fetch_len = USB_HOST_MAX_RDESC_LEN;
        }

        usb_setup_packet_t get_rdesc = {
            .bmRequestType = USB_BM_REQUEST_TYPE_DIR_IN | USB_BM_REQUEST_TYPE_TYPE_STANDARD | USB_BM_REQUEST_TYPE_RECIP_INTERFACE,
            .bRequest = USB_B_REQUEST_GET_DESCRIPTOR,
            .wValue = (uint16_t)((USB_DESC_TYPE_HID_REPORT << 8) | 0x00U),
            .wIndex = intf->bInterfaceNumber,
            .wLength = fetch_len,
        };
        size_t got_len = 0;
        esp_err_t rerr = do_sync_control(&get_rdesc, slot->info.rdesc, fetch_len, &got_len);
        if (rerr == ESP_OK && got_len > 0) {
            slot->info.rdesc_len = (uint16_t)got_len;
            hid_desc_inspect(slot->info.rdesc, slot->info.rdesc_len, &slot->info.meta);
            ESP_LOGI(TAG, "HID iface %u: rdesc=%uB kind=%d abs_mouse=%d slots=%u maxX=%u maxY=%u ep=0x%02x mps=%u",
                     (unsigned)intf->bInterfaceNumber, (unsigned)got_len,
                     (int)slot->info.meta.kind, (int)slot->info.meta.mouse_is_absolute,
                     (unsigned)slot->info.meta.touch_slots,
                     (unsigned)slot->info.meta.logical_max_x, (unsigned)slot->info.meta.logical_max_y,
                     (unsigned)ep_in_addr, (unsigned)slot->ep_in_mps);
            /* Match Linux usbhid + hid-multitouch probe order: activate Multi-Input on IF0 before probing sibling IF1/IF2 */
            if (slot->info.meta.kind == HID_IFACE_KIND_TOUCHSCREEN) {
                activate_touchscreen_multitouch(intf->bInterfaceNumber, &slot->info.meta);
            }
        } else {
            ESP_LOGW(TAG, "GET_DESCRIPTOR(HID Report) iface %u failed: %s",
                     (unsigned)intf->bInterfaceNumber, esp_err_to_name(rerr));
        }

        xSemaphoreTake(s_mgr_mutex, portMAX_DELAY);

        /* Allocate MPS-aligned Interrupt IN transfer and begin continuous polling */
        err = usb_host_transfer_alloc(slot->ep_in_mps, 0, &slot->in_xfer);
        if (err == ESP_OK) {
            slot->in_xfer->device_handle = s_dev_hdl;
            slot->in_xfer->bEndpointAddress = slot->ep_in_addr;
            slot->in_xfer->num_bytes = (int)slot->ep_in_mps;
            slot->in_xfer->callback = hid_in_transfer_cb;
            slot->in_xfer->context = slot;
            slot->active = true;
            slot->xfer_in_flight = true;

            if (s_hid_cbs.on_hid_attach != NULL) {
                s_hid_cbs.on_hid_attach(&slot->info);
            }

            err = usb_host_transfer_submit(slot->in_xfer);
            if (err != ESP_OK) {
                slot->was_stalled = false;
                slot->next_retry_ms = (esp_timer_get_time() / 1000LL) + 50LL;
                slot->needs_recovery = true;
                slot->xfer_in_flight = false;
                ESP_LOGW(TAG, "Initial HID IN submit failed (iface %u): %s -> scheduling recovery",
                         (unsigned)intf->bInterfaceNumber, esp_err_to_name(err));
                signal_hid_recovery();
            }
            hid_count++;
        } else {
            (void)usb_host_interface_release(s_client_hdl, s_dev_hdl, intf->bInterfaceNumber);
            slot->claimed = false;
        }
    }

    publish_usb_ui(true, cfg->bNumInterfaces, hid_count);
}

static void handle_device_attached(uint8_t dev_addr)
{
    xSemaphoreTake(s_mgr_mutex, portMAX_DELAY);
    if (s_dev_hdl != NULL) {
        ESP_LOGW(TAG, "Ignoring additional USB device addr=%u (single active device supported)",
                 (unsigned)dev_addr);
        xSemaphoreGive(s_mgr_mutex);
        return;
    }

    usb_device_handle_t hdl = NULL;
    esp_err_t err = usb_host_device_open(s_client_hdl, dev_addr, &hdl);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "usb_host_device_open(%u) failed: %s", (unsigned)dev_addr, esp_err_to_name(err));
        xSemaphoreGive(s_mgr_mutex);
        return;
    }

    const usb_device_desc_t *ddesc = NULL;
    if (usb_host_get_device_descriptor(hdl, &ddesc) != ESP_OK || ddesc == NULL) {
        (void)usb_host_device_close(s_client_hdl, hdl);
        xSemaphoreGive(s_mgr_mutex);
        return;
    }

    /* Defensive check: never claim USB Hub devices */
    if (ddesc->bDeviceClass == USB_CLASS_HUB) {
        ESP_LOGI(TAG, "USB Hub detected (addr=%u, %04x:%04x) - managed by host hub driver",
                 (unsigned)dev_addr, (unsigned)ddesc->idVendor, (unsigned)ddesc->idProduct);
        (void)usb_host_device_close(s_client_hdl, hdl);
        xSemaphoreGive(s_mgr_mutex);
        return;
    }

    usb_device_info_t dinfo;
    memset(&dinfo, 0, sizeof(dinfo));
    (void)usb_host_device_info(hdl, &dinfo);

    s_dev_hdl = hdl;
    s_dev_addr = dev_addr;
    s_dev_mps0 = (dinfo.bMaxPacketSize0 > 0) ? dinfo.bMaxPacketSize0 : 64;
    s_dev_speed = dinfo.speed;
    s_dev_desc = *ddesc;
    ascii_from_usb_str(dinfo.str_desc_product, s_product_str, sizeof(s_product_str));
    if (s_product_str[0] == '\0') {
        snprintf(s_product_str, sizeof(s_product_str), "USB-%04X:%04X",
                 (unsigned)s_dev_desc.idVendor, (unsigned)s_dev_desc.idProduct);
    }

    const usb_config_desc_t *cfg = NULL;
    uint8_t num_ifaces = 0;
    if (usb_host_get_active_config_descriptor(hdl, &cfg) == ESP_OK && cfg != NULL) {
        num_ifaces = cfg->bNumInterfaces;
    }

    ESP_LOGI(TAG, "USB device attached: addr=%u %04x:%04x '%s' (speed=%d, ifaces=%u)",
             (unsigned)dev_addr, (unsigned)s_dev_desc.idVendor, (unsigned)s_dev_desc.idProduct,
             s_product_str, (int)s_dev_speed, (unsigned)num_ifaces);

    publish_usb_ui(true, num_ifaces, 0);
    ui_screen_notify_event(UI_FEEDBACK_USB_ATTACH);
    ui_screen_toast("USB Attached", 1500);

    if (s_backend == USB_BACKEND_HID) {
        start_hid_backend_locked();
    } else if (s_backend == USB_BACKEND_USBIP && s_raw_cb != NULL) {
        usb_raw_dev_event_cb_t cb = s_raw_cb;
        xSemaphoreGive(s_mgr_mutex);
        cb(true);
        return;
    }
    xSemaphoreGive(s_mgr_mutex);
}

static void handle_device_gone(usb_device_handle_t gone_hdl)
{
    xSemaphoreTake(s_mgr_mutex, portMAX_DELAY);
    if (s_dev_hdl == NULL || s_dev_hdl != gone_hdl) {
        xSemaphoreGive(s_mgr_mutex);
        return;
    }

    ESP_LOGW(TAG, "USB device detached: %04x:%04x '%s'",
             (unsigned)s_dev_desc.idVendor, (unsigned)s_dev_desc.idProduct, s_product_str);

    if (s_backend == USB_BACKEND_HID) {
        stop_hid_backend_locked(true);
    } else if (s_backend == USB_BACKEND_USBIP) {
        usb_raw_dev_event_cb_t cb = s_raw_cb;
        if (cb != NULL) {
            xSemaphoreGive(s_mgr_mutex);
            cb(false);
            xSemaphoreTake(s_mgr_mutex, portMAX_DELAY);
        }
        /* Release any remaining raw interfaces */
        for (size_t i = 0; i < s_raw_iface_cnt; i++) {
            if (s_raw_ifaces[i].claimed) {
                (void)usb_host_interface_release(s_client_hdl, s_dev_hdl, s_raw_ifaces[i].iface_num);
                s_raw_ifaces[i].claimed = false;
            }
        }
        s_raw_iface_cnt = 0;
    }

    (void)usb_host_device_close(s_client_hdl, s_dev_hdl);
    s_dev_hdl = NULL;
    s_dev_addr = 0;
    s_product_str[0] = '\0';
    memset(&s_dev_desc, 0, sizeof(s_dev_desc));

    publish_usb_ui(false, 0, 0);
    ui_screen_notify_event(UI_FEEDBACK_USB_DETACH);
    ui_screen_toast("USB Detached", 1500);
    xSemaphoreGive(s_mgr_mutex);
}

typedef enum {
    USB_CLIENT_EV_NEW_DEV = 1,
    USB_CLIENT_EV_DEV_GONE,
    USB_CLIENT_EV_RECOVER_HID,
} usb_client_ev_type_t;

typedef struct {
    usb_client_ev_type_t type;
    uint8_t dev_addr;
    usb_device_handle_t gone_hdl;
} usb_client_ev_t;

static QueueHandle_t s_ev_queue = NULL;
static volatile bool s_hid_recovery_queued = false;

static void signal_hid_recovery(void)
{
    if (s_ev_queue == NULL || s_hid_recovery_queued) {
        return;
    }
    s_hid_recovery_queued = true;
    usb_client_ev_t ev = {
        .type = USB_CLIENT_EV_RECOVER_HID,
    };
    if (xQueueSend(s_ev_queue, &ev, 0) != pdTRUE) {
        s_hid_recovery_queued = false;
    }
}

static void client_event_cb(const usb_host_client_event_msg_t *event_msg, void *arg)
{
    (void)arg;
    if (s_ev_queue == NULL) return;
    usb_client_ev_t ev = {0};
    if (event_msg->event == USB_HOST_CLIENT_EVENT_NEW_DEV) {
        ev.type = USB_CLIENT_EV_NEW_DEV;
        ev.dev_addr = event_msg->new_dev.address;
        (void)xQueueSend(s_ev_queue, &ev, 0);
    } else if (event_msg->event == USB_HOST_CLIENT_EVENT_DEV_GONE) {
        ev.type = USB_CLIENT_EV_DEV_GONE;
        ev.gone_hdl = event_msg->dev_gone.dev_hdl;
        (void)xQueueSend(s_ev_queue, &ev, 0);
    }
}

static void usb_host_lib_task(void *arg)
{
    (void)arg;
    while (true) {
        uint32_t event_flags = 0;
        esp_err_t err = usb_host_lib_handle_events(portMAX_DELAY, &event_flags);
        if (err == ESP_OK) {
            if (event_flags & USB_HOST_LIB_EVENT_FLAGS_NO_CLIENTS) {
                (void)usb_host_device_free_all();
            }
        }
    }
}

static void usb_host_client_task(void *arg)
{
    (void)arg;
    /* Pure non-blocking USB Host event pump: NEVER block on control transfers or mutexes here! */
    while (true) {
        (void)usb_host_client_handle_events(s_client_hdl, portMAX_DELAY);
    }
}

static volatile uint8_t s_enum_seen_cnt = 0;
static volatile uint16_t s_enum_last_vid = 0;
static volatile uint16_t s_enum_last_pid = 0;

typedef struct {
    uint8_t dp;
    uint8_t dm;
    uint8_t conn;
    uint8_t ena;
    uint8_t lib_devs;
    uint8_t enum_cnt;
    uint16_t enum_vid;
    uint16_t enum_pid;
} usb_diag_snap_t;

static void usb_diag_ui_mutator(app_status_t *st, void *ctx)
{
    const usb_diag_snap_t *d = (const usb_diag_snap_t *)ctx;
    st->usb_diag_dp = d->dp;
    st->usb_diag_dm = d->dm;
    st->usb_diag_conn = d->conn;
    st->usb_diag_ena = d->ena;
    st->usb_lib_devs = d->lib_devs;
    st->usb_enum_cnt = d->enum_cnt;
    st->usb_enum_vid = d->enum_vid;
    st->usb_enum_pid = d->enum_pid;
}

#if CONFIG_USB_HOST_ENABLE_ENUM_FILTER_CALLBACK
static bool usb_enum_filter_cb(const usb_device_desc_t *dev_desc, uint8_t *bConfigurationValue)
{
    if (dev_desc != NULL) {
        s_enum_last_vid = dev_desc->idVendor;
        s_enum_last_pid = dev_desc->idProduct;
        s_enum_seen_cnt++;
        ESP_LOGI(TAG, "USB enum filter: %04x:%04x cls=0x%02x sub=0x%02x proto=0x%02x cfgs=%u",
                 (unsigned)dev_desc->idVendor, (unsigned)dev_desc->idProduct,
                 (unsigned)dev_desc->bDeviceClass, (unsigned)dev_desc->bDeviceSubClass,
                 (unsigned)dev_desc->bDeviceProtocol, (unsigned)dev_desc->bNumConfigurations);
    }
    if (bConfigurationValue != NULL) {
        *bConfigurationValue = 1;
    }
    return true;
}
#endif

static void poll_usb_bus_diag(usb_diag_snap_t *prev)
{
    /* Read-only snapshot of ESP32-S3 DWC2 HPRT register (never writes W1C bits) */
    const uint32_t hprt = USB0.hprt;
    usb_host_lib_info_t info = {0};
    (void)usb_host_lib_info(&info);

    usb_diag_snap_t cur = {
        .dp = (uint8_t)((hprt >> USB_PRTLNSTS_S) & 0x1U),
        .dm = (uint8_t)((hprt >> (USB_PRTLNSTS_S + 1U)) & 0x1U),
        .conn = (uint8_t)((hprt & USB_PRTCONNSTS) != 0U),
        .ena = (uint8_t)((hprt & USB_PRTENA) != 0U),
        .lib_devs = (uint8_t)(info.num_devices > 0 ? info.num_devices : 0),
        .enum_cnt = s_enum_seen_cnt,
        .enum_vid = s_enum_last_vid,
        .enum_pid = s_enum_last_pid,
    };

    if (memcmp(prev, &cur, sizeof(cur)) != 0) {
        *prev = cur;
        ui_screen_update(usb_diag_ui_mutator, &cur);
    }
}

static uint32_t recover_hid_slots(void)
{
    uint32_t next_wait_ms = 500U;
    if (s_mgr_mutex == NULL) {
        return next_wait_ms;
    }

    xSemaphoreTake(s_mgr_mutex, portMAX_DELAY);
    if (s_backend != USB_BACKEND_HID || s_dev_hdl == NULL) {
        xSemaphoreGive(s_mgr_mutex);
        return next_wait_ms;
    }

    const int64_t now_ms = esp_timer_get_time() / 1000LL;
    for (int i = 0; i < USB_HOST_MAX_HID_IFACES; i++) {
        hid_iface_slot_t *slot = &s_hid_slots[i];
        if (!slot->active || slot->in_xfer == NULL || slot->xfer_in_flight) {
            continue;
        }
        if (slot->next_retry_ms > now_ms) {
            uint32_t rem = (uint32_t)(slot->next_retry_ms - now_ms);
            if (rem < 10U) {
                rem = 10U;
            }
            if (rem < next_wait_ms) {
                next_wait_ms = rem;
            }
            continue;
        }

        const uint8_t ep_addr = slot->ep_in_addr;
        const uint8_t iface_num = slot->info.iface_num;
        const bool was_stalled = slot->was_stalled;
        const uint8_t err_cnt = slot->consecutive_errors;

        /* On STALL, clear the device-side endpoint halt over EP0 (without holding s_mgr_mutex) */
        if (was_stalled) {
            xSemaphoreGive(s_mgr_mutex);
            usb_setup_packet_t clr_halt = {
                .bmRequestType = USB_BM_REQUEST_TYPE_DIR_OUT |
                                 USB_BM_REQUEST_TYPE_TYPE_STANDARD |
                                 USB_BM_REQUEST_TYPE_RECIP_ENDPOINT,
                .bRequest = USB_B_REQUEST_CLEAR_FEATURE,
                .wValue = 0x0000U, /* ENDPOINT_HALT */
                .wIndex = ep_addr,
                .wLength = 0,
            };
            esp_err_t herr = do_sync_control(&clr_halt, NULL, 0, NULL);
            ESP_LOGW(TAG, "HID IF%u EP 0x%02x CLEAR_FEATURE(ENDPOINT_HALT) -> %s",
                     (unsigned)iface_num, (unsigned)ep_addr, esp_err_to_name(herr));
            xSemaphoreTake(s_mgr_mutex, portMAX_DELAY);

            /* Re-validate slot state after releasing mutex */
            if (!slot->active || s_backend != USB_BACKEND_HID ||
                s_dev_hdl == NULL || slot->in_xfer == NULL || slot->xfer_in_flight) {
                continue;
            }
        }

        /* Clear the DWC2 HCD halted pipe state before re-submitting the Interrupt IN URB */
        (void)usb_host_endpoint_halt(s_dev_hdl, ep_addr);
        (void)usb_host_endpoint_flush(s_dev_hdl, ep_addr);
        esp_err_t cerr = usb_host_endpoint_clear(s_dev_hdl, ep_addr);

        slot->needs_recovery = false;
        slot->was_stalled = false;
        slot->xfer_in_flight = true;

        esp_err_t serr = usb_host_transfer_submit(slot->in_xfer);
        if (serr != ESP_OK) {
            slot->xfer_in_flight = false;
            if (slot->consecutive_errors < 20U) {
                slot->consecutive_errors++;
            }
            const int64_t backoff = hid_recovery_backoff_ms(slot->consecutive_errors);
            slot->next_retry_ms = (esp_timer_get_time() / 1000LL) + backoff;
            slot->needs_recovery = true;
            if ((uint32_t)backoff < next_wait_ms) {
                next_wait_ms = (uint32_t)backoff;
            }
            ESP_LOGW(TAG, "HID recovery resubmit failed (iface %u ep 0x%02x, clear=%s): %s",
                     (unsigned)iface_num, (unsigned)ep_addr,
                     esp_err_to_name(cerr), esp_err_to_name(serr));
        } else {
            ESP_LOGI(TAG, "HID endpoint recovered (iface %u ep 0x%02x, clear=%s, err#%u)",
                     (unsigned)iface_num, (unsigned)ep_addr,
                     esp_err_to_name(cerr), (unsigned)err_cnt);
        }
    }

    xSemaphoreGive(s_mgr_mutex);
    return next_wait_ms;
}

static void usb_worker_task(void *arg)
{
    (void)arg;
    usb_client_ev_t ev;
    usb_diag_snap_t prev_diag;
    memset(&prev_diag, 0xFF, sizeof(prev_diag));
    uint32_t wait_ms = 500U;
    int64_t last_diag_ms = 0;

    while (true) {
        if (xQueueReceive(s_ev_queue, &ev, pdMS_TO_TICKS(wait_ms)) == pdTRUE) {
            if (ev.type == USB_CLIENT_EV_NEW_DEV) {
                handle_device_attached(ev.dev_addr);
            } else if (ev.type == USB_CLIENT_EV_DEV_GONE) {
                handle_device_gone(ev.gone_hdl);
            }
        }
        s_hid_recovery_queued = false;
        wait_ms = recover_hid_slots();

        const int64_t now_ms = esp_timer_get_time() / 1000LL;
        if (last_diag_ms == 0 || (now_ms - last_diag_ms) >= 500LL) {
            poll_usb_bus_diag(&prev_diag);
            last_diag_ms = now_ms;
        }
    }
}

esp_err_t usb_host_mgr_start(usb_backend_mode_t initial_backend)
{
    s_mgr_mutex = xSemaphoreCreateMutex();
    s_ctrl_lock = xSemaphoreCreateMutex();
    s_ev_queue = xQueueCreate(12, sizeof(usb_client_ev_t));
    ESP_RETURN_ON_FALSE(s_mgr_mutex && s_ctrl_lock && s_ev_queue,
                        ESP_ERR_NO_MEM, TAG, "sem/queue alloc failed");

    s_backend = initial_backend;

    const usb_host_config_t host_cfg = {
        .skip_phy_setup = false,
        .intr_flags = ESP_INTR_FLAG_LEVEL1,
#if CONFIG_USB_HOST_ENABLE_ENUM_FILTER_CALLBACK
        .enum_filter_cb = usb_enum_filter_cb,
#endif
    };
    ESP_RETURN_ON_ERROR(usb_host_install(&host_cfg), TAG, "usb_host_install failed");

    const usb_host_client_config_t client_cfg = {
        .is_synchronous = false,
        .max_num_event_msg = 8,
        .async = {
            .client_event_callback = client_event_cb,
            .callback_arg = NULL,
        },
    };
    ESP_RETURN_ON_ERROR(usb_host_client_register(&client_cfg, &s_client_hdl),
                        TAG, "usb_host_client_register failed");

    BaseType_t ok1 = xTaskCreatePinnedToCore(usb_host_lib_task, "usb_lib", 4096, NULL, 10, NULL, 0);
    BaseType_t ok2 = xTaskCreatePinnedToCore(usb_host_client_task, "usb_cli", 4096, NULL, 9, NULL, 0);
    BaseType_t ok3 = xTaskCreatePinnedToCore(usb_worker_task, "usb_wrk", 5120, NULL, 8, NULL, 1);
    ESP_RETURN_ON_FALSE(ok1 == pdPASS && ok2 == pdPASS && ok3 == pdPASS,
                        ESP_ERR_NO_MEM, TAG, "create usb tasks failed");

    ESP_LOGI(TAG, "USB Host started (Hub support=%d, ctrl max=%d, backend=%d)",
             (int)CONFIG_USB_HOST_HUBS_SUPPORTED,
             (int)CONFIG_USB_HOST_CONTROL_TRANSFER_MAX_SIZE,
             (int)initial_backend);
    return ESP_OK;
}

void usb_host_mgr_set_hid_callbacks(const usb_hid_callbacks_t *cbs)
{
    if (s_mgr_mutex != NULL) {
        xSemaphoreTake(s_mgr_mutex, portMAX_DELAY);
    }
    if (cbs != NULL) {
        s_hid_cbs = *cbs;
    } else {
        memset(&s_hid_cbs, 0, sizeof(s_hid_cbs));
    }
    if (s_mgr_mutex != NULL) {
        xSemaphoreGive(s_mgr_mutex);
    }
}

void usb_host_mgr_set_raw_callback(usb_raw_dev_event_cb_t cb)
{
    if (s_mgr_mutex != NULL) {
        xSemaphoreTake(s_mgr_mutex, portMAX_DELAY);
    }
    s_raw_cb = cb;
    if (s_mgr_mutex != NULL) {
        xSemaphoreGive(s_mgr_mutex);
    }
}

esp_err_t usb_host_mgr_set_backend(usb_backend_mode_t backend)
{
    if (s_mgr_mutex == NULL) {
        s_backend = backend;
        return ESP_OK;
    }
    xSemaphoreTake(s_mgr_mutex, portMAX_DELAY);
    if (s_backend == backend) {
        xSemaphoreGive(s_mgr_mutex);
        return ESP_OK;
    }

    /* Tear down previous backend cleanly */
    if (s_backend == USB_BACKEND_HID) {
        stop_hid_backend_locked(true);
    } else if (s_backend == USB_BACKEND_USBIP) {
        for (size_t i = 0; i < s_raw_iface_cnt; i++) {
            if (s_dev_hdl != NULL && s_raw_ifaces[i].claimed) {
                (void)usb_host_interface_release(s_client_hdl, s_dev_hdl, s_raw_ifaces[i].iface_num);
                s_raw_ifaces[i].claimed = false;
            }
        }
        s_raw_iface_cnt = 0;
    }

    s_backend = backend;

    /* Activate new backend on currently attached device (if any) */
    if (s_dev_hdl != NULL) {
        if (backend == USB_BACKEND_HID) {
            start_hid_backend_locked();
        } else if (backend == USB_BACKEND_USBIP && s_raw_cb != NULL) {
            usb_raw_dev_event_cb_t cb = s_raw_cb;
            xSemaphoreGive(s_mgr_mutex);
            cb(true);
            return ESP_OK;
        }
    }
    xSemaphoreGive(s_mgr_mutex);
    return ESP_OK;
}

void usb_host_mgr_hid_replay_attached(void (*cb)(const usb_hid_iface_info_t *info, void *ctx),
                                      void *ctx)
{
    if (cb == NULL || s_mgr_mutex == NULL) return;
    xSemaphoreTake(s_mgr_mutex, portMAX_DELAY);
    for (int i = 0; i < USB_HOST_MAX_HID_IFACES; i++) {
        if (s_hid_slots[i].active) {
            usb_hid_iface_info_t copy = s_hid_slots[i].info;
            xSemaphoreGive(s_mgr_mutex);
            cb(&copy, ctx);
            xSemaphoreTake(s_mgr_mutex, portMAX_DELAY);
        }
    }
    xSemaphoreGive(s_mgr_mutex);
}

static uint8_t uhid_rtype_to_usb_hid(uint8_t rtype)
{
    switch (rtype) {
    case UHID_RTYPE_INPUT:   return 0x01U;
    case UHID_RTYPE_OUTPUT:  return 0x02U;
    case UHID_RTYPE_FEATURE: return 0x03U;
    default:                 return 0x02U;
    }
}

esp_err_t usb_host_mgr_hid_set_report(uint8_t iface_num, uint8_t rtype, uint8_t report_id,
                                      const uint8_t *data, size_t len)
{
    if (s_dev_hdl == NULL || len > 512) {
        return ESP_ERR_INVALID_STATE;
    }
    usb_setup_packet_t setup = {
        .bmRequestType = USB_BM_REQUEST_TYPE_DIR_OUT | USB_BM_REQUEST_TYPE_TYPE_CLASS | USB_BM_REQUEST_TYPE_RECIP_INTERFACE,
        .bRequest = USB_HID_REQ_SET_REPORT,
        .wValue = (uint16_t)((uhid_rtype_to_usb_hid(rtype) << 8) | report_id),
        .wIndex = iface_num,
        .wLength = (uint16_t)len,
    };
    return do_sync_control(&setup, (uint8_t *)data, len, NULL);
}

esp_err_t usb_host_mgr_hid_get_report(uint8_t iface_num, uint8_t rtype, uint8_t report_id,
                                      uint8_t *out_buf, size_t max_len, size_t *out_len)
{
    if (s_dev_hdl == NULL || out_buf == NULL || max_len == 0) {
        return ESP_ERR_INVALID_STATE;
    }
    if (max_len > 512) {
        max_len = 512;
    }
    usb_setup_packet_t setup = {
        .bmRequestType = USB_BM_REQUEST_TYPE_DIR_IN | USB_BM_REQUEST_TYPE_TYPE_CLASS | USB_BM_REQUEST_TYPE_RECIP_INTERFACE,
        .bRequest = USB_HID_REQ_GET_REPORT,
        .wValue = (uint16_t)((uhid_rtype_to_usb_hid(rtype) << 8) | report_id),
        .wIndex = iface_num,
        .wLength = (uint16_t)max_len,
    };
    return do_sync_control(&setup, out_buf, max_len, out_len);
}

bool usb_host_mgr_has_device(void)
{
    return (s_dev_hdl != NULL);
}

bool usb_host_mgr_get_raw_dev_info(usbip_device_info_t *out_dev,
                                   usbip_iface_info_t *out_ifaces,
                                   size_t max_ifaces,
                                   size_t *out_iface_count)
{
    if (s_mgr_mutex == NULL) {
        return false;
    }
    xSemaphoreTake(s_mgr_mutex, portMAX_DELAY);
    if (s_dev_hdl == NULL) {
        xSemaphoreGive(s_mgr_mutex);
        return false;
    }

    const usb_config_desc_t *cfg = NULL;
    if (usb_host_get_active_config_descriptor(s_dev_hdl, &cfg) != ESP_OK || cfg == NULL) {
        xSemaphoreGive(s_mgr_mutex);
        return false;
    }

    if (out_dev != NULL) {
        memset(out_dev, 0, sizeof(*out_dev));
        strlcpy(out_dev->path, "/sys/devices/platform/esp32s3-otg/usb1/1-1", sizeof(out_dev->path));
        strlcpy(out_dev->busid, "1-1", sizeof(out_dev->busid));
        out_dev->busnum = 1;
        out_dev->devnum = s_dev_addr;
        out_dev->speed = (s_dev_speed == USB_SPEED_LOW) ? USBIP_SPEED_LOW : USBIP_SPEED_FULL;
        out_dev->idVendor = s_dev_desc.idVendor;
        out_dev->idProduct = s_dev_desc.idProduct;
        out_dev->bcdDevice = s_dev_desc.bcdDevice;
        out_dev->bDeviceClass = s_dev_desc.bDeviceClass;
        out_dev->bDeviceSubClass = s_dev_desc.bDeviceSubClass;
        out_dev->bDeviceProtocol = s_dev_desc.bDeviceProtocol;
        out_dev->bConfigurationValue = cfg->bConfigurationValue;
        out_dev->bNumConfigurations = s_dev_desc.bNumConfigurations;
        out_dev->bNumInterfaces = cfg->bNumInterfaces;
    }

    size_t cnt = 0;
    int offset = 0;
    const usb_standard_desc_t *cur = (const usb_standard_desc_t *)cfg;
    while ((cur = usb_parse_next_descriptor_of_type(cur, cfg->wTotalLength,
                                                    USB_B_DESCRIPTOR_TYPE_INTERFACE,
                                                    &offset)) != NULL) {
        const usb_intf_desc_t *intf = (const usb_intf_desc_t *)cur;
        if (intf->bAlternateSetting != 0) {
            continue;
        }
        if (out_ifaces != NULL && cnt < max_ifaces) {
            out_ifaces[cnt].bInterfaceClass = intf->bInterfaceClass;
            out_ifaces[cnt].bInterfaceSubClass = intf->bInterfaceSubClass;
            out_ifaces[cnt].bInterfaceProtocol = intf->bInterfaceProtocol;
            out_ifaces[cnt].padding = 0;
        }
        cnt++;
    }
    if (out_iface_count != NULL) {
        *out_iface_count = (cnt < max_ifaces) ? cnt : max_ifaces;
    }
    xSemaphoreGive(s_mgr_mutex);
    return true;
}

bool usb_host_mgr_raw_get_handles(usb_host_client_handle_t *out_client,
                                  usb_device_handle_t *out_dev,
                                  uint8_t *out_mps0)
{
    if (s_mgr_mutex == NULL) {
        return false;
    }
    xSemaphoreTake(s_mgr_mutex, portMAX_DELAY);
    bool ok = (s_dev_hdl != NULL && s_client_hdl != NULL);
    if (ok) {
        if (out_client) *out_client = s_client_hdl;
        if (out_dev) *out_dev = s_dev_hdl;
        if (out_mps0) *out_mps0 = s_dev_mps0;
    }
    xSemaphoreGive(s_mgr_mutex);
    return ok;
}

esp_err_t usb_host_mgr_raw_claim_all(void)
{
    if (s_mgr_mutex == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t ret = ESP_OK;
    xSemaphoreTake(s_mgr_mutex, portMAX_DELAY);
    if (s_dev_hdl == NULL) {
        xSemaphoreGive(s_mgr_mutex);
        return ESP_ERR_INVALID_STATE;
    }

    const usb_config_desc_t *cfg = NULL;
    ESP_GOTO_ON_ERROR(usb_host_get_active_config_descriptor(s_dev_hdl, &cfg), done, TAG, "no cfg");

    int offset = 0;
    const usb_standard_desc_t *cur = (const usb_standard_desc_t *)cfg;
    while ((cur = usb_parse_next_descriptor_of_type(cur, cfg->wTotalLength,
                                                    USB_B_DESCRIPTOR_TYPE_INTERFACE,
                                                    &offset)) != NULL) {
        const usb_intf_desc_t *intf = (const usb_intf_desc_t *)cur;
        if (intf->bAlternateSetting != 0) {
            continue;
        }
        bool already = false;
        for (size_t i = 0; i < s_raw_iface_cnt; i++) {
            if (s_raw_ifaces[i].iface_num == intf->bInterfaceNumber && s_raw_ifaces[i].claimed) {
                already = true;
                break;
            }
        }
        if (already || s_raw_iface_cnt >= USB_HOST_MAX_USBIP_IFACES) {
            continue;
        }
        esp_err_t err = usb_host_interface_claim(s_client_hdl, s_dev_hdl, intf->bInterfaceNumber, 0);
        if (err == ESP_OK) {
            s_raw_ifaces[s_raw_iface_cnt].iface_num = intf->bInterfaceNumber;
            s_raw_ifaces[s_raw_iface_cnt].alt_setting = 0;
            s_raw_ifaces[s_raw_iface_cnt].claimed = true;
            s_raw_iface_cnt++;
        } else {
            ESP_LOGW(TAG, "USB/IP claim iface %u failed: %s",
                     (unsigned)intf->bInterfaceNumber, esp_err_to_name(err));
        }
    }

done:
    xSemaphoreGive(s_mgr_mutex);
    return ret;
}

void usb_host_mgr_raw_release_all(void)
{
    if (s_mgr_mutex == NULL) {
        return;
    }
    xSemaphoreTake(s_mgr_mutex, portMAX_DELAY);
    for (size_t i = 0; i < s_raw_iface_cnt; i++) {
        if (s_dev_hdl != NULL && s_raw_ifaces[i].claimed) {
            (void)usb_host_interface_release(s_client_hdl, s_dev_hdl, s_raw_ifaces[i].iface_num);
        }
        s_raw_ifaces[i].claimed = false;
    }
    s_raw_iface_cnt = 0;
    xSemaphoreGive(s_mgr_mutex);
}

esp_err_t usb_host_mgr_raw_set_interface(uint8_t iface_num, uint8_t alt_setting)
{
    if (s_mgr_mutex == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_mgr_mutex, portMAX_DELAY);
    if (s_dev_hdl == NULL) {
        xSemaphoreGive(s_mgr_mutex);
        return ESP_ERR_INVALID_STATE;
    }

    int slot = -1;
    for (size_t i = 0; i < s_raw_iface_cnt; i++) {
        if (s_raw_ifaces[i].iface_num == iface_num) {
            slot = (int)i;
            if (s_raw_ifaces[i].claimed) {
                (void)usb_host_interface_release(s_client_hdl, s_dev_hdl, iface_num);
                s_raw_ifaces[i].claimed = false;
            }
            break;
        }
    }

    esp_err_t err = usb_host_interface_claim(s_client_hdl, s_dev_hdl, iface_num, alt_setting);
    if (err == ESP_OK) {
        if (slot < 0 && s_raw_iface_cnt < USB_HOST_MAX_USBIP_IFACES) {
            slot = (int)s_raw_iface_cnt++;
        }
        if (slot >= 0) {
            s_raw_ifaces[slot].iface_num = iface_num;
            s_raw_ifaces[slot].alt_setting = alt_setting;
            s_raw_ifaces[slot].claimed = true;
        }
    }
    xSemaphoreGive(s_mgr_mutex);
    return err;
}

bool usb_host_mgr_raw_find_ep_mps(uint8_t ep_addr, uint16_t *out_mps, uint8_t *out_iface)
{
    if (s_mgr_mutex == NULL) {
        return false;
    }
    xSemaphoreTake(s_mgr_mutex, portMAX_DELAY);
    if (s_dev_hdl == NULL) {
        xSemaphoreGive(s_mgr_mutex);
        return false;
    }
    const usb_config_desc_t *cfg = NULL;
    if (usb_host_get_active_config_descriptor(s_dev_hdl, &cfg) != ESP_OK || cfg == NULL) {
        xSemaphoreGive(s_mgr_mutex);
        return false;
    }

    int offset = 0;
    const usb_standard_desc_t *cur = (const usb_standard_desc_t *)cfg;
    uint8_t cur_iface = 0;
    uint8_t cur_alt = 0;
    while ((cur = usb_parse_next_descriptor(cur, cfg->wTotalLength, &offset)) != NULL) {
        if (cur->bDescriptorType == USB_B_DESCRIPTOR_TYPE_INTERFACE) {
            const usb_intf_desc_t *intf = (const usb_intf_desc_t *)cur;
            cur_iface = intf->bInterfaceNumber;
            cur_alt = intf->bAlternateSetting;
        } else if (cur->bDescriptorType == USB_B_DESCRIPTOR_TYPE_ENDPOINT) {
            const usb_ep_desc_t *ep = (const usb_ep_desc_t *)cur;
            if (ep->bEndpointAddress == ep_addr) {
                /* Prefer currently active alternate setting if claimed */
                bool alt_match = (cur_alt == 0);
                for (size_t i = 0; i < s_raw_iface_cnt; i++) {
                    if (s_raw_ifaces[i].iface_num == cur_iface && s_raw_ifaces[i].claimed) {
                        alt_match = (s_raw_ifaces[i].alt_setting == cur_alt);
                        break;
                    }
                }
                if (alt_match) {
                    if (out_mps) *out_mps = ep->wMaxPacketSize;
                    if (out_iface) *out_iface = cur_iface;
                    xSemaphoreGive(s_mgr_mutex);
                    return true;
                }
            }
        }
    }
    xSemaphoreGive(s_mgr_mutex);
    return false;
}

esp_err_t usb_host_mgr_raw_endpoint_clear(uint8_t ep_addr)
{
    if (s_mgr_mutex == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_mgr_mutex, portMAX_DELAY);
    if (s_dev_hdl == NULL) {
        xSemaphoreGive(s_mgr_mutex);
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t err = usb_host_endpoint_clear(s_dev_hdl, ep_addr);
    xSemaphoreGive(s_mgr_mutex);
    return err;
}

esp_err_t usb_host_mgr_raw_endpoint_reset(uint8_t ep_addr)
{
    if (s_mgr_mutex == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_mgr_mutex, portMAX_DELAY);
    if (s_dev_hdl == NULL) {
        xSemaphoreGive(s_mgr_mutex);
        return ESP_ERR_INVALID_STATE;
    }
    (void)usb_host_endpoint_halt(s_dev_hdl, ep_addr);
    (void)usb_host_endpoint_flush(s_dev_hdl, ep_addr);
    esp_err_t err = usb_host_endpoint_clear(s_dev_hdl, ep_addr);
    xSemaphoreGive(s_mgr_mutex);
    return err;
}

esp_err_t usb_host_mgr_raw_endpoint_clear_halt(uint8_t ep_addr)
{
    if (s_mgr_mutex == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_mgr_mutex, portMAX_DELAY);
    if (s_dev_hdl == NULL) {
        xSemaphoreGive(s_mgr_mutex);
        return ESP_ERR_INVALID_STATE;
    }
    (void)usb_host_endpoint_halt(s_dev_hdl, ep_addr);
    (void)usb_host_endpoint_flush(s_dev_hdl, ep_addr);
    (void)usb_host_endpoint_reset_data_toggle(s_dev_hdl, ep_addr);
    esp_err_t err = usb_host_endpoint_clear(s_dev_hdl, ep_addr);
    xSemaphoreGive(s_mgr_mutex);
    return err;
}
