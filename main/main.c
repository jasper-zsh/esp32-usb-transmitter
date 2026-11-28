#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "esp_attr.h"
#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"

#include "app_config.h"
#include "app_types.h"
#include "ble_hid.h"
#include "board.h"
#include "button_mgr.h"
#include "config_server.h"
#include "mdns_service.h"
#include "touch_hid_codec.h"
#include "uart_cli.h"
#include "ui_screen.h"
#include "usb_host_mgr.h"
#include "usbip_server.h"
#include "wifi_hid_bridge.h"
#include "wifi_mgr.h"

static const char *TAG = "app_main";

#define RTC_FORENSIC_MAGIC 0x55534254U
static RTC_NOINIT_ATTR uint32_t s_rtc_magic;
static RTC_NOINIT_ATTR uint32_t s_rtc_stage;
static RTC_NOINIT_ATTR uint32_t s_rtc_crash_cnt;

static const char *reset_reason_short(esp_reset_reason_t r)
{
    switch (r) {
    case ESP_RST_POWERON:  return "PWR";
    case ESP_RST_SW:       return "SW";
    case ESP_RST_PANIC:    return "PANIC";
    case ESP_RST_INT_WDT:  return "IWDT";
    case ESP_RST_TASK_WDT: return "TWDT";
    case ESP_RST_WDT:      return "WDT";
    case ESP_RST_BROWNOUT: return "BROWN";
    default:               return "RST";
    }
}

static volatile app_mode_t s_cur_mode = APP_MODE_BLE_HID;
static QueueHandle_t s_mode_req_queue = NULL;
static touch_ble_tracker_t s_ble_touch_tracker;
static uint16_t s_ble_abs_last_x = 0;
static uint16_t s_ble_abs_last_y = 0;
static bool s_ble_abs_pressed = false;
static int64_t s_last_mt_report_ms = 0;

/* ---------- UI Telemetry Mutators ---------- */

typedef struct {
    bool update_touch;
    bool touch_failed;
    uint8_t contacts;
    uint8_t reported_cnt;
    ui_touch_pt_t pts[APP_UI_MAX_TOUCH_PTS];
    int64_t now_ms;
    uint8_t iface_num;
    uint8_t raw_len;
    uint8_t raw_head[4];
    uint8_t fwd_delta;
    bool inc_tx;
} hid_telemetry_ctx_t;

static void hid_telemetry_mutator(app_status_t *st, void *ctx)
{
    const hid_telemetry_ctx_t *t = (const hid_telemetry_ctx_t *)ctx;

    if (t->inc_tx) {
        st->tx_packets++;
    }
    st->fwd_packets += t->fwd_delta;

    /* Record latest packet signature: prioritize touch interface once touch is working */
    if (t->update_touch || st->touch_decode_ok == 0) {
        st->last_hid_iface = t->iface_num;
        st->last_hid_len = t->raw_len;
        memcpy(st->last_hid_head, t->raw_head, sizeof(st->last_hid_head));
    }

    if (t->touch_failed) {
        st->touch_decode_fail++;
    }

    /* Non-touch interfaces (e.g. sibling mouse/vendor iface) must NEVER clobber touch state */
    if (t->update_touch) {
        st->touch_decode_ok++;
        st->touch_reported_cnt = t->reported_cnt;
        if (t->contacts > 0) {
            if (st->touch_contacts == 0 &&
                (st->touch_last_active_ms == 0 || (t->now_ms - st->touch_last_active_ms) > 1500)) {
                st->touch_peak_contacts = t->contacts;
            } else if (t->contacts > st->touch_peak_contacts) {
                st->touch_peak_contacts = t->contacts;
            }
            st->touch_contacts = t->contacts;
            st->touch_pts_count = t->contacts;
            memcpy(st->touch_pts, t->pts, (size_t)t->contacts * sizeof(ui_touch_pt_t));
            st->touch_x = t->pts[0].x;
            st->touch_y = t->pts[0].y;
            st->touch_last_active_ms = t->now_ms;
        } else {
            /* Keep touch_pts / touch_x / touch_y / touch_peak_contacts for post-lift display */
            st->touch_contacts = 0;
        }
    }
}

static void mode_ui_mutator(app_status_t *st, void *ctx)
{
    st->mode = *(const app_mode_t *)ctx;
    st->tx_packets = 0;
    st->fwd_packets = 0;
    st->rx_packets = 0;
    st->usbip_urb_errors = 0;
    st->usbip_ep_recoveries = 0;
    st->hid_rate_hz = 0;
    st->touch_contacts = 0;
    st->touch_reported_cnt = 0;
    st->touch_peak_contacts = 0;
    st->touch_pts_count = 0;
    st->touch_decode_ok = 0;
    st->touch_decode_fail = 0;
    st->last_hid_len = 0;
    st->bridge_client_connected = false;
    st->bridge_client_ip[0] = '\0';
}

/* ---------- USB Host HID Callbacks (shared by WIFI_HID and BLE_HID) ---------- */

static void on_usb_hid_attach(const usb_hid_iface_info_t *info)
{
    if (s_cur_mode == APP_MODE_WIFI_HID) {
        wifi_hid_bridge_on_attach(info);
    }
}

static void on_usb_hid_detach(uint8_t iface_num)
{
    if (s_cur_mode == APP_MODE_WIFI_HID) {
        wifi_hid_bridge_on_detach(iface_num);
    } else if (s_cur_mode == APP_MODE_BLE_HID) {
        uint8_t rel_frame[BLE_HID_TOUCH_FRAME_LEN];
        if (touch_hid_encode_ble_release_all(&s_ble_touch_tracker, rel_frame) > 0) {
            (void)ble_hid_send_touch(rel_frame);
        }
        if (s_ble_abs_pressed) {
            uint8_t abs_rel[BLE_HID_ABS_MOUSE_FRAME_LEN] = {
                0,
                (uint8_t)(s_ble_abs_last_x & 0xFFU),
                (uint8_t)((s_ble_abs_last_x >> 8) & 0xFFU),
                (uint8_t)(s_ble_abs_last_y & 0xFFU),
                (uint8_t)((s_ble_abs_last_y >> 8) & 0xFFU),
                0
            };
            (void)ble_hid_send_abs_mouse(abs_rel);
            s_ble_abs_pressed = false;
        }
    }
    s_last_mt_report_ms = 0;
}

static uint8_t ble_forward_touch_frame(const touch_frame_t *tf,
                                       const uint8_t *prebaked_abs_frame)
{
    uint8_t fwd = 0;
    const bool wants_mt = ble_hid_host_wants_multitouch();

    if (wants_mt) {
        uint8_t ble_frames[2][BLE_HID_TOUCH_FRAME_LEN];
        size_t n = touch_hid_encode_ble_frames(&s_ble_touch_tracker, tf, ble_frames);
        for (size_t k = 0; k < n; k++) {
            if (ble_hid_send_touch(ble_frames[k]) == ESP_OK) {
                fwd++;
            }
        }
        if (fwd > 0) {
            return fwd;
        }
    }

    uint8_t abs_frame[BLE_HID_ABS_MOUSE_FRAME_LEN];
    if (prebaked_abs_frame != NULL) {
        memcpy(abs_frame, prebaked_abs_frame, sizeof(abs_frame));
        s_ble_abs_last_x = (uint16_t)abs_frame[1] | ((uint16_t)abs_frame[2] << 8);
        s_ble_abs_last_y = (uint16_t)abs_frame[3] | ((uint16_t)abs_frame[4] << 8);
    } else {
        touch_primary_to_ble_abs_mouse(tf, &s_ble_abs_last_x, &s_ble_abs_last_y, abs_frame);
    }
    s_ble_abs_pressed = (abs_frame[0] & 0x01U) != 0U;

    if (ble_hid_send_abs_mouse(abs_frame) == ESP_OK) {
        return 1;
    }

    /* Fallback if a host subscribed only to TouchScreen without reading 0x0A/writing 0x21 */
    if (!wants_mt) {
        uint8_t ble_frames[2][BLE_HID_TOUCH_FRAME_LEN];
        size_t n = touch_hid_encode_ble_frames(&s_ble_touch_tracker, tf, ble_frames);
        for (size_t k = 0; k < n; k++) {
            if (ble_hid_send_touch(ble_frames[k]) == ESP_OK) {
                fwd++;
            }
        }
    }
    return fwd;
}

static void on_usb_hid_report(uint8_t iface_num, const hid_iface_meta_t *meta,
                              const uint8_t *data, size_t len)
{
    hid_telemetry_ctx_t telem;
    memset(&telem, 0, sizeof(telem));
    telem.inc_tx = true;
    telem.iface_num = iface_num;
    telem.raw_len = (len > 255U) ? 255U : (uint8_t)len;
    if (data != NULL && len > 0) {
        const size_t ncopy = (len < sizeof(telem.raw_head)) ? len : sizeof(telem.raw_head);
        memcpy(telem.raw_head, data, ncopy);
    }

    const int64_t now_ms = esp_timer_get_time() / 1000LL;

    if (meta->kind == HID_IFACE_KIND_TOUCHSCREEN) {
        touch_frame_t tf;
        if (touch_hid_decode_report(meta, data, len, &tf)) {
            s_last_mt_report_ms = now_ms;
            telem.update_touch = true;
            telem.reported_cnt = tf.reported_contact_cnt;
            telem.now_ms = now_ms;

            uint8_t active_cnt = 0;
            for (uint8_t i = 0; i < tf.count && active_cnt < APP_UI_MAX_TOUCH_PTS; i++) {
                if (tf.contacts[i].tip_switch) {
                    telem.pts[active_cnt].id = tf.contacts[i].contact_id;
                    telem.pts[active_cnt].x = tf.contacts[i].x;
                    telem.pts[active_cnt].y = tf.contacts[i].y;
                    active_cnt++;
                }
            }
            telem.contacts = active_cnt;

            if (s_cur_mode == APP_MODE_BLE_HID) {
                telem.fwd_delta += ble_forward_touch_frame(&tf, NULL);
            }
        } else {
            telem.touch_failed = true;
        }
    } else if (meta->kind == HID_IFACE_KIND_MOUSE && meta->mouse_is_absolute) {
        /*
         * Sibling Absolute Mouse interface (e.g. wch.cn 27c0:0859 IF2, Report ID 0x07):
         * Drive the right-side touch canvas and BLE Absolute Mouse whenever native
         * Multi-Touch (IF0) is not actively streaming.
         */
        const bool mt_active = (s_last_mt_report_ms > 0) && ((now_ms - s_last_mt_report_ms) < 300);
        uint8_t abs_frame[BLE_HID_ABS_MOUSE_FRAME_LEN];
        touch_frame_t tf;
        if (!mt_active && hid_abs_mouse_decode_report(meta, data, len, abs_frame, &tf)) {
            telem.update_touch = true;
            telem.reported_cnt = tf.reported_contact_cnt;
            telem.now_ms = now_ms;
            if (tf.count > 0 && tf.contacts[0].tip_switch) {
                telem.contacts = 1;
                telem.pts[0].id = tf.contacts[0].contact_id;
                telem.pts[0].x = tf.contacts[0].x;
                telem.pts[0].y = tf.contacts[0].y;
            } else {
                telem.contacts = 0;
            }

            if (s_cur_mode == APP_MODE_BLE_HID) {
                telem.fwd_delta += ble_forward_touch_frame(&tf, abs_frame);
            }
        }
    } else if (s_cur_mode == APP_MODE_BLE_HID) {
        if (meta->kind == HID_IFACE_KIND_MOUSE) {
            uint8_t mframe[BLE_HID_MOUSE_FRAME_LEN];
            if (hid_mouse_to_ble_frame(meta, data, len, mframe) &&
                ble_hid_send_mouse(mframe) == ESP_OK) {
                telem.fwd_delta++;
            }
        } else if (meta->kind == HID_IFACE_KIND_KEYBOARD) {
            uint8_t kframe[BLE_HID_KBD_FRAME_LEN];
            if (hid_kbd_to_ble_frame(meta, data, len, kframe) &&
                ble_hid_send_keyboard(kframe) == ESP_OK) {
                telem.fwd_delta++;
            }
        }
    }

    if (s_cur_mode == APP_MODE_WIFI_HID) {
        if (wifi_hid_bridge_has_client()) {
            telem.fwd_delta++;
        }
        wifi_hid_bridge_on_report(iface_num, data, len);
    }

    ui_screen_update(hid_telemetry_mutator, &telem);
}

/* ---------- Mode Switching & Control Operations ---------- */

static void request_mode_switch(app_mode_t new_mode)
{
    if (new_mode >= APP_MODE_COUNT || s_mode_req_queue == NULL) {
        return;
    }
    (void)xQueueSend(s_mode_req_queue, &new_mode, 0);
}

static void request_wifi_rescan(void)
{
    if (app_mode_is_wifi(s_cur_mode)) {
        wifi_mgr_request_rescan();
    }
}

static void request_wifi_prov_toggle(void)
{
    if (app_mode_is_wifi(s_cur_mode)) {
        wifi_mgr_toggle_provisioning();
    }
}

static void request_ble_clear_bonds(void)
{
    if (s_cur_mode == APP_MODE_BLE_HID) {
        ble_hid_clear_bonds();
    }
}

static void on_button_event(button_event_t ev, void *ctx)
{
    (void)ctx;
    if (ev == BUTTON_EVENT_SHORT_PRESS) {
        app_mode_t next = (app_mode_t)((s_cur_mode + 1) % APP_MODE_COUNT);
        request_mode_switch(next);
    } else if (ev == BUTTON_EVENT_HOLD_PENDING) {
        ui_screen_notify_button_hold(true);
    } else if (ev == BUTTON_EVENT_HOLD_CANCELED) {
        ui_screen_notify_button_hold(false);
    } else if (ev == BUTTON_EVENT_LONG_PRESS) {
        ui_screen_notify_button_hold(false);
        if (s_cur_mode == APP_MODE_BLE_HID) {
            ui_screen_notify_event(UI_FEEDBACK_BLE_CLEAR_BONDS);
            request_ble_clear_bonds();
        } else {
            /* Provisioning feedback is emitted by wifi_mgr on actual transition or refusal */
            request_wifi_prov_toggle();
        }
    }
}

static bool wifi_link_is_busy(void)
{
    if (s_cur_mode == APP_MODE_WIFI_USBIP) {
        return usbip_server_has_client();
    }
    if (s_cur_mode == APP_MODE_WIFI_HID) {
        return wifi_hid_bridge_has_client();
    }
    return false;
}

static const app_control_ops_t s_ctrl_ops = {
    .request_mode_switch = request_mode_switch,
    .request_wifi_rescan = request_wifi_rescan,
    .request_wifi_prov_toggle = request_wifi_prov_toggle,
    .request_ble_clear_bonds = request_ble_clear_bonds,
};

static void on_wifi_got_ip(const char *ip_str)
{
    (void)ip_str;
    (void)config_server_start(&s_ctrl_ops);
    ESP_ERROR_CHECK_WITHOUT_ABORT(mdns_service_start());
    mdns_service_set_paused(false);
    mdns_service_sync_status();
}

static void on_wifi_prov_state(bool active)
{
    if (active) {
        mdns_service_set_paused(true);
        (void)config_server_start(&s_ctrl_ops);
    }
}

static void on_wifi_disconnected(void)
{
    if (s_cur_mode == APP_MODE_WIFI_USBIP) {
        usbip_server_on_wifi_disconnected();
    }
}

static void apply_mode_switch(app_mode_t target)
{
    if (target == s_cur_mode) {
        return;
    }

    ESP_LOGI(TAG, "Mode switch requested: %s -> %s",
             app_mode_name(s_cur_mode), app_mode_name(target));
    ESP_ERROR_CHECK_WITHOUT_ABORT(app_config_set_mode(target));

    /* Crossing between Wi-Fi and BLE uses a clean <1s restart so only one radio stack runs at a time */
    if (app_mode_is_wifi(s_cur_mode) != app_mode_is_wifi(target)) {
        if (app_mode_is_wifi(s_cur_mode)) {
            mdns_service_stop();
            wifi_mgr_stop_provisioning_sync();
        }
        ui_screen_show_switching(target);
        vTaskDelay(pdMS_TO_TICKS(250));
        esp_restart();
        return;
    }

    /* Hot-switch between WIFI_USBIP and WIFI_HID without dropping Wi-Fi or rebooting */
    if (s_cur_mode == APP_MODE_WIFI_USBIP) {
        usbip_server_stop();
    } else if (s_cur_mode == APP_MODE_WIFI_HID) {
        wifi_hid_bridge_stop();
    }

    s_cur_mode = target;
    ui_screen_update(mode_ui_mutator, &target);

    if (target == APP_MODE_WIFI_USBIP) {
        (void)usb_host_mgr_set_backend(USB_BACKEND_USBIP);
        ESP_ERROR_CHECK_WITHOUT_ABORT(usbip_server_start());
        mdns_service_sync_status();
        ui_screen_notify_event(UI_FEEDBACK_MODE_HOT_SWITCH);
        ui_screen_toast("Mode: WiFi USB/IP", 1800);
    } else if (target == APP_MODE_WIFI_HID) {
        ESP_ERROR_CHECK_WITHOUT_ABORT(wifi_hid_bridge_start());
        (void)usb_host_mgr_set_backend(USB_BACKEND_HID);
        mdns_service_sync_status();
        ui_screen_notify_event(UI_FEEDBACK_MODE_HOT_SWITCH);
        ui_screen_toast("Mode: WiFi HID", 1800);
    }
}

static void halt_with_boot_error(const char *step, esp_err_t err)
{
    size_t free_int = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    ESP_LOGE(TAG, "Boot step '%s' failed: %s (0x%x), free_int=%u B",
             step, esp_err_to_name(err), (unsigned)err, (unsigned)free_int);
    ui_screen_show_boot_error(step, err, free_int);
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

#define BOOT_CHECK(step_name, expr) do { \
    esp_err_t __err = (expr); \
    if (__err != ESP_OK) { \
        halt_with_boot_error((step_name), __err); \
    } \
} while (0)

void app_main(void)
{
    const esp_reset_reason_t rst = esp_reset_reason();
    uint32_t prev_stage = 0;
    bool abnormal_reset = false;
    if (rst == ESP_RST_POWERON || s_rtc_magic != RTC_FORENSIC_MAGIC) {
        s_rtc_magic = RTC_FORENSIC_MAGIC;
        s_rtc_stage = 0;
        s_rtc_crash_cnt = 0;
    } else {
        prev_stage = s_rtc_stage;
        if (rst == ESP_RST_PANIC || rst == ESP_RST_INT_WDT ||
            rst == ESP_RST_TASK_WDT || rst == ESP_RST_WDT ||
            rst == ESP_RST_BROWNOUT) {
            s_rtc_crash_cnt++;
            abnormal_reset = true;
        }
    }

    ESP_LOGI(TAG, "Booting %s Multi-Mode USB Transmitter (rst=%s prev_stg=%lu int=%uKB psram=%uKB)",
             BOARD_NAME,
             reset_reason_short(rst), (unsigned long)prev_stage,
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024U),
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024U));

    /* 1. Pure on-chip NVS configuration (no TF card) */
    s_rtc_stage = 1;
    esp_err_t cfg_err = app_config_init();
    s_cur_mode = (cfg_err == ESP_OK) ? app_config_get_mode() : APP_MODE_BLE_HID;

    /* 2. Onboard 1.14" ST7789 status display early so any subsequent boot error is visible on LCD */
    s_rtc_stage = 2;
    ESP_ERROR_CHECK(ui_screen_init(s_cur_mode));
    if (cfg_err != ESP_OK) {
        halt_with_boot_error("nvs_cfg", cfg_err);
    }
    if (abnormal_reset) {
        char rst_msg[32];
        snprintf(rst_msg, sizeof(rst_msg), "RST:%s S:%lu #%lu",
                 reset_reason_short(rst),
                 (unsigned long)prev_stage,
                 (unsigned long)s_rtc_crash_cnt);
        ui_screen_toast(rst_msg, 6000);
    }

    s_mode_req_queue = xQueueCreate(4, sizeof(app_mode_t));
    BOOT_CHECK("mode_queue", s_mode_req_queue != NULL ? ESP_OK : ESP_ERR_NO_MEM);

    /* 3. BOOT button (GPIO0) & UART0 CLI (H3 header) */
    s_rtc_stage = 3;
    BOOT_CHECK("button_mgr", button_mgr_init(on_button_event, NULL));
    s_rtc_stage = 4;
    BOOT_CHECK("uart_cli", uart_cli_start(&s_ctrl_ops));

    /* 4. Start ONLY the selected radio stack (Wi-Fi OR NimBLE, never both simultaneously) */
    s_rtc_stage = 5;
    if (app_mode_is_wifi(s_cur_mode)) {
        wifi_mgr_set_disconnect_cb(on_wifi_disconnected);
        BOOT_CHECK("wifi_mgr", wifi_mgr_start(wifi_link_is_busy, on_wifi_got_ip, on_wifi_prov_state));
        if (s_cur_mode == APP_MODE_WIFI_USBIP) {
            BOOT_CHECK("usbip_srv", usbip_server_start());
        } else {
            BOOT_CHECK("wifi_hid", wifi_hid_bridge_start());
        }
    } else {
        BOOT_CHECK("ble_hid", ble_hid_start());
    }

    /* 5. Start unified ESP-IDF USB Host (Hub + 1024B control transfer enabled) */
    s_rtc_stage = 6;
    const usb_hid_callbacks_t hid_cbs = {
        .on_hid_attach = on_usb_hid_attach,
        .on_hid_detach = on_usb_hid_detach,
        .on_hid_report = on_usb_hid_report,
    };
    usb_host_mgr_set_hid_callbacks(&hid_cbs);
    usb_host_mgr_set_raw_callback(usbip_server_on_usb_event);

#if CONFIG_ESP_CONSOLE_USB_SERIAL_JTAG
    ESP_LOGW(TAG, "USB Host init skipped because USB-Serial/JTAG console is enabled (bring-up mode)");
#else
    const usb_backend_mode_t init_backend =
        (s_cur_mode == APP_MODE_WIFI_USBIP) ? USB_BACKEND_USBIP : USB_BACKEND_HID;
    BOOT_CHECK("usb_host", usb_host_mgr_start(init_backend));
#endif
    s_rtc_stage = 7;

    ESP_LOGI(TAG, "System ready in mode: %s (free int=%uKB psram=%uKB)",
             app_mode_name(s_cur_mode),
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024U),
             (unsigned)(heap_caps_get_free_size(MALLOC_CAP_SPIRAM) / 1024U));

    /* Main loop: process mode switch requests cleanly from main task context */
    while (true) {
        app_mode_t target;
        if (xQueueReceive(s_mode_req_queue, &target, portMAX_DELAY) == pdTRUE) {
            apply_mode_switch(target);
        }
    }
}
