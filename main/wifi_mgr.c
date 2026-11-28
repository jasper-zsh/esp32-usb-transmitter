#include "wifi_mgr.h"
#include "app_config.h"
#include "dns_portal.h"
#include "ui_screen.h"
#include "wifi_priority.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_check.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "lwip/inet.h"

static const char *TAG = "wifi_mgr";

#define WIFI_EVT_CONNECTED          BIT0
#define WIFI_EVT_DISCONNECTED       BIT1
#define WIFI_EVT_RESCAN_REQ         BIT2
#define WIFI_EVT_PROV_TOGGLE_REQ    BIT3
#define WIFI_EVT_PROV_SCAN_REQ      BIT4
#define WIFI_EVT_PROV_CONNECT_REQ   BIT5

#define WIFI_CONNECT_TIMEOUT_MS     12000
#define WIFI_FAIL_BACKOFF_MS        30000
#define WIFI_IDLE_PREEMPT_MS        45000
#define WIFI_PROV_IDLE_TIMEOUT_MS   (5LL * 60LL * 1000LL) /* 5 min when manually opened */
#define WIFI_PROV_EXIT_GRACE_MS     3000
#define WIFI_SCAN_MAX_APS           24
#define WIFI_SOFTAP_MAX_CONN        2
#define WIFI_SOFTAP_CHANNEL         1

static EventGroupHandle_t s_wifi_ev = NULL;
static SemaphoreHandle_t s_scan_mutex = NULL;
static esp_netif_t *s_sta_netif = NULL;
static esp_netif_t *s_ap_netif = NULL;
static wifi_busy_check_cb_t s_busy_cb = NULL;
static wifi_got_ip_cb_t s_got_ip_cb = NULL;
static wifi_prov_state_cb_t s_prov_cb = NULL;
static wifi_disconnected_cb_t s_disc_cb = NULL;

static volatile bool s_connected = false;
static volatile bool s_force_rescan = false;
static volatile bool s_prov_active = false;
static volatile bool s_prov_testing = false;
static volatile bool s_prov_last_ok = false;
static volatile bool s_prov_auto_empty = false;
static volatile uint8_t s_ap_clients = 0;
static volatile uint8_t s_last_disc_reason = 0;
static volatile int64_t s_prov_last_activity_ms = 0;

static char s_ip_str[20] = "";
static char s_ap_ssid[APP_SSID_MAX_LEN + 1] = "";
static char s_ap_ip_str[20] = "192.168.4.1";
static char s_captive_uri[32] = "http://192.168.4.1";
static char s_prov_status_msg[40] = "";
static char s_prov_target_ssid[APP_SSID_MAX_LEN + 1] = "";

static int s_active_profile_idx = -1;
static uint8_t s_active_priority = 99;
static char s_active_ssid[APP_SSID_MAX_LEN + 1] = "";

static wifi_scanned_ap_t s_scan_cache[WIFI_SCAN_MAX_APS];
static size_t s_scan_cache_count = 0;

typedef struct {
    net_state_t state;
    const char *ssid;
    int8_t rssi;
    uint8_t priority;
    const char *ip;
    bool prov_active;
    bool prov_testing;
    bool prov_last_ok;
    uint8_t prov_ap_clients;
    const char *prov_ap_ssid;
    const char *prov_ap_ip;
    const char *prov_status_msg;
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
    st->prov_active = w->prov_active;
    st->prov_testing = w->prov_testing;
    st->prov_last_ok = w->prov_last_ok;
    st->prov_ap_clients = w->prov_ap_clients;
    if (w->prov_ap_ssid != NULL) {
        strlcpy(st->prov_ap_ssid, w->prov_ap_ssid, sizeof(st->prov_ap_ssid));
    }
    if (w->prov_ap_ip != NULL) {
        strlcpy(st->prov_ap_ip, w->prov_ap_ip, sizeof(st->prov_ap_ip));
    }
    if (w->prov_status_msg != NULL) {
        strlcpy(st->prov_status_msg, w->prov_status_msg, sizeof(st->prov_status_msg));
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
        .prov_active = s_prov_active,
        .prov_testing = s_prov_testing,
        .prov_last_ok = s_prov_last_ok,
        .prov_ap_clients = s_ap_clients,
        .prov_ap_ssid = s_ap_ssid,
        .prov_ap_ip = s_ap_ip_str,
        .prov_status_msg = s_prov_status_msg,
    };
    ui_screen_update(wifi_ui_mutator, &ctx);
}

static void publish_prov_ui(void)
{
    publish_wifi_ui(NET_STATE_PROVISIONING,
                    s_connected ? s_active_ssid : "",
                    0,
                    s_connected ? s_active_priority : 0,
                    s_connected ? s_ip_str : "");
}

static void format_disconnect_reason(uint8_t reason, char *out, size_t out_sz)
{
    switch (reason) {
    case WIFI_REASON_AUTH_EXPIRE:
    case WIFI_REASON_AUTH_FAIL:
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_MIC_FAILURE:
    case WIFI_REASON_AKMP_INVALID:
    case WIFI_REASON_802_1X_AUTH_FAILED:
        snprintf(out, out_sz, "Auth failed (check pass)");
        break;
    case WIFI_REASON_NO_AP_FOUND:
    case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY:
    case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD:
    case WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD:
        snprintf(out, out_sz, "AP not found / unreachable");
        break;
    case WIFI_REASON_ASSOC_NOT_AUTHED:
    case WIFI_REASON_ASSOC_FAIL:
    case WIFI_REASON_ASSOC_TOOMANY:
        snprintf(out, out_sz, "AP refused association");
        break;
    case 0:
        snprintf(out, out_sz, "Connection timed out");
        break;
    default:
        snprintf(out, out_sz, "Connect failed (err %u)", (unsigned)reason);
        break;
    }
}

static void wifi_event_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    if (base == WIFI_EVENT) {
        if (id == WIFI_EVENT_STA_DISCONNECTED) {
            const wifi_event_sta_disconnected_t *ev = (const wifi_event_sta_disconnected_t *)data;
            const bool was_connected = s_connected;
            s_last_disc_reason = ev->reason;
            ESP_LOGW(TAG, "Wi-Fi STA disconnected (reason=%u)", (unsigned)ev->reason);
            s_connected = false;
            s_ip_str[0] = '\0';
            xEventGroupClearBits(s_wifi_ev, WIFI_EVT_CONNECTED);
            xEventGroupSetBits(s_wifi_ev, WIFI_EVT_DISCONNECTED);
            if (!s_prov_active) {
                publish_wifi_ui(NET_STATE_SCANNING, s_active_ssid, 0, s_active_priority, "");
            }
            if (was_connected && s_disc_cb != NULL) {
                s_disc_cb();
            }
        } else if (id == WIFI_EVENT_AP_STACONNECTED) {
            const wifi_event_ap_staconnected_t *ev = (const wifi_event_ap_staconnected_t *)data;
            if (s_ap_clients < 255) {
                s_ap_clients++;
            }
            s_prov_last_activity_ms = esp_timer_get_time() / 1000LL;
            ESP_LOGI(TAG, "SoftAP client joined (" MACSTR ", total=%u)",
                     MAC2STR(ev->mac), (unsigned)s_ap_clients);
            if (s_prov_active) {
                publish_prov_ui();
            }
        } else if (id == WIFI_EVENT_AP_STADISCONNECTED) {
            const wifi_event_ap_stadisconnected_t *ev = (const wifi_event_ap_stadisconnected_t *)data;
            if (s_ap_clients > 0) {
                s_ap_clients--;
            }
            s_prov_last_activity_ms = esp_timer_get_time() / 1000LL;
            ESP_LOGI(TAG, "SoftAP client left (" MACSTR ", total=%u)",
                     MAC2STR(ev->mac), (unsigned)s_ap_clients);
            if (s_prov_active) {
                publish_prov_ui();
            }
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *ev = (const ip_event_got_ip_t *)data;
        snprintf(s_ip_str, sizeof(s_ip_str), IPSTR, IP2STR(&ev->ip_info.ip));
        s_connected = true;
        s_last_disc_reason = 0;
        ESP_LOGI(TAG, "Connected to '%s' (P%u), IP=%s",
                 s_active_ssid, (unsigned)s_active_priority, s_ip_str);
        xEventGroupClearBits(s_wifi_ev, WIFI_EVT_DISCONNECTED);
        xEventGroupSetBits(s_wifi_ev, WIFI_EVT_CONNECTED);

        if (!s_prov_active) {
            wifi_ap_record_t ap_info;
            int8_t rssi = 0;
            if (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK) {
                rssi = ap_info.rssi;
            }
            publish_wifi_ui(NET_STATE_CONNECTED, s_active_ssid, rssi, s_active_priority, s_ip_str);
            if (s_got_ip_cb != NULL) {
                s_got_ip_cb(s_ip_str);
            }
        }
    }
}

static void update_scan_cache(const wifi_scanned_ap_t *raw_aps, size_t raw_cnt)
{
    if (s_scan_mutex == NULL) {
        return;
    }

    wifi_scanned_ap_t dedup[WIFI_SCAN_MAX_APS];
    size_t out_cnt = 0;

    for (size_t i = 0; i < raw_cnt; i++) {
        if (raw_aps[i].ssid[0] == '\0') {
            continue;
        }
        int existing = -1;
        for (size_t j = 0; j < out_cnt; j++) {
            if (strcmp(dedup[j].ssid, raw_aps[i].ssid) == 0) {
                existing = (int)j;
                break;
            }
        }
        if (existing >= 0) {
            if (raw_aps[i].rssi > dedup[existing].rssi) {
                dedup[existing] = raw_aps[i];
            }
        } else if (out_cnt < WIFI_SCAN_MAX_APS) {
            dedup[out_cnt++] = raw_aps[i];
        }
    }

    /* Insertion sort descending by RSSI (strongest first) */
    for (size_t i = 1; i < out_cnt; i++) {
        wifi_scanned_ap_t key = dedup[i];
        int j = (int)i - 1;
        while (j >= 0 && dedup[j].rssi < key.rssi) {
            dedup[j + 1] = dedup[j];
            j--;
        }
        dedup[j + 1] = key;
    }

    xSemaphoreTake(s_scan_mutex, portMAX_DELAY);
    memcpy(s_scan_cache, dedup, out_cnt * sizeof(wifi_scanned_ap_t));
    s_scan_cache_count = out_cnt;
    xSemaphoreGive(s_scan_mutex);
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
        .scan_time.active.max = 120,
    };
    esp_err_t err = esp_wifi_scan_start(&scan_cfg, true);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "esp_wifi_scan_start failed: %s", esp_err_to_name(err));
        return 0;
    }

    uint16_t ap_num = 0;
    if (esp_wifi_scan_get_ap_num(&ap_num) != ESP_OK || ap_num == 0) {
        update_scan_cache(NULL, 0);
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
            out_aps[count].encrypted = (recs[i].authmode != WIFI_AUTH_OPEN);
            count++;
        }
    }
    free(recs);
    update_scan_cache(out_aps, count);
    return count;
}

static bool try_connect_profile(const wifi_profile_t *prof, int idx, int8_t rssi, bool in_prov)
{
    wifi_config_t wcfg;
    memset(&wcfg, 0, sizeof(wcfg));
    strlcpy((char *)wcfg.sta.ssid, prof->ssid, sizeof(wcfg.sta.ssid));
    strlcpy((char *)wcfg.sta.password, prof->password, sizeof(wcfg.sta.password));
    /* Accept WPA/WPA2/WPA3 when password is set; OPEN when password is empty */
    wcfg.sta.threshold.authmode = (prof->password[0] != '\0') ? WIFI_AUTH_WPA_PSK : WIFI_AUTH_OPEN;
    wcfg.sta.pmf_cfg.capable = true;
    wcfg.sta.pmf_cfg.required = false;

    s_active_profile_idx = idx;
    s_active_priority = prof->priority;
    strlcpy(s_active_ssid, prof->ssid, sizeof(s_active_ssid));
    s_last_disc_reason = 0;

    if (!in_prov) {
        publish_wifi_ui(NET_STATE_CONNECTING, prof->ssid, rssi, prof->priority, "");
    }
    ESP_LOGI(TAG, "Connecting to P%u '%s' (%d dBm)", (unsigned)prof->priority, prof->ssid, (int)rssi);

    (void)esp_wifi_disconnect();
    vTaskDelay(pdMS_TO_TICKS(50));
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
        (void)esp_wifi_set_ps(WIFI_PS_NONE);
        return true;
    }
    (void)esp_wifi_disconnect();
    return false;
}

static void build_softap_ssid(char *out, size_t out_sz)
{
    uint8_t mac[6] = {0};
    if (esp_read_mac(mac, ESP_MAC_WIFI_SOFTAP) != ESP_OK) {
        (void)esp_wifi_get_mac(WIFI_IF_AP, mac);
    }
    snprintf(out, out_sz, "USBTX-Setup-%02X%02X", (unsigned)mac[4], (unsigned)mac[5]);
}

static esp_err_t configure_softap_dhcp_portal(void)
{
    ESP_RETURN_ON_FALSE(s_ap_netif != NULL, ESP_ERR_INVALID_STATE, TAG, "ap netif null");

    esp_netif_ip_info_t ip_info;
    memset(&ip_info, 0, sizeof(ip_info));
    ESP_RETURN_ON_ERROR(esp_netif_get_ip_info(s_ap_netif, &ip_info), TAG, "get ap ip failed");

    inet_ntoa_r(ip_info.ip.addr, s_ap_ip_str, sizeof(s_ap_ip_str));
    snprintf(s_captive_uri, sizeof(s_captive_uri), "http://%s", s_ap_ip_str);

    /* Point DHCP DNS offer at our SoftAP IP */
    esp_netif_dns_info_t dns;
    memset(&dns, 0, sizeof(dns));
    dns.ip.type = ESP_IPADDR_TYPE_V4;
    dns.ip.u_addr.ip4.addr = ip_info.ip.addr;
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_netif_set_dns_info(s_ap_netif, ESP_NETIF_DNS_MAIN, &dns));

    /* Stop DHCPS -> set Option 6 (DNS) + Option 114 (RFC 8910 Captive Portal URI) -> Start DHCPS */
    (void)esp_netif_dhcps_stop(s_ap_netif);

    uint8_t offer_dns = 1;
    ESP_ERROR_CHECK_WITHOUT_ABORT(
        esp_netif_dhcps_option(s_ap_netif, ESP_NETIF_OP_SET,
                               ESP_NETIF_DOMAIN_NAME_SERVER, &offer_dns, sizeof(offer_dns)));

    /* Note: ESP-IDF stores the URI pointer directly; s_captive_uri is static and persistent */
    ESP_ERROR_CHECK_WITHOUT_ABORT(
        esp_netif_dhcps_option(s_ap_netif, ESP_NETIF_OP_SET,
                               ESP_NETIF_CAPTIVEPORTAL_URI, s_captive_uri, strlen(s_captive_uri)));

    esp_err_t start_err = esp_netif_dhcps_start(s_ap_netif);
    if (start_err != ESP_OK && start_err != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STARTED) {
        ESP_LOGW(TAG, "esp_netif_dhcps_start returned %s", esp_err_to_name(start_err));
    }

    uint8_t ip_bytes[4] = {
        (uint8_t)esp_ip4_addr1(&ip_info.ip),
        (uint8_t)esp_ip4_addr2(&ip_info.ip),
        (uint8_t)esp_ip4_addr3(&ip_info.ip),
        (uint8_t)esp_ip4_addr4(&ip_info.ip),
    };
    return dns_portal_start(ip_bytes);
}

static void enter_provisioning(bool auto_empty_nvs, wifi_scanned_ap_t *scan_buf)
{
    if (s_prov_active) {
        return;
    }

    ESP_LOGI(TAG, "Entering SoftAP Captive Portal provisioning (auto_empty=%d)", (int)auto_empty_nvs);

    /* Disconnect STA first so pre-AP scan succeeds cleanly and SoftAP starts on a clean channel */
    if (s_connected) {
        (void)esp_wifi_disconnect();
        s_connected = false;
        s_ip_str[0] = '\0';
        vTaskDelay(pdMS_TO_TICKS(100));
    }

    /* Pre-scan nearby APs while still in STA mode so Web UI has immediate SSID choices */
    if (scan_buf != NULL) {
        (void)perform_scan(scan_buf, WIFI_SCAN_MAX_APS);
    }

    build_softap_ssid(s_ap_ssid, sizeof(s_ap_ssid));

    wifi_config_t ap_cfg;
    memset(&ap_cfg, 0, sizeof(ap_cfg));
    strlcpy((char *)ap_cfg.ap.ssid, s_ap_ssid, sizeof(ap_cfg.ap.ssid));
    ap_cfg.ap.ssid_len = (uint8_t)strlen(s_ap_ssid);
    ap_cfg.ap.channel = WIFI_SOFTAP_CHANNEL;
    ap_cfg.ap.authmode = WIFI_AUTH_OPEN;
    ap_cfg.ap.max_connection = WIFI_SOFTAP_MAX_CONN;
    ap_cfg.ap.pmf_cfg.required = false;

    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_wifi_set_mode(WIFI_MODE_APSTA));
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_wifi_set_config(WIFI_IF_AP, &ap_cfg));
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_wifi_set_ps(WIFI_PS_NONE));

    ESP_ERROR_CHECK_WITHOUT_ABORT(configure_softap_dhcp_portal());

    s_prov_auto_empty = auto_empty_nvs;
    s_prov_testing = false;
    s_prov_last_ok = false;
    s_ap_clients = 0;
    s_prov_status_msg[0] = '\0';
    s_prov_last_activity_ms = esp_timer_get_time() / 1000LL;
    s_prov_active = true;

    xEventGroupClearBits(s_wifi_ev, WIFI_EVT_PROV_SCAN_REQ | WIFI_EVT_PROV_CONNECT_REQ | WIFI_EVT_PROV_TOGGLE_REQ);

    if (s_prov_cb != NULL) {
        s_prov_cb(true);
    }

    publish_prov_ui();
    ui_screen_toast("WiFi Setup AP Ready", 1800);
    ESP_LOGI(TAG, "SoftAP Ready: SSID='%s' (OPEN), URL=%s", s_ap_ssid, s_captive_uri);
}

static void exit_provisioning(bool keep_sta_connected, wifi_roam_state_t *roam)
{
    if (!s_prov_active) {
        return;
    }

    ESP_LOGI(TAG, "Exiting SoftAP provisioning (keep_sta=%d, connected=%d)",
             (int)keep_sta_connected, (int)s_connected);

    dns_portal_stop();
    if (s_ap_netif != NULL) {
        (void)esp_netif_dhcps_stop(s_ap_netif);
    }

    /* Switch APSTA -> STA cleanly (preserves active STA link if keep_sta_connected) */
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_wifi_set_mode(WIFI_MODE_STA));

    s_prov_active = false;
    s_prov_testing = false;
    s_ap_clients = 0;
    s_prov_auto_empty = false;

    if (s_prov_cb != NULL) {
        s_prov_cb(false);
    }

    if (keep_sta_connected && s_connected) {
        wifi_ap_record_t ap_info;
        int8_t rssi = 0;
        if (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK) {
            rssi = ap_info.rssi;
        }
        publish_wifi_ui(NET_STATE_CONNECTED, s_active_ssid, rssi, s_active_priority, s_ip_str);
        if (s_got_ip_cb != NULL) {
            s_got_ip_cb(s_ip_str);
        }
    } else {
        if (s_connected) {
            (void)esp_wifi_disconnect();
            s_connected = false;
            s_ip_str[0] = '\0';
        }
        if (roam != NULL) {
            wifi_roam_clear_all_backoffs(roam);
        }
        s_force_rescan = true;
        publish_wifi_ui(NET_STATE_SCANNING, "", 0, 0, "");
    }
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

static bool handle_prov_connect_attempt(const app_config_t *cfg, wifi_roam_state_t *roam,
                                        wifi_scanned_ap_t *scan_buf)
{
    if (cfg->wifi_count == 0) {
        s_prov_testing = false;
        s_prov_last_ok = false;
        snprintf(s_prov_status_msg, sizeof(s_prov_status_msg), "Add a Wi-Fi AP first");
        publish_prov_ui();
        return false;
    }

    char target_ssid[APP_SSID_MAX_LEN + 1] = {0};
    xSemaphoreTake(s_scan_mutex, portMAX_DELAY);
    strlcpy(target_ssid, s_prov_target_ssid, sizeof(target_ssid));
    s_prov_target_ssid[0] = '\0';
    xSemaphoreGive(s_scan_mutex);

    int target_idx = -1;
    int8_t target_rssi = -60;

    if (target_ssid[0] != '\0') {
        for (int i = 0; i < cfg->wifi_count; i++) {
            if (strcmp(cfg->wifi_profiles[i].ssid, target_ssid) == 0) {
                target_idx = i;
                break;
            }
        }
    }

    if (target_idx < 0 && scan_buf != NULL) {
        /* Try selecting highest-priority visible saved AP using cached or fresh scan */
        size_t cached_cnt = wifi_mgr_get_cached_scan(scan_buf, WIFI_SCAN_MAX_APS);
        if (cached_cnt == 0) {
            cached_cnt = perform_scan(scan_buf, WIFI_SCAN_MAX_APS);
        }
        wifi_roam_clear_all_backoffs(roam);
        target_idx = wifi_roam_select_best(cfg->wifi_profiles, cfg->wifi_count,
                                           scan_buf, cached_cnt, roam,
                                           esp_timer_get_time() / 1000LL, true, &target_rssi);
    }

    /* Fall back to highest-priority enabled profile (covers hidden SSIDs) */
    if (target_idx < 0) {
        for (int i = 0; i < cfg->wifi_count; i++) {
            if (cfg->wifi_profiles[i].enabled) {
                target_idx = i;
                break;
            }
        }
    }

    if (target_idx < 0) {
        s_prov_testing = false;
        s_prov_last_ok = false;
        snprintf(s_prov_status_msg, sizeof(s_prov_status_msg), "No enabled Wi-Fi profile");
        publish_prov_ui();
        return false;
    }

    const wifi_profile_t *prof = &cfg->wifi_profiles[target_idx];
    s_prov_testing = true;
    s_prov_last_ok = false;
    snprintf(s_prov_status_msg, sizeof(s_prov_status_msg), "Trying %.28s...", prof->ssid);
    publish_prov_ui();

    bool ok = try_connect_profile(prof, target_idx, target_rssi, true);
    s_prov_testing = false;

    if (ok) {
        s_prov_last_ok = true;
        snprintf(s_prov_status_msg, sizeof(s_prov_status_msg), "Connected! IP %s", s_ip_str);
        publish_prov_ui();
        ui_screen_toast("WiFi Connected!", 2500);
        ESP_LOGI(TAG, "Provisioning test-connect succeeded (%s -> %s); closing SoftAP in %dms",
                 prof->ssid, s_ip_str, WIFI_PROV_EXIT_GRACE_MS);

        /* Hold SoftAP briefly so phone browser polling /api/status receives the new IP */
        const int64_t end_ms = (esp_timer_get_time() / 1000LL) + WIFI_PROV_EXIT_GRACE_MS;
        while ((esp_timer_get_time() / 1000LL) < end_ms) {
            vTaskDelay(pdMS_TO_TICKS(200));
        }
        exit_provisioning(true, roam);
        return true;
    }

    s_prov_last_ok = false;
    format_disconnect_reason(s_last_disc_reason, s_prov_status_msg, sizeof(s_prov_status_msg));
    publish_prov_ui();
    ui_screen_toast(s_prov_status_msg, 2500);
    ESP_LOGW(TAG, "Provisioning test-connect failed for '%s': %s (SoftAP kept open)",
             prof->ssid, s_prov_status_msg);
    return false;
}

static void wifi_mgr_task(void *arg)
{
    (void)arg;
    wifi_roam_state_t roam;
    wifi_roam_state_init(&roam);

    wifi_scanned_ap_t *aps = calloc(WIFI_SCAN_MAX_APS, sizeof(wifi_scanned_ap_t));

    int64_t last_preempt_scan_ms = 0;
    int64_t last_rssi_poll_ms = 0;

    while (true) {
        app_config_t cfg;
        app_config_get(&cfg);
        const int64_t now_ms = esp_timer_get_time() / 1000LL;

        /* ==================== SoftAP Captive Portal Mode ==================== */
        if (s_prov_active) {
            EventBits_t ev = xEventGroupWaitBits(
                s_wifi_ev,
                WIFI_EVT_PROV_TOGGLE_REQ | WIFI_EVT_PROV_SCAN_REQ | WIFI_EVT_PROV_CONNECT_REQ,
                pdTRUE, pdFALSE, pdMS_TO_TICKS(500));

            if ((ev & WIFI_EVT_PROV_TOGGLE_REQ) != 0) {
                if (cfg.wifi_count == 0) {
                    ui_screen_toast("No WiFi saved yet", 1800);
                    ui_screen_notify_event(UI_FEEDBACK_ACTION_REJECTED);
                } else {
                    ui_screen_notify_event(UI_FEEDBACK_PROV_TOGGLE);
                    ui_screen_toast("Exiting WiFi Setup", 1500);
                    exit_provisioning(false, &roam);
                    continue;
                }
            }

            if ((ev & WIFI_EVT_PROV_SCAN_REQ) != 0 && aps != NULL) {
                s_prov_last_activity_ms = esp_timer_get_time() / 1000LL;
                (void)perform_scan(aps, WIFI_SCAN_MAX_APS);
                publish_prov_ui();
            }

            if ((ev & WIFI_EVT_PROV_CONNECT_REQ) != 0) {
                s_prov_last_activity_ms = esp_timer_get_time() / 1000LL;
                app_config_get(&cfg);
                if (handle_prov_connect_attempt(&cfg, &roam, aps)) {
                    last_preempt_scan_ms = esp_timer_get_time() / 1000LL;
                    continue;
                }
            }

            /* Manual SoftAP auto-closes after 5 min with zero associated clients */
            if (!s_prov_auto_empty && s_ap_clients == 0 && !s_prov_testing &&
                ((esp_timer_get_time() / 1000LL) - s_prov_last_activity_ms >= WIFI_PROV_IDLE_TIMEOUT_MS)) {
                ESP_LOGI(TAG, "SoftAP idle timeout (5 min, 0 clients); returning to STA mode");
                ui_screen_toast("Setup AP Timeout", 1800);
                exit_provisioning(false, &roam);
            }
            continue;
        }

        /* ==================== Pure STA Mode ==================== */
        /* Check manual SoftAP trigger (BOOT 3s long press) */
        EventBits_t pre_ev = xEventGroupClearBits(
            s_wifi_ev,
            WIFI_EVT_PROV_TOGGLE_REQ | WIFI_EVT_PROV_SCAN_REQ | WIFI_EVT_PROV_CONNECT_REQ);
        if ((pre_ev & WIFI_EVT_PROV_TOGGLE_REQ) != 0) {
            ui_screen_notify_event(UI_FEEDBACK_PROV_TOGGLE);
            enter_provisioning(false, aps);
            continue;
        }
        if ((pre_ev & WIFI_EVT_PROV_SCAN_REQ) != 0 && aps != NULL) {
            (void)perform_scan(aps, WIFI_SCAN_MAX_APS);
        }
        if ((pre_ev & WIFI_EVT_PROV_CONNECT_REQ) != 0) {
            char target_ssid[APP_SSID_MAX_LEN + 1] = {0};
            xSemaphoreTake(s_scan_mutex, portMAX_DELAY);
            strlcpy(target_ssid, s_prov_target_ssid, sizeof(target_ssid));
            s_prov_target_ssid[0] = '\0';
            xSemaphoreGive(s_scan_mutex);

            if (target_ssid[0] != '\0') {
                for (int i = 0; i < cfg.wifi_count; i++) {
                    if (strcmp(cfg.wifi_profiles[i].ssid, target_ssid) == 0) {
                        if (try_connect_profile(&cfg.wifi_profiles[i], i, -60, false)) {
                            last_preempt_scan_ms = esp_timer_get_time() / 1000LL;
                        }
                        break;
                    }
                }
            } else {
                s_force_rescan = true;
            }
        }

        /* Rule 1: Empty NVS -> immediately enter Open SoftAP Captive Portal (no timeout) */
        if (cfg.wifi_count == 0 && !s_connected) {
            enter_provisioning(true, aps);
            continue;
        }

        if (!s_connected) {
            publish_wifi_ui(NET_STATE_SCANNING, "", 0, 0, "");
            size_t ap_cnt = (aps != NULL) ? perform_scan(aps, WIFI_SCAN_MAX_APS) : 0;

            int8_t best_rssi = -127;
            int idx = wifi_roam_select_best(cfg.wifi_profiles, cfg.wifi_count,
                                            aps, ap_cnt, &roam, now_ms, false, &best_rssi);
            if (idx < 0) {
                idx = wifi_roam_select_best(cfg.wifi_profiles, cfg.wifi_count,
                                            aps, ap_cnt, &roam, now_ms, true, &best_rssi);
            }

            if (idx >= 0) {
                if (try_connect_profile(&cfg.wifi_profiles[idx], idx, best_rssi, false)) {
                    last_preempt_scan_ms = esp_timer_get_time() / 1000LL;
                } else {
                    wifi_roam_mark_failure(&roam, idx, esp_timer_get_time() / 1000LL,
                                           WIFI_FAIL_BACKOFF_MS);
                }
            } else {
                ESP_LOGI(TAG, "No configured SSID visible (scanned %u APs); retrying in 4s",
                         (unsigned)ap_cnt);
                /* Interruptible wait so BOOT 3s SoftAP toggle responds immediately */
                xEventGroupWaitBits(s_wifi_ev,
                                    WIFI_EVT_PROV_TOGGLE_REQ | WIFI_EVT_RESCAN_REQ,
                                    pdFALSE, pdFALSE, pdMS_TO_TICKS(4000));
            }
            continue;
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
                if (!try_connect_profile(&cfg.wifi_profiles[target], target, -60, false)) {
                    wifi_roam_mark_failure(&roam, target, esp_timer_get_time() / 1000LL,
                                           WIFI_FAIL_BACKOFF_MS);
                }
            }
        }

        xEventGroupWaitBits(
            s_wifi_ev,
            WIFI_EVT_DISCONNECTED | WIFI_EVT_RESCAN_REQ | WIFI_EVT_PROV_TOGGLE_REQ |
            WIFI_EVT_PROV_SCAN_REQ | WIFI_EVT_PROV_CONNECT_REQ,
            pdFALSE, pdFALSE, pdMS_TO_TICKS(500));
        xEventGroupClearBits(s_wifi_ev, WIFI_EVT_DISCONNECTED | WIFI_EVT_RESCAN_REQ);
    }
}

esp_err_t wifi_mgr_start(wifi_busy_check_cb_t busy_cb,
                         wifi_got_ip_cb_t got_ip_cb,
                         wifi_prov_state_cb_t prov_cb)
{
    s_busy_cb = busy_cb;
    s_got_ip_cb = got_ip_cb;
    s_prov_cb = prov_cb;

    s_wifi_ev = xEventGroupCreate();
    ESP_RETURN_ON_FALSE(s_wifi_ev != NULL, ESP_ERR_NO_MEM, TAG, "event group alloc failed");

    s_scan_mutex = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(s_scan_mutex != NULL, ESP_ERR_NO_MEM, TAG, "scan mutex alloc failed");

    ESP_RETURN_ON_ERROR(esp_netif_init(), TAG, "esp_netif_init failed");
    esp_err_t loop_err = esp_event_loop_create_default();
    if (loop_err != ESP_OK && loop_err != ESP_ERR_INVALID_STATE) {
        return loop_err;
    }

    s_sta_netif = esp_netif_create_default_wifi_sta();
    ESP_RETURN_ON_FALSE(s_sta_netif != NULL, ESP_ERR_NO_MEM, TAG, "create sta netif failed");

    s_ap_netif = esp_netif_create_default_wifi_ap();
    ESP_RETURN_ON_FALSE(s_ap_netif != NULL, ESP_ERR_NO_MEM, TAG, "create ap netif failed");
    (void)esp_netif_dhcps_stop(s_ap_netif);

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

void wifi_mgr_set_disconnect_cb(wifi_disconnected_cb_t cb)
{
    s_disc_cb = cb;
}

void wifi_mgr_request_rescan(void)
{
    s_force_rescan = true;
    if (s_wifi_ev != NULL) {
        xEventGroupSetBits(s_wifi_ev, WIFI_EVT_RESCAN_REQ);
    }
}

void wifi_mgr_toggle_provisioning(void)
{
    if (s_wifi_ev != NULL) {
        xEventGroupSetBits(s_wifi_ev, WIFI_EVT_PROV_TOGGLE_REQ);
    }
}

void wifi_mgr_stop_provisioning_sync(void)
{
    dns_portal_stop();
    if (s_ap_netif != NULL) {
        (void)esp_netif_dhcps_stop(s_ap_netif);
    }
    s_prov_active = false;
}

bool wifi_mgr_is_provisioning(void)
{
    return s_prov_active;
}

esp_err_t wifi_mgr_request_scan_refresh(void)
{
    if (s_wifi_ev == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    s_prov_last_activity_ms = esp_timer_get_time() / 1000LL;
    xEventGroupSetBits(s_wifi_ev, WIFI_EVT_PROV_SCAN_REQ);
    return ESP_OK;
}

esp_err_t wifi_mgr_request_connect(const char *preferred_ssid)
{
    if (s_wifi_ev == NULL || s_scan_mutex == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_scan_mutex, portMAX_DELAY);
    if (preferred_ssid != NULL && preferred_ssid[0] != '\0') {
        strlcpy(s_prov_target_ssid, preferred_ssid, sizeof(s_prov_target_ssid));
    } else {
        s_prov_target_ssid[0] = '\0';
    }
    xSemaphoreGive(s_scan_mutex);

    s_prov_last_activity_ms = esp_timer_get_time() / 1000LL;
    xEventGroupSetBits(s_wifi_ev, WIFI_EVT_PROV_CONNECT_REQ);
    return ESP_OK;
}

void wifi_mgr_touch_prov_activity(void)
{
    s_prov_last_activity_ms = esp_timer_get_time() / 1000LL;
}

size_t wifi_mgr_get_cached_scan(wifi_scanned_ap_t *out_aps, size_t max_aps)
{
    if (out_aps == NULL || max_aps == 0 || s_scan_mutex == NULL) {
        return 0;
    }
    xSemaphoreTake(s_scan_mutex, portMAX_DELAY);
    size_t n = (s_scan_cache_count < max_aps) ? s_scan_cache_count : max_aps;
    if (n > 0) {
        memcpy(out_aps, s_scan_cache, n * sizeof(wifi_scanned_ap_t));
    }
    xSemaphoreGive(s_scan_mutex);
    return n;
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
