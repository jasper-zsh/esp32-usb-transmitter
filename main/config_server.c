#include "config_server.h"
#include "app_config.h"
#include "ui_screen.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_check.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_system.h"

static const char *TAG = "config_http";

static httpd_handle_t s_server = NULL;
static app_control_ops_t s_ops;

static int hex_val(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void url_decode(const char *src, char *dst, size_t dst_sz)
{
    if (dst_sz == 0) return;
    size_t j = 0;
    for (size_t i = 0; src[i] != '\0' && j + 1 < dst_sz; i++) {
        if (src[i] == '+') {
            dst[j++] = ' ';
        } else if (src[i] == '%' && src[i + 1] != '\0' && src[i + 2] != '\0') {
            int hi = hex_val(src[i + 1]);
            int lo = hex_val(src[i + 2]);
            if (hi >= 0 && lo >= 0) {
                dst[j++] = (char)((hi << 4) | lo);
                i += 2;
            } else {
                dst[j++] = src[i];
            }
        } else {
            dst[j++] = src[i];
        }
    }
    dst[j] = '\0';
}

static bool form_get_param(const char *body, const char *key, char *out, size_t out_sz)
{
    const size_t klen = strlen(key);
    const char *p = body;
    while (p != NULL && *p != '\0') {
        const char *amp = strchr(p, '&');
        size_t seg_len = amp ? (size_t)(amp - p) : strlen(p);
        if (seg_len > klen && strncmp(p, key, klen) == 0 && p[klen] == '=') {
            char raw[192];
            size_t vlen = seg_len - klen - 1;
            if (vlen >= sizeof(raw)) {
                vlen = sizeof(raw) - 1;
            }
            memcpy(raw, p + klen + 1, vlen);
            raw[vlen] = '\0';
            url_decode(raw, out, out_sz);
            return true;
        }
        p = amp ? (amp + 1) : NULL;
    }
    return false;
}

static void json_escape(const char *src, char *dst, size_t dst_sz)
{
    if (dst_sz == 0) return;
    size_t j = 0;
    for (size_t i = 0; src != NULL && src[i] != '\0' && j + 2 < dst_sz; i++) {
        unsigned char c = (unsigned char)src[i];
        if (c == '"' || c == '\\') {
            dst[j++] = '\\';
            dst[j++] = (char)c;
        } else if (c >= 0x20 && c < 0x7F) {
            dst[j++] = (char)c;
        }
    }
    dst[j] = '\0';
}

static const char *s_index_html =
    "<!doctype html><html><head><meta charset=utf-8><meta name=viewport content='width=device-width,initial-scale=1'>"
    "<title>ESP32 USB Transmitter</title>"
    "<style>body{font-family:system-ui,sans-serif;background:#0b1220;color:#e2e8f0;max-width:600px;margin:20px auto;padding:0 14px}"
    "h1{color:#38bdf8;font-size:20px}section{background:#111d33;border:1px solid #243b53;border-radius:8px;padding:12px;margin:12px 0}"
    "input,select,button{padding:7px 10px;border-radius:5px;border:1px solid #334155;background:#0f172a;color:#f8fafc;margin:4px 2px}"
    "button{background:#0284c7;border-color:#0284c7;cursor:pointer}button.danger{background:#be123c;border-color:#be123c}"
    "table{width:100%;border-collapse:collapse;font-size:14px}td,th{text-align:left;padding:6px;border-bottom:1px solid #1e293b}</style></head><body>"
    "<h1>ESP32-S3-GEEK USB Transmitter</h1>"
    "<section id=st>Loading...</section>"
    "<section><h3>Mode</h3>"
    "<button onclick=\"setMode('usbip')\">Wi-Fi USB/IP</button>"
    "<button onclick=\"setMode('hid')\">Wi-Fi HID</button>"
    "<button onclick=\"setMode('ble')\">BLE HID</button>"
    "<button onclick=\"post('/api/scan','')\">Rescan AP</button></section>"
    "<section><h3>Wi-Fi Priority List (On-chip NVS, 1=Highest)</h3>"
    "<table><thead><tr><th>Prio</th><th>SSID</th><th>Auth</th><th></th></tr></thead><tbody id=wl></tbody></table>"
    "<form onsubmit='return addWifi(event)'>"
    "<input id=p type=number min=1 max=99 value=1 style='width:65px' required>"
    "<input id=s placeholder='SSID' maxlength=32 required>"
    "<input id=w type=password placeholder='Password (empty=open)' maxlength=64>"
    "<button type=submit>Save</button></form></section>"
    "<script>"
    "async function post(u,b){await fetch(u,{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:b});setTimeout(load,400)}"
    "function setMode(m){post('/api/mode','mode='+encodeURIComponent(m))}"
    "function delWifi(s){post('/api/wifi/del','ssid='+encodeURIComponent(s))}"
    "function addWifi(e){e.preventDefault();post('/api/wifi/add','priority='+encodeURIComponent(p.value)+'&ssid='+encodeURIComponent(s.value)+'&password='+encodeURIComponent(w.value));w.value='';return false}"
    "async function load(){"
    "const st=await(await fetch('/api/status')).json();"
    "document.getElementById('st').innerHTML=`<b>Mode:</b> ${st.mode} | <b>SSID:</b> ${st.ssid||'-'} (P${st.priority}, ${st.rssi}dBm) | <b>IP:</b> ${st.ip}<br><b>USB:</b> ${st.usb_attached?(st.usb_vid+':'+st.usb_pid+' '+st.usb_product):'Waiting'} | <b>Client:</b> ${st.client_connected?st.client_ip:'None'}`;"
    "const wl=await(await fetch('/api/wifi')).json();"
    "document.getElementById('wl').innerHTML=wl.profiles.map(x=>`<tr><td>P${x.priority}</td><td>${x.ssid}</td><td>${x.has_password?'PSK':'OPEN'}</td><td><button class=danger onclick=\"delWifi('${x.ssid.replace(/'/g,\"\\\\'\")}')\">Del</button></td></tr>`).join('');}"
    "load();setInterval(load,2500);</script></body></html>";

static esp_err_t handle_index(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_sendstr(req, s_index_html);
}

static esp_err_t handle_api_status(httpd_req_t *req)
{
    app_status_t st;
    ui_screen_get_status(&st);
    char ssid_esc[80], prod_esc[96];
    json_escape(st.wifi_ssid, ssid_esc, sizeof(ssid_esc));
    json_escape(st.usb_product, prod_esc, sizeof(prod_esc));

    char buf[512];
    snprintf(buf, sizeof(buf),
             "{\"mode\":\"%s\",\"mode_cli\":\"%s\",\"ssid\":\"%s\",\"priority\":%u,\"rssi\":%d,"
             "\"ip\":\"%s\",\"client_connected\":%s,\"client_ip\":\"%s\","
             "\"usb_attached\":%s,\"usb_vid\":\"%04x\",\"usb_pid\":\"%04x\","
             "\"usb_product\":\"%s\",\"tx_packets\":%lu,\"rx_packets\":%lu}",
             app_mode_name(st.mode), app_mode_cli_name(st.mode), ssid_esc,
             (unsigned)st.wifi_priority, (int)st.wifi_rssi, st.ip_addr,
             st.bridge_client_connected ? "true" : "false", st.bridge_client_ip,
             st.usb_attached ? "true" : "false",
             (unsigned)st.usb_vid, (unsigned)st.usb_pid, prod_esc,
             (unsigned long)st.tx_packets, (unsigned long)st.rx_packets);

    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, buf);
}

static esp_err_t handle_api_wifi_list(httpd_req_t *req)
{
    app_config_t cfg;
    app_config_get(&cfg);

    char buf[1024];
    int off = snprintf(buf, sizeof(buf), "{\"profiles\":[");
    for (int i = 0; i < cfg.wifi_count && off < (int)sizeof(buf) - 128; i++) {
        char ssid_esc[80];
        json_escape(cfg.wifi_profiles[i].ssid, ssid_esc, sizeof(ssid_esc));
        off += snprintf(buf + off, sizeof(buf) - (size_t)off,
                        "%s{\"priority\":%u,\"ssid\":\"%s\",\"has_password\":%s,\"enabled\":%s}",
                        (i > 0) ? "," : "",
                        (unsigned)cfg.wifi_profiles[i].priority,
                        ssid_esc,
                        cfg.wifi_profiles[i].password[0] ? "true" : "false",
                        cfg.wifi_profiles[i].enabled ? "true" : "false");
    }
    snprintf(buf + off, sizeof(buf) - (size_t)off, "]}");

    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, buf);
}

static esp_err_t read_post_body(httpd_req_t *req, char *buf, size_t buf_sz)
{
    if (req->content_len <= 0 || (size_t)req->content_len >= buf_sz) {
        return ESP_ERR_INVALID_SIZE;
    }
    int total = 0;
    while (total < req->content_len) {
        int r = httpd_req_recv(req, buf + total, req->content_len - total);
        if (r <= 0) {
            return ESP_FAIL;
        }
        total += r;
    }
    buf[total] = '\0';
    return ESP_OK;
}

static esp_err_t handle_api_wifi_add(httpd_req_t *req)
{
    char body[256];
    if (read_post_body(req, body, sizeof(body)) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid body");
        return ESP_OK;
    }
    char prio_s[16] = "10";
    char ssid[APP_SSID_MAX_LEN + 1] = {0};
    char pass[APP_PASS_MAX_LEN + 1] = {0};
    (void)form_get_param(body, "priority", prio_s, sizeof(prio_s));
    if (!form_get_param(body, "ssid", ssid, sizeof(ssid)) || ssid[0] == '\0') {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "missing ssid");
        return ESP_OK;
    }
    (void)form_get_param(body, "password", pass, sizeof(pass));

    int prio = atoi(prio_s);
    if (prio < 1) prio = 1;
    if (prio > 99) prio = 99;

    esp_err_t err = app_config_wifi_upsert((uint8_t)prio, ssid, pass, true);
    if (err != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, esp_err_to_name(err));
        return ESP_OK;
    }
    ui_screen_toast("WiFi NVS Saved", 1500);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

static esp_err_t handle_api_wifi_del(httpd_req_t *req)
{
    char body[192];
    if (read_post_body(req, body, sizeof(body)) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid body");
        return ESP_OK;
    }
    char ssid[APP_SSID_MAX_LEN + 1] = {0};
    if (!form_get_param(body, "ssid", ssid, sizeof(ssid)) || ssid[0] == '\0') {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "missing ssid");
        return ESP_OK;
    }
    esp_err_t err = app_config_wifi_delete(ssid);
    if (err != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, esp_err_to_name(err));
        return ESP_OK;
    }
    ui_screen_toast("WiFi Deleted", 1500);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

static esp_err_t handle_api_mode(httpd_req_t *req)
{
    char body[128];
    if (read_post_body(req, body, sizeof(body)) != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid body");
        return ESP_OK;
    }
    char mode_s[16] = {0};
    if (!form_get_param(body, "mode", mode_s, sizeof(mode_s))) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "missing mode");
        return ESP_OK;
    }
    app_mode_t target;
    if (strcmp(mode_s, "usbip") == 0) {
        target = APP_MODE_WIFI_USBIP;
    } else if (strcmp(mode_s, "hid") == 0) {
        target = APP_MODE_WIFI_HID;
    } else if (strcmp(mode_s, "ble") == 0) {
        target = APP_MODE_BLE_HID;
    } else {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "invalid mode");
        return ESP_OK;
    }
    httpd_resp_set_type(req, "application/json");
    (void)httpd_resp_sendstr(req, "{\"ok\":true}");
    if (s_ops.request_mode_switch) {
        s_ops.request_mode_switch(target);
    }
    return ESP_OK;
}

static esp_err_t handle_api_scan(httpd_req_t *req)
{
    httpd_resp_set_type(req, "application/json");
    (void)httpd_resp_sendstr(req, "{\"ok\":true}");
    if (s_ops.request_wifi_rescan) {
        s_ops.request_wifi_rescan();
    }
    return ESP_OK;
}

static esp_err_t handle_api_reboot(httpd_req_t *req)
{
    httpd_resp_set_type(req, "application/json");
    (void)httpd_resp_sendstr(req, "{\"ok\":true}");
    vTaskDelay(pdMS_TO_TICKS(150));
    esp_restart();
    return ESP_OK;
}

esp_err_t config_server_start(const app_control_ops_t *ops)
{
    if (s_server != NULL) {
        return ESP_OK;
    }
    if (ops != NULL) {
        s_ops = *ops;
    }

    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port = APP_CONFIG_HTTP_PORT;
    cfg.stack_size = 6144;
    cfg.max_uri_handlers = 10;
    cfg.lru_purge_enable = true;

    ESP_RETURN_ON_ERROR(httpd_start(&s_server, &cfg), TAG, "httpd_start failed");

    const httpd_uri_t uris[] = {
        { .uri = "/",             .method = HTTP_GET,  .handler = handle_index },
        { .uri = "/api/status",   .method = HTTP_GET,  .handler = handle_api_status },
        { .uri = "/api/wifi",     .method = HTTP_GET,  .handler = handle_api_wifi_list },
        { .uri = "/api/wifi/add", .method = HTTP_POST, .handler = handle_api_wifi_add },
        { .uri = "/api/wifi/del", .method = HTTP_POST, .handler = handle_api_wifi_del },
        { .uri = "/api/mode",     .method = HTTP_POST, .handler = handle_api_mode },
        { .uri = "/api/scan",     .method = HTTP_POST, .handler = handle_api_scan },
        { .uri = "/api/reboot",   .method = HTTP_POST, .handler = handle_api_reboot },
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        (void)httpd_register_uri_handler(s_server, &uris[i]);
    }
    ESP_LOGI(TAG, "HTTP config server listening on port %d", APP_CONFIG_HTTP_PORT);
    return ESP_OK;
}

void config_server_stop(void)
{
    if (s_server != NULL) {
        (void)httpd_stop(s_server);
        s_server = NULL;
    }
}
