#include "wifi_mgr.h"
#include "app_config.h"
#include "ui_screen.h"
#include "wifi_priority.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "esp_check.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "lwip/sockets.h"

static const char *TAG = "wifi_mgr";

#define WIFI_EVT_CONNECTED      BIT0
#define WIFI_EVT_DISCONNECTED   BIT1
#define WIFI_EVT_RESCAN_REQ     BIT2

#define WIFI_CONNECT_TIMEOUT_MS 12000
#define WIFI_FAIL_BACKOFF_MS    30000
#define WIFI_IDLE_PREEMPT_MS    45000
#define WIFI_SCAN_MAX_APS       24

static EventGroupHandle_t s_wifi_ev = NULL;
static esp_netif_t *s_sta_netif = NULL;
static wifi_busy_check_cb_t s_busy_cb = NULL;
static wifi_got_ip_cb_t s_got_ip_cb = NULL;

static volatile bool s_connected = false;
static volatile bool s_force_rescan = false;
static char s_ip_str[20] = "";
static int s_active_profile_idx = -1;
static uint8_t s_active_priority = 99;
static char s_active_ssid[APP_SSID_MAX_LEN + 1] = "";

typedef struct {
    net_state_t state;
    const char *ssid;
    int8_t rssi;
    uint8_t priority;
    const char *ip;
} wifi_ui_ctx_t;

static void wifi_ui_mutator(app_status_t *st, void *ctx)
{
    const wifi_ui_ctx_t *w = (const wifi_ui_ctx_t *)ctx;
    st->wifi_state = w->state;
    if (w->ssid != NULL) {
        strlcpy(st->wifi_ssid, w->ssid, sizeof(st->wifi_ssid));
    }
    st->wifi_rssi = w->rssi;
    st->wifi_priority = w->priority;
    if (w->ip != NULL) {
        strlcpy(st->ip_addr, w->ip, sizeof(st->ip_addr));
    }
}

static void publish_wifi_ui(net_state_t state, const char *ssid, int8_t rssi,
                            uint8_t priority, const char *ip)
{
    wifi_ui_ctx_t ctx = {
        .state = state,
        .ssid = ssid,
        .rssi = rssi,
        .priority = priority,
        .ip = ip,
    };
    ui_screen_update(wifi_ui_mutator, &ctx);
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        const wifi_event_sta_disconnected_t *ev = (const wifi_event_sta_disconnected_t *)data;
        ESP_LOGW(TAG, "Wi-Fi disconnected (reason=%u)", (unsigned)ev->reason);
        s_connected = false;
        s_ip_str[0] = '\0';
        xEventGroupClearBits(s_wifi_ev, WIFI_EVT_CONNECTED);
        xEventGroupSetBits(s_wifi_ev, WIFI_EVT_DISCONNECTED);
        publish_wifi_ui(NET_STATE_SCANNING, s_active_ssid, 0, s_active_priority, "");
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *ev = (const ip_event_got_ip_t *)data;
        snprintf(s_ip_str, sizeof(s_ip_str), IPSTR, IP2STR(&ev->ip_info.ip));
        s_connected = true;
        ESP_LOGI(TAG, "Connected to '%s' (P%u), IP=%s",
                 s_active_ssid, (unsigned)s_active_priority, s_ip_str);
        wifi_ap_record_t ap_info;
        int8_t rssi = 0;
        if (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK) {
            rssi = ap_info.rssi;
        }
        publish_wifi_ui(NET_STATE_CONNECTED, s_active_ssid, rssi, s_active_priority, s_ip_str);
        xEventGroupClearBits(s_wifi_ev, WIFI_EVT_DISCONNECTED);
        xEventGroupSetBits(s_wifi_ev, WIFI_EVT_CONNECTED);
        if (s_got_ip_cb != NULL) {
            s_got_ip_cb(s_ip_str);
        }
    }
}

static size_t perform_scan(wifi_scanned_ap_t *out_aps, size_t max_aps)
{
    wifi_scan_config_t scan_cfg = {
        .ssid = NULL,
        .bssid = NULL,
        .channel = 0,
        .show_hidden = false,
        .scan_type = WIFI_SCAN_TYPE_ACTIVE,
        .scan_time.active.min = 60,
        .scan_time.active.max = 150,
    };
    esp_err_t err = esp_wifi_scan_start(&scan_cfg, true);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "esp_wifi_scan_start failed: %s", esp_err_to_name(err));
        return 0;
    }

    uint16_t ap_num = 0;
    if (esp_wifi_scan_get_ap_num(&ap_num) != ESP_OK || ap_num == 0) {
        return 0;
    }
    if (ap_num > WIFI_SCAN_MAX_APS) {
        ap_num = WIFI_SCAN_MAX_APS;
    }

    wifi_ap_record_t *recs = calloc(ap_num, sizeof(wifi_ap_record_t));
    if (recs == NULL) {
        (void)esp_wifi_clear_ap_list();
        return 0;
    }

    size_t count = 0;
    if (esp_wifi_scan_get_ap_records(&ap_num, recs) == ESP_OK) {
        for (uint16_t i = 0; i < ap_num && count < max_aps; i++) {
            memset(&out_aps[count], 0, sizeof(out_aps[count]));
            memcpy(out_aps[count].ssid, recs[i].ssid, APP_SSID_MAX_LEN);
            out_aps[count].ssid[APP_SSID_MAX_LEN] = '\0';
            out_aps[count].rssi = recs[i].rssi;
            out_aps[count].channel = recs[i].primary;
            count++;
        }
    }
    free(recs);
    return count;
}

static bool try_connect_profile(const wifi_profile_t *prof, int idx, int8_t rssi)
{
    wifi_config_t wcfg;
    memset(&wcfg, 0, sizeof(wcfg));
    strlcpy((char *)wcfg.sta.ssid, prof->ssid, sizeof(wcfg.sta.ssid));
    strlcpy((char *)wcfg.sta.password, prof->password, sizeof(wcfg.sta.password));
    wcfg.sta.threshold.authmode = (prof->password[0] != '\0') ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    wcfg.sta.pmf_cfg.capable = true;
    wcfg.sta.pmf_cfg.required = false;

    s_active_profile_idx = idx;
    s_active_priority = prof->priority;
    strlcpy(s_active_ssid, prof->ssid, sizeof(s_active_ssid));

    publish_wifi_ui(NET_STATE_CONNECTING, prof->ssid, rssi, prof->priority, "");
    ESP_LOGI(TAG, "Connecting to P%u '%s' (%d dBm)", (unsigned)prof->priority, prof->ssid, (int)rssi);

    (void)esp_wifi_disconnect();
    xEventGroupClearBits(s_wifi_ev, WIFI_EVT_CONNECTED | WIFI_EVT_DISCONNECTED);

    if (esp_wifi_set_config(WIFI_IF_STA, &wcfg) != ESP_OK) {
        return false;
    }
    if (esp_wifi_connect() != ESP_OK) {
        return false;
    }

    EventBits_t bits = xEventGroupWaitBits(s_wifi_ev,
                                           WIFI_EVT_CONNECTED | WIFI_EVT_DISCONNECTED,
                                           pdFALSE, pdFALSE,
                                           pdMS_TO_TICKS(WIFI_CONNECT_TIMEOUT_MS));
    if ((bits & WIFI_EVT_CONNECTED) != 0) {
        /* Disable Wi-Fi modem power save for low-latency USB/HID forwarding */
        (void)esp_wifi_set_ps(WIFI_PS_NONE);
        return true;
    }
    (void)esp_wifi_disconnect();
    return false;
}

static bool has_higher_priority_profile(const app_config_t *cfg, uint8_t cur_prio)
{
    for (uint8_t i = 0; i < cfg->wifi_count; i++) {
        if (cfg->wifi_profiles[i].enabled && cfg->wifi_profiles[i].priority < cur_prio) {
            return true;
        }
    }
    return false;
}

static void send_udp_beacon(int sock)
{
    if (!s_connected || s_ip_str[0] == '\0') {
        return;
    }
    app_status_t st;
    ui_screen_get_status(&st);

    uint16_t beacon_port = (st.mode == APP_MODE_WIFI_USBIP)
                               ? APP_USBIP_BEACON_PORT
                               : APP_WIFI_HID_BEACON_PORT;
    uint16_t svc_port = (st.mode == APP_MODE_WIFI_USBIP)
                            ? APP_USBIP_TCP_PORT
                            : APP_WIFI_HID_TCP_PORT;

    char msg[160];
    int len = snprintf(msg, sizeof(msg),
                       "ESP32-USBTX|v1|%s|%s|%u|%s|%04x:%04x|%s\n",
                       app_mode_cli_name(st.mode),
                       s_ip_str,
                       (unsigned)svc_port,
                       st.usb_attached ? "1-1" : "none",
                       (unsigned)st.usb_vid,
                       (unsigned)st.usb_pid,
                       st.usb_product[0] ? st.usb_product : "none");
    if (len <= 0) {
        return;
    }

    struct sockaddr_in dst;
    memset(&dst, 0, sizeof(dst));
    dst.sin_family = AF_INET;
    dst.sin_port = htons(beacon_port);
    dst.sin_addr.s_addr = htonl(INADDR_BROADCAST);
    (void)sendto(sock, msg, (size_t)len, 0, (struct sockaddr *)&dst, sizeof(dst));
}

static void wifi_mgr_task(void *arg)
{
    (void)arg;
    wifi_roam_state_t roam;
    wifi_roam_state_init(&roam);

    wifi_scanned_ap_t *aps = calloc(WIFI_SCAN_MAX_APS, sizeof(wifi_scanned_ap_t));
    int beacon_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (beacon_sock >= 0) {
        int bcast = 1;
        setsockopt(beacon_sock, SOL_SOCKET, SO_BROADCAST, &bcast, sizeof(bcast));
    }

    int64_t last_preempt_scan_ms = 0;
    int64_t last_beacon_ms = 0;
    int64_t last_rssi_poll_ms = 0;

    while (true) {
        app_config_t cfg;
        app_config_get(&cfg);
        const int64_t now_ms = esp_timer_get_time() / 1000LL;

        if (cfg.wifi_count == 0) {
            publish_wifi_ui(NET_STATE_NO_PROFILES, "", 0, 0, "");
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }

        if (!s_connected) {
            publish_wifi_ui(NET_STATE_SCANNING, "", 0, 0, "");
            size_t ap_cnt = (aps != NULL) ? perform_scan(aps, WIFI_SCAN_MAX_APS) : 0;

            int8_t best_rssi = -127;
            int idx = wifi_roam_select_best(cfg.wifi_profiles, cfg.wifi_count,
                                            aps, ap_cnt, &roam, now_ms, false, &best_rssi);
            if (idx < 0) {
                /* If all visible profiles are in backoff, retry ignoring backoff */
                idx = wifi_roam_select_best(cfg.wifi_profiles, cfg.wifi_count,
                                            aps, ap_cnt, &roam, now_ms, true, &best_rssi);
            }

            if (idx >= 0) {
                if (try_connect_profile(&cfg.wifi_profiles[idx], idx, best_rssi)) {
                    last_preempt_scan_ms = esp_timer_get_time() / 1000LL;
                } else {
                    wifi_roam_mark_failure(&roam, idx, esp_timer_get_time() / 1000LL,
                                           WIFI_FAIL_BACKOFF_MS);
                }
            } else {
                ESP_LOGI(TAG, "No configured SSID visible (scanned %u APs); retrying in 4s",
                         (unsigned)ap_cnt);
                vTaskDelay(pdMS_TO_TICKS(4000));
            }
            continue;
        }

        /* Connected state: broadcast discovery beacon every 2s */
        if (beacon_sock >= 0 && (now_ms - last_beacon_ms >= 2000)) {
            send_udp_beacon(beacon_sock);
            last_beacon_ms = now_ms;
        }

        /* Refresh displayed RSSI every 5s */
        if (now_ms - last_rssi_poll_ms >= 5000) {
            wifi_ap_record_t ap_info;
            if (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK) {
                publish_wifi_ui(NET_STATE_CONNECTED, s_active_ssid, ap_info.rssi,
                                s_active_priority, s_ip_str);
            }
            last_rssi_poll_ms = now_ms;
        }

        /* Check manual rescan request or safe idle preemption to higher-priority AP */
        bool forced = s_force_rescan;
        if (forced) {
            s_force_rescan = false;
            wifi_roam_clear_all_backoffs(&roam);
        }

        const bool busy = (s_busy_cb != NULL) ? s_busy_cb() : false;
        const bool need_preempt_check =
            forced ||
            (!busy &&
             has_higher_priority_profile(&cfg, s_active_priority) &&
             (now_ms - last_preempt_scan_ms >= WIFI_IDLE_PREEMPT_MS));

        if (need_preempt_check && aps != NULL) {
            last_preempt_scan_ms = now_ms;
            if (forced) {
                ui_screen_toast("Rescanning APs...", 1500);
            }
            size_t ap_cnt = perform_scan(aps, WIFI_SCAN_MAX_APS);
            int target = wifi_roam_check_preempt(&roam, cfg.wifi_profiles, cfg.wifi_count,
                                                 s_active_priority, aps, ap_cnt,
                                                 now_ms, busy, forced);
            if (target >= 0) {
                ESP_LOGI(TAG, "Preempting P%u '%s' -> higher priority P%u '%s'",
                         (unsigned)s_active_priority, s_active_ssid,
                         (unsigned)cfg.wifi_profiles[target].priority,
                         cfg.wifi_profiles[target].ssid);
                ui_screen_toast("Switch High-Prio AP", 1800);
                if (!try_connect_profile(&cfg.wifi_profiles[target], target, -60)) {
                    wifi_roam_mark_failure(&roam, target, esp_timer_get_time() / 1000LL,
                                           WIFI_FAIL_BACKOFF_MS);
                }
            }
        }

        xEventGroupWaitBits(s_wifi_ev, WIFI_EVT_DISCONNECTED | WIFI_EVT_RESCAN_REQ,
                            pdTRUE, pdFALSE, pdMS_TO_TICKS(500));
    }
}

esp_err_t wifi_mgr_start(wifi_busy_check_cb_t busy_cb, wifi_got_ip_cb_t got_ip_cb)
{
    s_busy_cb = busy_cb;
    s_got_ip_cb = got_ip_cb;

    s_wifi_ev = xEventGroupCreate();
    ESP_RETURN_ON_FALSE(s_wifi_ev != NULL, ESP_ERR_NO_MEM, TAG, "event group alloc failed");

    ESP_RETURN_ON_ERROR(esp_netif_init(), TAG, "esp_netif_init failed");
    esp_err_t loop_err = esp_event_loop_create_default();
    if (loop_err != ESP_OK && loop_err != ESP_ERR_INVALID_STATE) {
        return loop_err;
    }

    s_sta_netif = esp_netif_create_default_wifi_sta();
    ESP_RETURN_ON_FALSE(s_sta_netif != NULL, ESP_ERR_NO_MEM, TAG, "create sta netif failed");

    wifi_init_config_t winit = WIFI_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_wifi_init(&winit), TAG, "esp_wifi_init failed");

    ESP_RETURN_ON_ERROR(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID,
                                                   &wifi_event_handler, NULL),
                        TAG, "register wifi handler failed");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP,
                                                   &wifi_event_handler, NULL),
                        TAG, "register ip handler failed");

    ESP_RETURN_ON_ERROR(esp_wifi_set_storage(WIFI_STORAGE_RAM), TAG, "set storage ram failed");
    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_STA), TAG, "set mode sta failed");
    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "esp_wifi_start failed");

    BaseType_t ok = xTaskCreate(wifi_mgr_task, "wifi_mgr", 6144, NULL, 5, NULL);
    ESP_RETURN_ON_FALSE(ok == pdPASS, ESP_ERR_NO_MEM, TAG, "create wifi_mgr task failed");
    return ESP_OK;
}

void wifi_mgr_request_rescan(void)
{
    s_force_rescan = true;
    if (s_wifi_ev != NULL) {
        xEventGroupSetBits(s_wifi_ev, WIFI_EVT_RESCAN_REQ);
    }
}

bool wifi_mgr_is_connected(void)
{
    return s_connected;
}

bool wifi_mgr_get_ip(char *buf, size_t buf_sz)
{
    if (!s_connected || buf == NULL || buf_sz == 0) {
        return false;
    }
    strlcpy(buf, s_ip_str, buf_sz);
    return true;
}
