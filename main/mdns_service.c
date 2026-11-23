#include "mdns_service.h"

#include <stdio.h>
#include <string.h>

#ifdef ESP_PLATFORM
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "mdns.h"
#include "ui_screen.h"
#endif

static void append_txt(mdns_service_txt_set_t *out, const char *key, const char *value)
{
    if (out == NULL || key == NULL || value == NULL || out->count >= MDNS_SERVICE_MAX_TXT_ITEMS) {
        return;
    }
    mdns_service_txt_entry_t *e = &out->items[out->count++];
    snprintf(e->key, sizeof(e->key), "%s", key);
    snprintf(e->value, sizeof(e->value), "%s", value);
}

void mdns_service_format_identity(const uint8_t mac[6],
                                  char *hostname, size_t hostname_sz,
                                  char *instance, size_t instance_sz,
                                  char *id_hex, size_t id_hex_sz)
{
    const uint8_t b4 = (mac != NULL) ? mac[4] : 0U;
    const uint8_t b5 = (mac != NULL) ? mac[5] : 0U;

    if (id_hex != NULL && id_hex_sz > 0) {
        snprintf(id_hex, id_hex_sz, "%02x%02x", (unsigned)b4, (unsigned)b5);
    }
    if (hostname != NULL && hostname_sz > 0) {
        snprintf(hostname, hostname_sz, "esp32-usbtx-%02x%02x", (unsigned)b4, (unsigned)b5);
    }
    if (instance != NULL && instance_sz > 0) {
        snprintf(instance, instance_sz, "ESP32 USB Transmitter %02X%02X", (unsigned)b4, (unsigned)b5);
    }
}

void mdns_service_sanitize_txt_value(const char *src, char *dst, size_t dst_sz)
{
    if (dst == NULL || dst_sz == 0) {
        return;
    }
    dst[0] = '\0';
    if (src == NULL) {
        return;
    }

    size_t out = 0;
    bool prev_space = true; /* trim leading spaces */
    for (size_t i = 0; src[i] != '\0' && out + 1 < dst_sz; i++) {
        const unsigned char c = (unsigned char)src[i];
        if (c < 0x20U || c > 0x7EU) {
            continue;
        }
        if (c == ' ') {
            if (prev_space) {
                continue;
            }
            prev_space = true;
            dst[out++] = ' ';
        } else {
            prev_space = false;
            dst[out++] = (char)c;
        }
    }
    while (out > 0 && dst[out - 1] == ' ') {
        out--;
    }
    dst[out] = '\0';
}

const char *mdns_service_type_for_mode(app_mode_t mode)
{
    switch (mode) {
    case APP_MODE_WIFI_USBIP: return MDNS_SERVICE_TYPE_USBIP;
    case APP_MODE_WIFI_HID:   return MDNS_SERVICE_TYPE_UHID;
    default:                  return NULL;
    }
}

uint16_t mdns_service_port_for_mode(app_mode_t mode)
{
    switch (mode) {
    case APP_MODE_WIFI_USBIP: return APP_USBIP_TCP_PORT;
    case APP_MODE_WIFI_HID:   return APP_WIFI_HID_TCP_PORT;
    default:                  return 0;
    }
}

size_t mdns_service_build_bridge_txt(const app_status_t *st,
                                     const char *id_hex,
                                     mdns_service_txt_set_t *out)
{
    if (out == NULL) {
        return 0;
    }
    memset(out, 0, sizeof(*out));
    if (st == NULL || !app_mode_is_wifi(st->mode)) {
        return 0;
    }

    const char *id = (id_hex != NULL && id_hex[0] != '\0') ? id_hex : "0000";
    const uint16_t vid = st->usb_attached ? st->usb_vid : 0U;
    const uint16_t pid = st->usb_attached ? st->usb_pid : 0U;

    char vid_s[8];
    char pid_s[8];
    snprintf(vid_s, sizeof(vid_s), "%04x", (unsigned)vid);
    snprintf(pid_s, sizeof(pid_s), "%04x", (unsigned)pid);

    char prod_s[APP_USB_STR_MAX_LEN];
    if (st->usb_attached) {
        mdns_service_sanitize_txt_value(st->usb_product, prod_s, sizeof(prod_s));
    } else {
        prod_s[0] = '\0';
    }

    append_txt(out, "v", "1");
    append_txt(out, "mode", app_mode_cli_name(st->mode));
    append_txt(out, "id", id);

    if (st->mode == APP_MODE_WIFI_USBIP) {
        append_txt(out, "usb", st->usb_attached ? "1" : "0");
        append_txt(out, "busid", st->usb_attached ? "1-1" : "none");
        append_txt(out, "vid", vid_s);
        append_txt(out, "pid", pid_s);
        if (prod_s[0] != '\0') {
            append_txt(out, "product", prod_s);
        }
    } else if (st->mode == APP_MODE_WIFI_HID) {
        char ifaces_s[8];
        snprintf(ifaces_s, sizeof(ifaces_s), "%u",
                 (unsigned)(st->usb_attached ? st->usb_hid_ifaces : 0U));
        append_txt(out, "proto", "uhid-v1");
        append_txt(out, "usb", st->usb_attached ? "1" : "0");
        append_txt(out, "ifaces", ifaces_s);
        append_txt(out, "vid", vid_s);
        append_txt(out, "pid", pid_s);
        if (prod_s[0] != '\0') {
            append_txt(out, "product", prod_s);
        }
    }

    return out->count;
}

size_t mdns_service_build_http_txt(app_mode_t mode,
                                   const char *id_hex,
                                   mdns_service_txt_set_t *out)
{
    if (out == NULL) {
        return 0;
    }
    memset(out, 0, sizeof(*out));
    const char *id = (id_hex != NULL && id_hex[0] != '\0') ? id_hex : "0000";
    append_txt(out, "path", "/");
    append_txt(out, "mode", app_mode_cli_name(mode));
    append_txt(out, "id", id);
    return out->count;
}

#ifdef ESP_PLATFORM

static const char *TAG = "mdns_svc";

static SemaphoreHandle_t s_mutex = NULL;
static bool s_started = false;
static bool s_paused = false;
static bool s_http_registered = false;
static app_mode_t s_published_mode = APP_MODE_COUNT;
static bool s_have_snapshot = false;
static bool s_last_usb_attached = false;
static uint16_t s_last_vid = 0;
static uint16_t s_last_pid = 0;
static uint8_t s_last_hid_ifaces = 0;
static char s_last_product[APP_USB_STR_MAX_LEN] = {0};

static char s_hostname[MDNS_SERVICE_HOSTNAME_MAX] = {0};
static char s_instance[MDNS_SERVICE_INSTANCE_MAX] = {0};
static char s_id_hex[MDNS_SERVICE_ID_MAX] = {0};

static void fill_mdns_items(const mdns_service_txt_set_t *src, mdns_txt_item_t *dst)
{
    for (size_t i = 0; i < src->count; i++) {
        dst[i].key = src->items[i].key;
        dst[i].value = src->items[i].value;
    }
}

static void remove_active_bridge_locked(void)
{
    const char *svc = mdns_service_type_for_mode(s_published_mode);
    if (svc != NULL) {
        esp_err_t err = mdns_service_remove(svc, MDNS_SERVICE_PROTO_TCP);
        if (err != ESP_OK && err != ESP_ERR_NOT_FOUND) {
            ESP_LOGW(TAG, "mdns_service_remove(%s) failed: %s", svc, esp_err_to_name(err));
        } else {
            ESP_LOGI(TAG, "Unpublished %s.%s (goodbye sent)", svc, MDNS_SERVICE_PROTO_TCP);
        }
    }
    s_published_mode = APP_MODE_COUNT;
    s_have_snapshot = false;
}

static void sync_status_locked(void)
{
    if (!s_started) {
        return;
    }

    app_status_t st;
    ui_screen_get_status(&st);

    if (s_paused || !app_mode_is_wifi(st.mode)) {
        if (s_published_mode != APP_MODE_COUNT) {
            remove_active_bridge_locked();
        }
        return;
    }

    /* Ensure _http._tcp is registered and reflects current mode */
    mdns_service_txt_set_t http_txt;
    mdns_service_build_http_txt(st.mode, s_id_hex, &http_txt);
    mdns_txt_item_t http_items[MDNS_SERVICE_MAX_TXT_ITEMS];
    fill_mdns_items(&http_txt, http_items);

    if (!s_http_registered) {
        esp_err_t err = mdns_service_add(s_instance, MDNS_SERVICE_TYPE_HTTP, MDNS_SERVICE_PROTO_TCP,
                                         APP_CONFIG_HTTP_PORT, http_items, http_txt.count);
        if (err == ESP_OK) {
            s_http_registered = true;
            ESP_LOGI(TAG, "Published %s.%s port=%u (%s.local)",
                     MDNS_SERVICE_TYPE_HTTP, MDNS_SERVICE_PROTO_TCP,
                     (unsigned)APP_CONFIG_HTTP_PORT, s_hostname);
        } else {
            ESP_LOGW(TAG, "Failed to publish _http._tcp: %s", esp_err_to_name(err));
        }
    } else if (s_published_mode != st.mode) {
        (void)mdns_service_txt_set(MDNS_SERVICE_TYPE_HTTP, MDNS_SERVICE_PROTO_TCP,
                                   http_items, (uint8_t)http_txt.count);
    }

    const char *want_svc = mdns_service_type_for_mode(st.mode);
    const uint16_t want_port = mdns_service_port_for_mode(st.mode);
    if (want_svc == NULL || want_port == 0) {
        return;
    }

    const bool usb_changed = !s_have_snapshot ||
                             (s_last_usb_attached != st.usb_attached) ||
                             (s_last_vid != st.usb_vid) ||
                             (s_last_pid != st.usb_pid) ||
                             (s_last_hid_ifaces != st.usb_hid_ifaces) ||
                             (strncmp(s_last_product, st.usb_product, sizeof(s_last_product)) != 0);

    if (s_published_mode == st.mode && !usb_changed) {
        return;
    }

    mdns_service_txt_set_t bridge_txt;
    mdns_service_build_bridge_txt(&st, s_id_hex, &bridge_txt);
    mdns_txt_item_t bridge_items[MDNS_SERVICE_MAX_TXT_ITEMS];
    fill_mdns_items(&bridge_txt, bridge_items);

    if (s_published_mode != st.mode) {
        if (s_published_mode != APP_MODE_COUNT) {
            remove_active_bridge_locked();
        }
        esp_err_t err = mdns_service_add(s_instance, want_svc, MDNS_SERVICE_PROTO_TCP,
                                         want_port, bridge_items, bridge_txt.count);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "mdns_service_add(%s) failed: %s", want_svc, esp_err_to_name(err));
            return;
        }
        s_published_mode = st.mode;
        ESP_LOGI(TAG, "Published %s.%s port=%u host=%s.local usb=%u (%04x:%04x)",
                 want_svc, MDNS_SERVICE_PROTO_TCP, (unsigned)want_port, s_hostname,
                 st.usb_attached ? 1U : 0U,
                 (unsigned)(st.usb_attached ? st.usb_vid : 0U),
                 (unsigned)(st.usb_attached ? st.usb_pid : 0U));
    } else {
        esp_err_t err = mdns_service_txt_set(want_svc, MDNS_SERVICE_PROTO_TCP,
                                             bridge_items, (uint8_t)bridge_txt.count);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "mdns_service_txt_set(%s) failed: %s", want_svc, esp_err_to_name(err));
            return;
        }
        ESP_LOGI(TAG, "Updated %s.%s TXT: usb=%u ifaces=%u (%04x:%04x '%s')",
                 want_svc, MDNS_SERVICE_PROTO_TCP,
                 st.usb_attached ? 1U : 0U,
                 (unsigned)(st.usb_attached ? st.usb_hid_ifaces : 0U),
                 (unsigned)(st.usb_attached ? st.usb_vid : 0U),
                 (unsigned)(st.usb_attached ? st.usb_pid : 0U),
                 st.usb_attached ? st.usb_product : "");
    }

    s_have_snapshot = true;
    s_last_usb_attached = st.usb_attached;
    s_last_vid = st.usb_vid;
    s_last_pid = st.usb_pid;
    s_last_hid_ifaces = st.usb_hid_ifaces;
    strlcpy(s_last_product, st.usb_product, sizeof(s_last_product));
}

esp_err_t mdns_service_start(void)
{
    if (s_mutex == NULL) {
        s_mutex = xSemaphoreCreateMutex();
        ESP_RETURN_ON_FALSE(s_mutex != NULL, ESP_ERR_NO_MEM, TAG, "mutex alloc failed");
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (s_started) {
        s_paused = false;
        sync_status_locked();
        xSemaphoreGive(s_mutex);
        return ESP_OK;
    }

    uint8_t mac[6] = {0};
    if (esp_read_mac(mac, ESP_MAC_WIFI_STA) != ESP_OK) {
        memset(mac, 0, sizeof(mac));
    }
    mdns_service_format_identity(mac,
                                 s_hostname, sizeof(s_hostname),
                                 s_instance, sizeof(s_instance),
                                 s_id_hex, sizeof(s_id_hex));

    esp_err_t err = mdns_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "mdns_init failed: %s", esp_err_to_name(err));
        xSemaphoreGive(s_mutex);
        return err;
    }

    err = mdns_hostname_set(s_hostname);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "mdns_hostname_set('%s') failed: %s", s_hostname, esp_err_to_name(err));
        mdns_free();
        xSemaphoreGive(s_mutex);
        return err;
    }

    (void)mdns_instance_name_set(s_instance);

    s_started = true;
    s_paused = false;
    s_http_registered = false;
    s_published_mode = APP_MODE_COUNT;
    s_have_snapshot = false;

    ESP_LOGI(TAG, "mDNS responder started: %s.local (instance='%s')", s_hostname, s_instance);
    sync_status_locked();

    xSemaphoreGive(s_mutex);
    return ESP_OK;
}

void mdns_service_stop(void)
{
    if (s_mutex == NULL) {
        return;
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (!s_started) {
        xSemaphoreGive(s_mutex);
        return;
    }

    (void)mdns_service_remove_all();
    mdns_free();
    s_started = false;
    s_paused = false;
    s_http_registered = false;
    s_published_mode = APP_MODE_COUNT;
    s_have_snapshot = false;
    ESP_LOGI(TAG, "mDNS responder stopped");
    xSemaphoreGive(s_mutex);
}

void mdns_service_set_paused(bool paused)
{
    if (s_mutex == NULL) {
        return;
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_paused = paused;
    if (s_started) {
        if (paused) {
            remove_active_bridge_locked();
        } else {
            sync_status_locked();
        }
    }
    xSemaphoreGive(s_mutex);
}

void mdns_service_sync_status(void)
{
    if (s_mutex == NULL) {
        return;
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    sync_status_locked();
    xSemaphoreGive(s_mutex);
}

bool mdns_service_get_hostname(char *buf, size_t buf_sz)
{
    if (buf == NULL || buf_sz == 0) {
        return false;
    }
    if (s_mutex == NULL) {
        buf[0] = '\0';
        return false;
    }
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    const bool ok = (s_hostname[0] != '\0');
    if (ok) {
        strlcpy(buf, s_hostname, buf_sz);
    } else {
        buf[0] = '\0';
    }
    xSemaphoreGive(s_mutex);
    return ok;
}

#endif /* ESP_PLATFORM */
