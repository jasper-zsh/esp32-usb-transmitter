#include "ui_screen.h"
#include "board_geek.h"
#include "display.h"
#include "fonts.h"
#include "touch_hid_codec.h"

#include <stdio.h>
#include <string.h>

#ifndef HOST_UI_PREVIEW
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"

static const char *TAG = "ui_screen";

static SemaphoreHandle_t s_status_mutex = NULL;
static app_status_t s_status;
static volatile bool s_dirty = true;
static volatile bool s_ui_paused = false;
#endif

#define TOUCH_HOLD_MS 2500LL

static void trunc_copy(char *dst, size_t dst_sz, const char *src, size_t max_chars)
{
    if (dst_sz == 0) {
        return;
    }
    if (src == NULL) {
        dst[0] = '\0';
        return;
    }
    size_t limit = max_chars;
    if (limit >= dst_sz) {
        limit = dst_sz - 1;
    }
    size_t len = strlen(src);
    if (len <= limit) {
        memcpy(dst, src, len + 1);
    } else if (limit >= 3) {
        memcpy(dst, src, limit - 2);
        dst[limit - 2] = '.';
        dst[limit - 1] = '.';
        dst[limit] = '\0';
    } else {
        memcpy(dst, src, limit);
        dst[limit] = '\0';
    }
}

static void format_compact_count(char *dst, size_t dst_sz, uint32_t val)
{
    if (val >= 1000000UL) {
        snprintf(dst, dst_sz, "%lu.%luM",
                 (unsigned long)(val / 1000000UL),
                 (unsigned long)((val % 1000000UL) / 100000UL));
    } else if (val >= 100000UL) {
        snprintf(dst, dst_sz, "%luK", (unsigned long)(val / 1000UL));
    } else {
        snprintf(dst, dst_sz, "%lu", (unsigned long)val);
    }
}

static uint16_t finger_color(uint8_t idx)
{
    static const uint8_t palette[10][3] = {
        {  52, 211, 153 }, /* 0: emerald */
        {  56, 189, 248 }, /* 1: cyan */
        { 251, 191,  36 }, /* 2: amber */
        { 251, 113, 133 }, /* 3: rose */
        { 192, 132, 252 }, /* 4: violet */
        { 250, 204,  21 }, /* 5: yellow */
        {  96, 165, 250 }, /* 6: blue */
        { 251, 146,  60 }, /* 7: orange */
        { 163, 230,  53 }, /* 8: lime */
        { 244, 114, 182 }, /* 9: pink */
    };
    const uint8_t *rgb = palette[idx % 10U];
    return display_rgb565(rgb[0], rgb[1], rgb[2]);
}

static void draw_touch_dot(int cx, int cy, uint16_t color, bool live)
{
    if (live) {
        display_fill_rect(cx - 1, cy - 2, 3, 5, color);
        display_fill_rect(cx - 2, cy - 1, 5, 3, color);
        display_fill_rect(cx, cy, 1, 1, DISPLAY_COLOR_WHITE);
    } else {
        /* Faded hollow 5x5 ghost marker during post-lift hold */
        display_draw_rect(cx - 2, cy - 2, 5, 5, color);
        display_fill_rect(cx, cy, 1, 1, color);
    }
}

void ui_render_frame_ex(const app_status_t *st, int64_t now_ms, uint32_t free_int_kb)
{
    const uint16_t bg_main   = display_rgb565(11, 17, 30);
    const uint16_t bg_header = display_rgb565(19, 32, 54);
    const uint16_t bg_card   = display_rgb565(15, 24, 42);
    const uint16_t border    = display_rgb565(39, 62, 89);
    const uint16_t grid      = display_rgb565(28, 45, 68);
    const uint16_t cyan      = display_rgb565(56, 189, 248);
    const uint16_t emerald   = display_rgb565(52, 211, 153);
    const uint16_t indigo    = display_rgb565(129, 140, 248);
    const uint16_t amber     = display_rgb565(251, 191, 36);
    const uint16_t rose      = display_rgb565(251, 113, 133);
    const uint16_t muted     = display_rgb565(148, 163, 184);
    const uint16_t dim       = display_rgb565(96, 114, 138);
    const uint16_t white     = DISPLAY_COLOR_WHITE;

    uint16_t mode_color = cyan;
    if (st->mode == APP_MODE_WIFI_HID) {
        mode_color = emerald;
    } else if (st->mode == APP_MODE_BLE_HID) {
        mode_color = indigo;
    }

    display_clear(bg_main);

    const bool is_wifi_prov = app_mode_is_wifi(st->mode) && (st->wifi_state == NET_STATE_PROVISIONING);

    /* ==================== Header Bar (y = 0..19) ==================== */
    display_fill_rect(1, 1, BOARD_LCD_H_RES - 2, 18, bg_header);
    display_draw_hline(0, 19, BOARD_LCD_H_RES, border);
    display_draw_text(5, 4,
                      is_wifi_prov ? "WIFI SETUP" : app_mode_name(st->mode),
                      &g_font12,
                      is_wifi_prov ? amber : mode_color,
                      bg_header, true);

    char hdr_mid[24] = {0};
    if (is_wifi_prov) {
        snprintf(hdr_mid, sizeof(hdr_mid), "%s",
                 (st->mode == APP_MODE_WIFI_USBIP) ? "USB/IP" : "HID");
    } else if (app_mode_is_wifi(st->mode)) {
        if (st->wifi_state == NET_STATE_CONNECTED) {
            snprintf(hdr_mid, sizeof(hdr_mid), "P%u %ddB",
                     (unsigned)st->wifi_priority, (int)st->wifi_rssi);
        }
    } else {
        if (st->ble_state == BLE_STATE_SUBSCRIBED || st->ble_state == BLE_STATE_CONNECTED) {
            snprintf(hdr_mid, sizeof(hdr_mid), "%s B:%u",
                     st->ble_encrypted ? "SEC" : "OPN",
                     (unsigned)st->ble_bond_count);
        } else {
            snprintf(hdr_mid, sizeof(hdr_mid), "B:%u", (unsigned)st->ble_bond_count);
        }
    }
    if (hdr_mid[0] != '\0') {
        display_draw_text(90, 6, hdr_mid, &g_font8, muted, bg_header, true);
    }

    uint16_t link_dot = amber;
    const char *link_tag = "WAIT";
    if (is_wifi_prov) {
        link_dot = (st->prov_last_ok || st->prov_ap_clients > 0) ? emerald : amber;
        link_tag = st->prov_testing ? "TRY " : "AP  ";
    } else if (app_mode_is_wifi(st->mode)) {
        if (st->wifi_state == NET_STATE_CONNECTED) {
            link_dot = st->bridge_client_connected ? emerald : cyan;
            link_tag = st->bridge_client_connected ? "LINK" : "RDY ";
        } else if (st->wifi_state == NET_STATE_NO_PROFILES) {
            link_dot = rose;
            link_tag = "CFG!";
        } else {
            link_dot = amber;
            link_tag = "SCAN";
        }
    } else {
        if (st->ble_state == BLE_STATE_SUBSCRIBED) {
            link_dot = emerald;
            link_tag = "LIVE";
        } else if (st->ble_state == BLE_STATE_CONNECTED) {
            link_dot = cyan;
            link_tag = "CONN";
        } else {
            link_dot = amber;
            link_tag = "ADV ";
        }
    }
    display_fill_rect(192, 7, 6, 6, link_dot);
    display_draw_text(202, 4, link_tag, &g_font12, white, bg_header, true);

    if (is_wifi_prov) {
        /* ==================== SoftAP Captive Portal Card (y = 22..118) ==================== */
        const uint16_t card_border = st->prov_last_ok ? emerald : amber;
        display_fill_rect(4, 23, BOARD_LCD_H_RES - 8, 93, bg_card);
        display_draw_rect(4, 23, BOARD_LCD_H_RES - 8, 93, card_border);

        char ap_line[36];
        char ssid_short[24];
        trunc_copy(ssid_short, sizeof(ssid_short),
                   st->prov_ap_ssid[0] ? st->prov_ap_ssid : "USBTX-Setup", 22);
        snprintf(ap_line, sizeof(ap_line), "AP:   %s", ssid_short);
        display_draw_text(10, 29, ap_line, &g_font12, white, bg_card, true);

        display_draw_text(10, 46, "AUTH: OPEN (No Password)", &g_font12, emerald, bg_card, true);

        char url_line[36];
        snprintf(url_line, sizeof(url_line), "URL:  http://%s",
                 st->prov_ap_ip[0] ? st->prov_ap_ip : "192.168.4.1");
        display_draw_text(10, 63, url_line, &g_font12, cyan, bg_card, true);

        display_draw_hline(10, 80, BOARD_LCD_H_RES - 20, border);

        char st_line[36];
        uint16_t st_color = muted;
        if (st->prov_testing) {
            trunc_copy(st_line, sizeof(st_line),
                       st->prov_status_msg[0] ? st->prov_status_msg : "Connecting Wi-Fi...", 30);
            st_color = amber;
        } else if (st->prov_last_ok) {
            trunc_copy(st_line, sizeof(st_line),
                       st->prov_status_msg[0] ? st->prov_status_msg : "Connected!", 30);
            st_color = emerald;
        } else if (st->prov_status_msg[0] != '\0') {
            trunc_copy(st_line, sizeof(st_line), st->prov_status_msg, 30);
            st_color = rose;
        } else if (st->prov_ap_clients > 0) {
            snprintf(st_line, sizeof(st_line), "Client joined (%u) - Open Web",
                     (unsigned)st->prov_ap_clients);
            st_color = emerald;
        } else {
            snprintf(st_line, sizeof(st_line), "Join AP on phone/PC to setup");
            st_color = muted;
        }
        display_draw_text(10, 86, st_line, &g_font12, st_color, bg_card, true);
        display_draw_text(10, 104, "Captive Portal pops up automatically", &g_font8, dim, bg_card, true);
    } else {
    /* ==================== Row 1 (y = 21): Wireless Link ==================== */
    char link_line[48];
    uint16_t link_color = muted;
    if (app_mode_is_wifi(st->mode)) {
        if (st->wifi_state == NET_STATE_CONNECTED) {
            char ssid_short[14];
            trunc_copy(ssid_short, sizeof(ssid_short), st->wifi_ssid, 10);
            if (st->bridge_client_connected && st->bridge_client_ip[0] != '\0') {
                snprintf(link_line, sizeof(link_line), "%s Host:%s", ssid_short, st->bridge_client_ip);
                link_color = emerald;
            } else {
                snprintf(link_line, sizeof(link_line), "%s IP:%s",
                         ssid_short, st->ip_addr[0] ? st->ip_addr : "0.0.0.0");
                link_color = white;
            }
        } else if (st->wifi_state == NET_STATE_NO_PROFILES) {
            snprintf(link_line, sizeof(link_line), "WiFi:No SSID (Hold 3s:AP)");
            link_color = rose;
        } else if (st->wifi_state == NET_STATE_CONNECTING) {
            char ssid_short[20];
            trunc_copy(ssid_short, sizeof(ssid_short), st->wifi_ssid, 18);
            snprintf(link_line, sizeof(link_line), "WiFi:Joining %s", ssid_short);
            link_color = amber;
        } else {
            snprintf(link_line, sizeof(link_line), "WiFi:Scanning... (3s:SetupAP)");
            link_color = amber;
        }
    } else {
        if (st->ble_state == BLE_STATE_SUBSCRIBED || st->ble_state == BLE_STATE_CONNECTED) {
            snprintf(link_line, sizeof(link_line), "Peer %s",
                     st->ble_peer_addr[0] ? st->ble_peer_addr : "Connected");
            link_color = (st->ble_state == BLE_STATE_SUBSCRIBED) ? emerald : cyan;
        } else {
            snprintf(link_line, sizeof(link_line), "BLE Adv  Pair: ESP32-Touch");
            link_color = muted;
        }
    }
    char link_fit[34];
    trunc_copy(link_fit, sizeof(link_fit), link_line, 32);
    display_draw_text(5, 21, link_fit, &g_font12, link_color, bg_main, true);

    /* ==================== Row 2 (y = 34): USB Device Identity ==================== */
    if (st->usb_attached) {
        char prod_short[14];
        trunc_copy(prod_short, sizeof(prod_short),
                   st->usb_product[0] ? st->usb_product : "USB Dev", 12);
        char usb_left[32];
        snprintf(usb_left, sizeof(usb_left), "%04X:%04X %s",
                 (unsigned)st->usb_vid, (unsigned)st->usb_pid, prod_short);
        display_draw_text(5, 34, usb_left, &g_font12, emerald, bg_main, true);

        char usb_cap[20];
        uint16_t cap_color = cyan;
        if (st->mode == APP_MODE_WIFI_USBIP) {
            snprintf(usb_cap, sizeof(usb_cap), "RAW IF:%u", (unsigned)st->usb_num_ifaces);
        } else if (st->usb_touch_found) {
            snprintf(usb_cap, sizeof(usb_cap), "MT%u %uB",
                     (unsigned)(st->usb_touch_slots > 0 ? st->usb_touch_slots : 10),
                     (unsigned)st->usb_touch_rdesc_len);
        } else if (st->usb_hid_ifaces > 0) {
            const char *ktag = (st->usb_hid_kinds_mask & APP_HID_KIND_BIT_MOUSE) ? "MOUSE"
                             : (st->usb_hid_kinds_mask & APP_HID_KIND_BIT_KBD)   ? "KBD"
                                                                                 : "HID";
            snprintf(usb_cap, sizeof(usb_cap), "%s:%u", ktag, (unsigned)st->usb_hid_ifaces);
            cap_color = amber;
        } else {
            snprintf(usb_cap, sizeof(usb_cap), "NO HID");
            cap_color = amber;
        }
        const int cap_w = (int)strlen(usb_cap) * g_font12.width;
        const int cap_x = (BOARD_LCD_H_RES - 5) - cap_w;
        display_draw_text(cap_x > 155 ? cap_x : 155, 34, usb_cap, &g_font12, cap_color, bg_main, true);
    } else if (st->usb_enum_vid != 0) {
        char wait_line[40];
        snprintf(wait_line, sizeof(wait_line), "Wait %04X:%04X  Devs:%u #%u",
                 (unsigned)st->usb_enum_vid, (unsigned)st->usb_enum_pid,
                 (unsigned)st->usb_lib_devs, (unsigned)st->usb_enum_cnt);
        display_draw_text(5, 34, wait_line, &g_font12, amber, bg_main, true);
    } else {
        char wait_line[40];
        snprintf(wait_line, sizeof(wait_line), "USB Wait  D+%u D-%u C%u E%u D%u",
                 (unsigned)(st->usb_diag_dp & 1U), (unsigned)(st->usb_diag_dm & 1U),
                 (unsigned)(st->usb_diag_conn & 1U), (unsigned)(st->usb_diag_ena & 1U),
                 (unsigned)st->usb_lib_devs);
        display_draw_text(5, 34, wait_line, &g_font12, amber, bg_main, true);
    }

    display_draw_hline(1, 47, BOARD_LCD_H_RES - 2, border);

    /* ==================== Main Telemetry Body (y = 48..119) ==================== */
    if (!st->usb_attached) {
        /* Clean waiting / USB bus diagnostics */
        display_draw_text(6, 54, "Waiting for USB Device...", &g_font12, amber, bg_main, true);
        char bus1[40];
        snprintf(bus1, sizeof(bus1), "Bus  D+:%u  D-:%u  Conn:%u  Ena:%u",
                 (unsigned)(st->usb_diag_dp & 1U), (unsigned)(st->usb_diag_dm & 1U),
                 (unsigned)(st->usb_diag_conn & 1U), (unsigned)(st->usb_diag_ena & 1U));
        display_draw_text(6, 72, bus1, &g_font12, white, bg_main, true);

        char bus2[40];
        if (st->usb_enum_vid != 0) {
            snprintf(bus2, sizeof(bus2), "Last Enum: %04X:%04X  #%u  Devs:%u",
                     (unsigned)st->usb_enum_vid, (unsigned)st->usb_enum_pid,
                     (unsigned)st->usb_enum_cnt, (unsigned)st->usb_lib_devs);
            display_draw_text(6, 89, bus2, &g_font12, cyan, bg_main, true);
        } else {
            snprintf(bus2, sizeof(bus2), "Host Devs:%u  Enum Seen:%u",
                     (unsigned)st->usb_lib_devs, (unsigned)st->usb_enum_cnt);
            display_draw_text(6, 89, bus2, &g_font12, muted, bg_main, true);
        }
        display_draw_text(6, 106, "Plug OTG data cable + 5V VBUS", &g_font8, dim, bg_main, true);
    } else if (st->mode == APP_MODE_WIFI_USBIP) {
        /* USB/IP raw URB telemetry */
        display_draw_text(6, 53, "USB/IP Raw Passthrough", &g_font12, cyan, bg_main, true);
        char u1[40], u2[40], u3[44];
        snprintf(u1, sizeof(u1), "URB TX:%lu  RX:%lu",
                 (unsigned long)st->tx_packets, (unsigned long)st->rx_packets);
        snprintf(u2, sizeof(u2), "Rate:%3u URB/s  Ifaces:%u",
                 (unsigned)st->hid_rate_hz, (unsigned)st->usb_num_ifaces);
        snprintf(u3, sizeof(u3), "TCP:%u  mDNS:_usbip  USB:%u",
                 (unsigned)APP_USBIP_TCP_PORT,
                 (unsigned)st->usb_dev_addr);
        display_draw_text(6, 70, u1, &g_font12, white, bg_main, true);
        display_draw_text(6, 87, u2, &g_font12, st->bridge_client_connected ? emerald : muted, bg_main, true);
        display_draw_text(6, 105, u3, &g_font8, dim, bg_main, true);
    } else {
        /* ===== HID Mode Split Dashboard: Left Metrics + Right Live Touch Map ===== */
        const bool touch_live = (st->touch_contacts > 0);
        const bool touch_hold = (!touch_live && st->touch_pts_count > 0 &&
                                 st->touch_last_active_ms > 0 &&
                                 (now_ms - st->touch_last_active_ms) < TOUCH_HOLD_MS);

        display_draw_vline(128, 48, 72, border);

        /* --- LEFT ZONE (x = 4..126) --- */
        /* Hero row: Active Touch Count (PTS) + Gesture Peak (PK) + Live Badge */
        display_draw_text(5, 55, "PTS", &g_font8, muted, bg_main, true);
        char pts_str[8];
        snprintf(pts_str, sizeof(pts_str), "%u", (unsigned)st->touch_contacts);
        display_draw_text(25, 50, pts_str, &g_font16, touch_live ? emerald : muted, bg_main, true);

        display_draw_text(52, 55, "PK", &g_font8, muted, bg_main, true);
        char pk_str[8];
        snprintf(pk_str, sizeof(pk_str), "%u", (unsigned)st->touch_peak_contacts);
        display_draw_text(67, 50, pk_str, &g_font16,
                          st->touch_peak_contacts > 0 ? amber : dim, bg_main, true);

        if (touch_live) {
            display_draw_text(96, 55, "LIVE", &g_font8, emerald, bg_main, true);
        } else if (touch_hold) {
            display_draw_text(96, 55, "HOLD", &g_font8, amber, bg_main, true);
        } else if (st->touch_decode_ok == 0 && st->tx_packets > 0) {
            display_draw_text(96, 55, "RAW ", &g_font8, amber, bg_main, true);
        } else {
            display_draw_text(96, 55, "IDLE", &g_font8, dim, bg_main, true);
        }

        /* Primary Coordinates (or raw HID report info if no touch decoded yet) */
        char coord_line[28];
        if (st->touch_decode_ok > 0) {
            snprintf(coord_line, sizeof(coord_line), "X:%-5u Y:%-4u",
                     (unsigned)st->touch_x, (unsigned)st->touch_y);
            display_draw_text(5, 68, coord_line, &g_font12,
                              touch_live ? cyan : (touch_hold ? white : muted), bg_main, true);
        } else if (st->tx_packets > 0) {
            snprintf(coord_line, sizeof(coord_line), "IF%u ID:%02X %uB",
                     (unsigned)st->last_hid_iface,
                     (unsigned)st->last_hid_head[0],
                     (unsigned)st->last_hid_len);
            display_draw_text(5, 68, coord_line, &g_font12, amber, bg_main, true);
        } else {
            display_draw_text(5, 68, "X:----- Y:----", &g_font12, dim, bg_main, true);
        }

        /* Secondary Touch Detail (2nd finger coords / contact ID & raw cnt / raw hex) */
        char detail_line[32];
        if (st->touch_contacts >= 2 && st->touch_pts_count >= 2) {
            snprintf(detail_line, sizeof(detail_line), "P2:%u,%u R:%u",
                     (unsigned)st->touch_pts[1].x,
                     (unsigned)st->touch_pts[1].y,
                     (unsigned)st->touch_reported_cnt);
            display_draw_text(5, 82, detail_line, &g_font8, cyan, bg_main, true);
        } else if (st->touch_decode_ok > 0) {
            const uint8_t p0_id = (st->touch_pts_count > 0) ? st->touch_pts[0].id : 0;
            snprintf(detail_line, sizeof(detail_line), "ID:%u Raw:%u IF%u:%02X",
                     (unsigned)p0_id,
                     (unsigned)st->touch_reported_cnt,
                     (unsigned)st->last_hid_iface,
                     (unsigned)st->last_hid_head[0]);
            display_draw_text(5, 82, detail_line, &g_font8, muted, bg_main, true);
        } else if (st->tx_packets > 0) {
            snprintf(detail_line, sizeof(detail_line), "H:%02X %02X %02X %02X",
                     (unsigned)st->last_hid_head[0],
                     (unsigned)st->last_hid_head[1],
                     (unsigned)st->last_hid_head[2],
                     (unsigned)st->last_hid_head[3]);
            display_draw_text(5, 82, detail_line, &g_font8, amber, bg_main, true);
        } else {
            display_draw_text(5, 82, "Touch panel to test", &g_font8, dim, bg_main, true);
        }

        display_draw_hline(4, 92, 121, grid);

        /* Report Rate (Hz) & Total USB HID Packets */
        char pkt_short[12];
        format_compact_count(pkt_short, sizeof(pkt_short), st->tx_packets);
        char rate_line[28];
        snprintf(rate_line, sizeof(rate_line), "%uHz P:%s",
                 (unsigned)(st->hid_rate_hz > 999U ? 999U : st->hid_rate_hz),
                 pkt_short);
        display_draw_text(5, 95, rate_line, &g_font12,
                          st->hid_rate_hz > 0 ? white : muted, bg_main, true);

        /* Forwarded Wireless Packets + Interface/Len or Decode Error count */
        char fwd_short[12];
        format_compact_count(fwd_short, sizeof(fwd_short), st->fwd_packets);
        char fwd_line[32];
        if (st->touch_decode_fail > 0) {
            snprintf(fwd_line, sizeof(fwd_line), "TX:%s ERR:%lu",
                     fwd_short, (unsigned long)(st->touch_decode_fail % 10000UL));
            display_draw_text(5, 109, fwd_line, &g_font8, rose, bg_main, true);
        } else if (st->last_hid_len > 0) {
            snprintf(fwd_line, sizeof(fwd_line), "TX:%s IF%u %uB",
                     fwd_short, (unsigned)st->last_hid_iface, (unsigned)st->last_hid_len);
            display_draw_text(5, 109, fwd_line, &g_font8,
                              st->fwd_packets > 0 ? emerald : muted, bg_main, true);
        } else {
            snprintf(fwd_line, sizeof(fwd_line), "TX:%s  WAIT DATA", fwd_short);
            display_draw_text(5, 109, fwd_line, &g_font8, dim, bg_main, true);
        }

        /* --- RIGHT ZONE (x = 132..235): Live 2.4:1 Touch Map + 10-Finger Bar --- */
        display_draw_text(133, 50, "TOUCH MAP", &g_font8, muted, bg_main, true);
        char cap_mini[10];
        if (st->usb_touch_found) {
            snprintf(cap_mini, sizeof(cap_mini), "%2uPT",
                     (unsigned)(st->usb_touch_slots > 0 ? st->usb_touch_slots : 10));
        } else {
            snprintf(cap_mini, sizeof(cap_mini), "HID ");
        }
        display_draw_text(210, 50, cap_mini, &g_font8, st->usb_touch_found ? cyan : dim, bg_main, true);

        /* Mini Touch Pad Canvas (103x45 outer, 99x41 inner -> ~2.41:1 matches 2.39:1 panel) */
        const int map_x = 132;
        const int map_y = 59;
        const int map_w = 103;
        const int map_h = 45;
        display_fill_rect(map_x + 1, map_y + 1, map_w - 2, map_h - 2, bg_card);
        display_draw_rect(map_x, map_y, map_w, map_h, touch_live ? emerald : border);
        display_draw_hline(map_x + 2, map_y + (map_h / 2), map_w - 4, grid);
        display_draw_vline(map_x + (map_w / 2), map_y + 2, map_h - 4, grid);

        /* Plot all active (or recently held) touch contacts */
        if ((touch_live || touch_hold) && st->touch_pts_count > 0) {
            const uint32_t max_x = BLE_HID_TOUCH_LOGICAL_MAX_X;
            const uint32_t max_y = BLE_HID_TOUCH_LOGICAL_MAX_Y;
            const uint8_t npts = (st->touch_pts_count > APP_UI_MAX_TOUCH_PTS)
                                     ? APP_UI_MAX_TOUCH_PTS
                                     : st->touch_pts_count;
            for (uint8_t i = 0; i < npts; i++) {
                uint32_t x = st->touch_pts[i].x;
                uint32_t y = st->touch_pts[i].y;
                if (x > max_x) x = max_x;
                if (y > max_y) y = max_y;
                const int px = (map_x + 3) + (int)((x * (uint32_t)(map_w - 7)) / max_x);
                const int py = (map_y + 3) + (int)((y * (uint32_t)(map_h - 7)) / max_y);
                draw_touch_dot(px, py, touch_live ? finger_color(i) : dim, touch_live);
            }
        } else if (!st->usb_touch_found && st->tx_packets > 0) {
            display_draw_text(151, 77, "NON-TOUCH", &g_font8, amber, bg_card, true);
        }

        /* 10-Finger Activity LED Strip (y = 107..115, 10 boxes of 9x9, 1px gap = 99px) */
        for (uint8_t i = 0; i < APP_UI_MAX_TOUCH_PTS; i++) {
            const int bx = 134 + (int)i * 10;
            const int by = 107;
            if (i < st->touch_contacts) {
                display_fill_rect(bx, by, 9, 9, finger_color(i));
            } else if (touch_hold && i < st->touch_peak_contacts) {
                display_draw_rect(bx, by, 9, 9, amber);
                display_fill_rect(bx + 3, by + 3, 3, 3, amber);
            } else {
                display_draw_rect(bx, by, 9, 9, grid);
            }
        }
    }
    } /* end if (!is_wifi_prov) */

    /* ==================== Footer Bar (y = 120..133) ==================== */
    display_draw_hline(1, 120, BOARD_LCD_H_RES - 2, border);
    if (st->toast[0] != '\0' && now_ms < st->toast_until_ms) {
        display_fill_rect(1, 121, BOARD_LCD_H_RES - 2, 13, is_wifi_prov ? amber : mode_color);
        char toast_short[32];
        trunc_copy(toast_short, sizeof(toast_short), st->toast, 30);
        display_draw_text_centered(121, toast_short, &g_font12, bg_main,
                                   is_wifi_prov ? amber : mode_color, true);
    } else {
        const char *hint = is_wifi_prov
                               ? "BTN:Mode  3s:Exit AP"
                               : (app_mode_is_wifi(st->mode)
                                      ? "BTN:Mode  3s:SetupAP"
                                      : "BTN:Mode  3s:Unpair");
        display_draw_text(5, 124, hint, &g_font8, muted, bg_main, true);

        char ram_str[16];
        snprintf(ram_str, sizeof(ram_str), "RAM:%3luKB",
                 (unsigned long)(free_int_kb > 999UL ? 999UL : free_int_kb));
        display_draw_text(180, 124, ram_str, &g_font8, dim, bg_main, true);
    }

    display_draw_rect(0, 0, BOARD_LCD_H_RES, BOARD_LCD_V_RES, border);
}

#ifndef HOST_UI_PREVIEW

static void ui_task(void *arg)
{
    (void)arg;
    int64_t last_flush_ms = 0;
    int64_t last_rate_ms = esp_timer_get_time() / 1000LL;
    uint32_t last_rate_pkts = 0;

    while (true) {
        if (s_ui_paused) {
            vTaskDelay(pdMS_TO_TICKS(200));
            continue;
        }
        const int64_t now_ms = esp_timer_get_time() / 1000LL;
        bool need_flush = s_dirty;

        app_status_t snap;
        xSemaphoreTake(s_status_mutex, portMAX_DELAY);

        /* Compute smoothed live packet rate (Hz) every 500 ms */
        const int64_t rate_dt = now_ms - last_rate_ms;
        if (rate_dt >= 500) {
            uint32_t delta = (s_status.tx_packets >= last_rate_pkts)
                                 ? (s_status.tx_packets - last_rate_pkts)
                                 : 0;
            uint32_t hz = (delta * 1000UL + (uint32_t)(rate_dt / 2)) / (uint32_t)rate_dt;
            if (hz > 999UL) hz = 999UL;
            if (s_status.hid_rate_hz != (uint16_t)hz) {
                s_status.hid_rate_hz = (uint16_t)hz;
                need_flush = true;
            }
            last_rate_pkts = s_status.tx_packets;
            last_rate_ms = now_ms;
        }

        if (s_status.toast[0] != '\0' && now_ms >= s_status.toast_until_ms) {
            s_status.toast[0] = '\0';
            need_flush = true;
        }
        snap = s_status;
        if (need_flush) {
            s_dirty = false;
        }
        xSemaphoreGive(s_status_mutex);

        /* Clear post-lift HOLD marker promptly once HOLD window expires */
        const bool hold_active = (snap.touch_contacts == 0 && snap.touch_pts_count > 0 &&
                                  snap.touch_last_active_ms > 0 &&
                                  (now_ms - snap.touch_last_active_ms) < TOUCH_HOLD_MS + 300LL);
        const int64_t min_interval = (snap.touch_contacts > 0 || hold_active) ? 50LL : 100LL;

        if ((need_flush && (now_ms - last_flush_ms >= min_interval)) ||
            (hold_active && (now_ms - last_flush_ms >= 250LL)) ||
            (now_ms - last_flush_ms >= 1000LL)) {
            const uint32_t free_kb = (uint32_t)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024U);
            ui_render_frame_ex(&snap, now_ms, free_kb);
            esp_err_t err = display_flush();
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "display_flush failed: %s", esp_err_to_name(err));
            }
            last_flush_ms = now_ms;
        }

        vTaskDelay(pdMS_TO_TICKS(25));
    }
}

esp_err_t ui_screen_init(app_mode_t initial_mode)
{
    s_status_mutex = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(s_status_mutex != NULL, ESP_ERR_NO_MEM, TAG, "mutex alloc failed");

    memset(&s_status, 0, sizeof(s_status));
    s_status.mode = initial_mode;
    s_dirty = true;

    ESP_RETURN_ON_ERROR(display_init(), TAG, "display_init failed");

    const uint32_t free_kb = (uint32_t)(heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024U);
    ui_render_frame_ex(&s_status, esp_timer_get_time() / 1000LL, free_kb);
    ESP_RETURN_ON_ERROR(display_flush(), TAG, "initial display_flush failed");
    s_dirty = false;
    ESP_RETURN_ON_ERROR(display_set_power(true), TAG, "display_set_power failed");
    ESP_RETURN_ON_ERROR(display_set_backlight(85), TAG, "display_set_backlight failed");

    BaseType_t ok = xTaskCreate(ui_task, "ui_screen", 4096, NULL, 3, NULL);
    ESP_RETURN_ON_FALSE(ok == pdPASS, ESP_ERR_NO_MEM, TAG, "create ui_task failed");
    return ESP_OK;
}

void ui_screen_get_status(app_status_t *out_status)
{
    if (out_status == NULL || s_status_mutex == NULL) {
        return;
    }
    xSemaphoreTake(s_status_mutex, portMAX_DELAY);
    *out_status = s_status;
    xSemaphoreGive(s_status_mutex);
}

void ui_screen_update(ui_status_mutator_t mutator, void *ctx)
{
    if (mutator == NULL || s_status_mutex == NULL) {
        return;
    }
    xSemaphoreTake(s_status_mutex, portMAX_DELAY);
    mutator(&s_status, ctx);
    s_dirty = true;
    xSemaphoreGive(s_status_mutex);
}

static void set_toast_mutator(app_status_t *st, void *ctx)
{
    typedef struct {
        const char *msg;
        int64_t until_ms;
    } toast_ctx_t;
    const toast_ctx_t *tc = (const toast_ctx_t *)ctx;
    strlcpy(st->toast, tc->msg, sizeof(st->toast));
    st->toast_until_ms = tc->until_ms;
}

void ui_screen_notify_button_hold(bool pending)
{
    (void)pending;
}

void ui_screen_notify_event(ui_feedback_event_t ev)
{
    (void)ev;
}

void ui_screen_toast(const char *msg, uint32_t duration_ms)
{
    if (msg == NULL) {
        return;
    }
    struct {
        const char *msg;
        int64_t until_ms;
    } tc = {
        .msg = msg,
        .until_ms = (esp_timer_get_time() / 1000LL) + (int64_t)duration_ms,
    };
    ui_screen_update(set_toast_mutator, &tc);
}

void ui_screen_show_switching(app_mode_t target_mode)
{
    s_ui_paused = true;
    const uint16_t bg = display_rgb565(11, 17, 30);
    const uint16_t accent = display_rgb565(56, 189, 248);
    const uint16_t white = DISPLAY_COLOR_WHITE;

    display_clear(bg);
    display_draw_rect(0, 0, BOARD_LCD_H_RES, BOARD_LCD_V_RES, accent);
    display_draw_text_centered(28, "SWITCHING MODE", &g_font16, accent, bg, true);
    display_draw_text_centered(58, app_mode_name(target_mode), &g_font24, white, bg, true);
    display_draw_text_centered(98, "Rebooting radio...", &g_font12, display_rgb565(148, 163, 184), bg, true);
    (void)display_flush();
}

void ui_screen_show_boot_error(const char *step, esp_err_t err, size_t free_int_bytes)
{
    s_ui_paused = true;
    vTaskDelay(pdMS_TO_TICKS(60));

    const uint16_t bg = display_rgb565(24, 10, 14);
    const uint16_t rose = display_rgb565(251, 113, 133);
    const uint16_t amber = display_rgb565(251, 191, 36);
    const uint16_t white = DISPLAY_COLOR_WHITE;

    char l1[36], l2[36], l3[36], l4[36];
    char step_short[24];
    trunc_copy(step_short, sizeof(step_short), step ? step : "unknown", 22);
    snprintf(l1, sizeof(l1), "Step:%s", step_short);

    char err_short[24];
    trunc_copy(err_short, sizeof(err_short), esp_err_to_name(err), 22);
    snprintf(l2, sizeof(l2), "Err:%s", err_short);
    snprintf(l3, sizeof(l3), "Code:0x%X", (unsigned)err);
    snprintf(l4, sizeof(l4), "IntRAM:%uKB", (unsigned)(free_int_bytes / 1024U));

    display_clear(bg);
    display_fill_rect(0, 0, BOARD_LCD_H_RES, 22, rose);
    display_draw_text_centered(3, "BOOT ERROR", &g_font16, bg, rose, true);
    display_draw_text(6, 30, l1, &g_font12, white, bg, true);
    display_draw_text(6, 50, l2, &g_font12, amber, bg, true);
    display_draw_text(6, 70, l3, &g_font12, white, bg, true);
    display_draw_text(6, 90, l4, &g_font12, display_rgb565(148, 163, 184), bg, true);
    display_draw_rect(0, 0, BOARD_LCD_H_RES, BOARD_LCD_V_RES, rose);
    (void)display_flush();
}

#endif /* HOST_UI_PREVIEW */
