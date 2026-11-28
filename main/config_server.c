#include "config_server.h"
#include "app_config.h"
#include "board.h"
#include "mdns_service.h"
#include "ui_screen.h"
#include "wifi_mgr.h"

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
    "<!doctype html><html><head><meta charset=utf-8>"
    "<meta name=viewport content='width=device-width,initial-scale=1'>"
    "<title>ESP32 USB Transmitter</title>"
    "<style>"
    "*{box-sizing:border-box}"
    "body{font-family:system-ui,-apple-system,sans-serif;background:#0b1220;color:#e2e8f0;max-width:620px;margin:14px auto;padding:0 12px}"
    "h1{color:#38bdf8;font-size:19px;margin:4px 0 10px}h3{margin:0 0 8px;font-size:15px;color:#bae6fd}"
    "section{background:#111d33;border:1px solid #243b53;border-radius:10px;padding:12px;margin:10px 0}"
    ".banner{border-color:#0284c7;background:#0c2340}.banner.ok{border-color:#10b981;background:#092a22}"
    ".banner.err{border-color:#f43f5e;background:#2f111c}"
    ".row{display:flex;gap:6px;flex-wrap:wrap;align-items:center}"
    "input,button{padding:8px 10px;border-radius:6px;border:1px solid #334155;background:#0f172a;color:#f8fafc;font-size:14px}"
    "input[type=text],input[type=password]{flex:1;min-width:130px}"
    "button{background:#0284c7;border-color:#0284c7;cursor:pointer;font-weight:600}"
    "button.sec{background:#1e293b;border-color:#475569}button.ok{background:#059669;border-color:#059669}"
    "button.danger{background:#be123c;border-color:#be123c}button.sm{padding:4px 8px;font-size:12px}"
    "button:disabled{opacity:.5;cursor:default}"
    "table{width:100%;border-collapse:collapse;font-size:13px}td,th{text-align:left;padding:6px 4px;border-bottom:1px solid #1e293b}"
    ".ap-item{display:flex;justify-content:space-between;align-items:center;padding:7px 8px;border-radius:6px;background:#0f172a;margin:4px 0;cursor:pointer;border:1px solid #1e293b}"
    ".ap-item:hover{border-color:#38bdf8}.muted{color:#94a3b8;font-size:12px}"
    ".tag{display:inline-block;padding:1px 6px;border-radius:4px;font-size:11px;background:#1e293b;color:#cbd5e1}"
    "label.chk{font-size:12px;color:#94a3b8;display:flex;align-items:center;gap:4px;user-select:none}"
    "</style></head><body>"
    "<h1>" BOARD_NAME " USB Transmitter</h1>"
    "<section id=pb class=banner style='display:none'></section>"
    "<section id=st>Loading...</section>"
    "<section><div class=row style='justify-content:space-between'><h3>Nearby Wi-Fi</h3>"
    "<button class='sec sm' id=btnScan onclick='refreshScan()'>Refresh Scan</button></div>"
    "<div id=aps class=muted>Scanning...</div></section>"
    "<section><h3>Add / Update AP (On-chip NVS, 1=Highest)</h3>"
    "<form onsubmit='return saveWifi(event,false)'>"
    "<div class=row>"
    "<input id=p type=number min=1 max=99 value=1 style='width:68px' title='Priority (1=Highest)' required>"
    "<input id=s type=text placeholder='SSID (tap above or type)' maxlength=32 required>"
    "</div><div class=row style='margin-top:6px'>"
    "<input id=w type=password placeholder='Password (empty = OPEN)' maxlength=64>"
    "<label class=chk><input type=checkbox onchange='w.type=this.checked?\"text\":\"password\"'>Show</label>"
    "</div><div class=row style='margin-top:8px'>"
    "<button type=submit class=sec>Save Only</button>"
    "<button type=button class=ok onclick='saveWifi(event,true)'>Save &amp; Connect</button>"
    "</div></form></section>"
    "<section><div class=row style='justify-content:space-between'><h3>Saved Priority List</h3>"
    "<button id=btnFinish class='ok sm' style='display:none' onclick='connectWifi(\"\")'>Connect &amp; Finish</button></div>"
    "<table><thead><tr><th>Prio</th><th>SSID</th><th>Auth</th><th>Actions</th></tr></thead><tbody id=wl></tbody></table></section>"
    "<section><h3>Mode &amp; Control</h3><div class=row>"
    "<button onclick=\"setMode('usbip')\">Wi-Fi USB/IP</button>"
    "<button onclick=\"setMode('hid')\">Wi-Fi HID</button>"
    "<button onclick=\"setMode('ble')\">BLE HID</button>"
    "<button class=sec onclick=\"post('/api/scan','')\">Rescan AP</button>"
    "</div></section>"
    "<script>"
    "function esc(t){return String(t||'').replace(/[&<>\"']/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;','\"':'&quot;',\"'\":'&#39;'}[c]))}"
    "async function post(u,b){const r=await fetch(u,{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:b});return r.ok}"
    "function setMode(m){post('/api/mode','mode='+encodeURIComponent(m)).then(()=>setTimeout(load,400))}"
    "function pickAp(ssid,enc){s.value=ssid;if(!enc)w.value='';w.focus()}"
    "async function refreshScan(){btnScan.disabled=true;btnScan.textContent='Scanning...';await post('/api/wifi/scan','');setTimeout(async()=>{await loadScan();btnScan.disabled=false;btnScan.textContent='Refresh Scan'},2200)}"
    "async function saveWifi(e,doConn){if(e)e.preventDefault();if(!s.value.trim())return false;"
    "const ssid=s.value.trim(),prio=p.value||'1',pass=w.value;"
    "const ok=await post('/api/wifi/add','priority='+encodeURIComponent(prio)+'&ssid='+encodeURIComponent(ssid)+'&password='+encodeURIComponent(pass));"
    "if(ok){w.value='';await load();if(doConn)await connectWifi(ssid);}return false}"
    "async function delWifi(ssid){await post('/api/wifi/del','ssid='+encodeURIComponent(ssid));setTimeout(load,250)}"
    "async function connectWifi(ssid){await post('/api/wifi/connect','ssid='+encodeURIComponent(ssid));setTimeout(load,300)}"
    "async function loadScan(){try{const d=await(await fetch('/api/wifi/scan')).json();"
    "if(!d.aps||!d.aps.length){aps.innerHTML='<span class=muted>No nearby APs cached yet. Tap Refresh Scan.</span>';return}"
    "aps.innerHTML=d.aps.map(a=>`<div class=ap-item data-ssid=\"${esc(a.ssid)}\" data-enc=\"${a.enc?1:0}\"><span><b>${esc(a.ssid)}</b></span><span class=muted>${a.rssi} dBm <span class=tag>${a.enc?'PSK':'OPEN'}</span></span></div>`).join('');"
    "aps.querySelectorAll('.ap-item').forEach(el=>el.onclick=()=>pickAp(el.dataset.ssid,el.dataset.enc==='1'))}catch(e){}}"
    "async function load(){try{const st=await(await fetch('/api/status')).json();"
    "if(st.prov_active){pb.style.display='block';"
    "pb.className='banner'+(st.prov_last_ok?' ok':(st.prov_status_msg&&!st.prov_testing?' err':''));"
    "let msg=st.prov_testing?(st.prov_status_msg||'Connecting...'):(st.prov_last_ok?(st.prov_status_msg+' (closing setup AP...)'):(st.prov_status_msg||'Select or enter Wi-Fi APs below. Use Save Only for multiple APs, or Save & Connect.'));"
    "pb.innerHTML=`<b>Wi-Fi Setup Portal</b> (${esc(st.prov_ap_ssid)})<br><span class=muted>${esc(msg)}</span>`;"
    "btnFinish.style.display='inline-block'}else{pb.style.display='none';btnFinish.style.display='none'}"
    "document.getElementById('st').innerHTML=`<b>Mode:</b> ${esc(st.mode)} | <b>SSID:</b> ${esc(st.ssid||'-')}${st.wifi_connected?` (P${st.priority}, ${st.rssi}dBm)`:''} | <b>IP:</b> ${esc(st.ip||'-')}${st.mdns_host?` | <b>mDNS:</b> ${esc(st.mdns_host)}`:''}<br><b>USB:</b> ${st.usb_attached?(esc(st.usb_vid)+':'+esc(st.usb_pid)+' '+esc(st.usb_product)):'Waiting'} | <b>Host:</b> ${st.client_connected?esc(st.client_ip):'None'}`;"
    "const wl=await(await fetch('/api/wifi')).json();"
    "document.getElementById('wl').innerHTML=(wl.profiles&&wl.profiles.length)?wl.profiles.map(x=>`<tr><td>P${x.priority}</td><td>${esc(x.ssid)}</td><td><span class=tag>${x.has_password?'PSK':'OPEN'}</span></td><td class=row><button class='ok sm btn-conn' data-ssid=\"${esc(x.ssid)}\">Conn</button><button class='danger sm btn-del' data-ssid=\"${esc(x.ssid)}\">Del</button></td></tr>`).join(''):'<tr><td colspan=4 class=muted>No Wi-Fi APs saved yet</td></tr>';"
    "document.querySelectorAll('.btn-conn').forEach(b=>b.onclick=()=>connectWifi(b.dataset.ssid));"
    "document.querySelectorAll('.btn-del').forEach(b=>b.onclick=()=>delWifi(b.dataset.ssid));"
    "}catch(e){}}"
    "load();loadScan();setInterval(load,1500);"
    "</script></body></html>";

static esp_err_t send_captive_redirect(httpd_req_t *req)
{
    if (!wifi_mgr_is_provisioning()) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "Not Found");
        return ESP_OK;
    }
    wifi_mgr_touch_prov_activity();
    httpd_resp_set_status(req, "302 Temporary Redirect");
    httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    /* Non-empty body is required by iOS Captive Network Assistant (CNA) */
    return httpd_resp_sendstr(req, "Redirect to ESP32 Wi-Fi Setup");
}

static esp_err_t handle_captive_probe(httpd_req_t *req)
{
    return send_captive_redirect(req);
}

static esp_err_t handle_http_404(httpd_req_t *req, httpd_err_code_t err)
{
    (void)err;
    return send_captive_redirect(req);
}

static esp_err_t handle_index(httpd_req_t *req)
{
    if (wifi_mgr_is_provisioning()) {
        wifi_mgr_touch_prov_activity();
    }
    httpd_resp_set_type(req, "text/html");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, s_index_html);
}

static esp_err_t handle_api_status(httpd_req_t *req)
{
    if (wifi_mgr_is_provisioning()) {
        wifi_mgr_touch_prov_activity();
    }
    app_status_t st;
    ui_screen_get_status(&st);

    char ssid_esc[80], prod_esc[96], ap_ssid_esc[80], prov_msg_esc[96];
    char mdns_host[MDNS_SERVICE_HOSTNAME_MAX + 8] = {0};
    char mdns_raw[MDNS_SERVICE_HOSTNAME_MAX] = {0};
    if (mdns_service_get_hostname(mdns_raw, sizeof(mdns_raw))) {
        snprintf(mdns_host, sizeof(mdns_host), "%s.local", mdns_raw);
    }
    json_escape(st.wifi_ssid, ssid_esc, sizeof(ssid_esc));
    json_escape(st.usb_product, prod_esc, sizeof(prod_esc));
    json_escape(st.prov_ap_ssid, ap_ssid_esc, sizeof(ap_ssid_esc));
    json_escape(st.prov_status_msg, prov_msg_esc, sizeof(prov_msg_esc));

    char buf[1152];
    snprintf(buf, sizeof(buf),
             "{\"board\":\"%s\",\"mode\":\"%s\",\"mode_cli\":\"%s\",\"ssid\":\"%s\",\"priority\":%u,\"rssi\":%d,"
             "\"wifi_connected\":%s,\"ip\":\"%s\",\"mdns_host\":\"%s\",\"client_connected\":%s,\"client_ip\":\"%s\","
             "\"prov_active\":%s,\"prov_testing\":%s,\"prov_last_ok\":%s,"
             "\"prov_ap_ssid\":\"%s\",\"prov_ap_ip\":\"%s\",\"prov_ap_clients\":%u,"
             "\"prov_status_msg\":\"%s\","
             "\"usb_attached\":%s,\"usb_vid\":\"%04x\",\"usb_pid\":\"%04x\","
             "\"usb_product\":\"%s\",\"tx_packets\":%lu,\"rx_packets\":%lu,"
             "\"usbip_urb_errors\":%lu,\"usbip_ep_recoveries\":%lu}",
             BOARD_NAME,
             app_mode_name(st.mode), app_mode_cli_name(st.mode), ssid_esc,
             (unsigned)st.wifi_priority, (int)st.wifi_rssi,
             wifi_mgr_is_connected() ? "true" : "false",
             st.ip_addr,
             mdns_host,
             st.bridge_client_connected ? "true" : "false", st.bridge_client_ip,
             st.prov_active ? "true" : "false",
             st.prov_testing ? "true" : "false",
             st.prov_last_ok ? "true" : "false",
             ap_ssid_esc, st.prov_ap_ip, (unsigned)st.prov_ap_clients,
             prov_msg_esc,
             st.usb_attached ? "true" : "false",
             (unsigned)st.usb_vid, (unsigned)st.usb_pid, prod_esc,
             (unsigned long)st.tx_packets, (unsigned long)st.rx_packets,
             (unsigned long)st.usbip_urb_errors, (unsigned long)st.usbip_ep_recoveries);

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, buf);
}

static esp_err_t handle_api_wifi_list(httpd_req_t *req)
{
    if (wifi_mgr_is_provisioning()) {
        wifi_mgr_touch_prov_activity();
    }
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
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    return httpd_resp_sendstr(req, buf);
}

static esp_err_t handle_api_wifi_scan_get(httpd_req_t *req)
{
    if (wifi_mgr_is_provisioning()) {
        wifi_mgr_touch_prov_activity();
    }
    wifi_scanned_ap_t *aps = calloc(24, sizeof(wifi_scanned_ap_t));
    char *buf = malloc(2560);
    if (aps == NULL || buf == NULL) {
        free(aps);
        free(buf);
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "oom");
        return ESP_OK;
    }

    size_t n = wifi_mgr_get_cached_scan(aps, 24);
    int off = snprintf(buf, 2560, "{\"aps\":[");
    for (size_t i = 0; i < n && off < 2560 - 128; i++) {
        char ssid_esc[80];
        json_escape(aps[i].ssid, ssid_esc, sizeof(ssid_esc));
        off += snprintf(buf + off, 2560 - (size_t)off,
                        "%s{\"ssid\":\"%s\",\"rssi\":%d,\"ch\":%u,\"enc\":%s}",
                        (i > 0) ? "," : "",
                        ssid_esc,
                        (int)aps[i].rssi,
                        (unsigned)aps[i].channel,
                        aps[i].encrypted ? "true" : "false");
    }
    snprintf(buf + off, 2560 - (size_t)off, "]}");

    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t ret = httpd_resp_sendstr(req, buf);
    free(aps);
    free(buf);
    return ret;
}

static esp_err_t handle_api_wifi_scan_post(httpd_req_t *req)
{
    (void)wifi_mgr_request_scan_refresh();
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

static esp_err_t read_post_body(httpd_req_t *req, char *buf, size_t buf_sz)
{
    if (req->content_len >= buf_sz) {
        return ESP_ERR_INVALID_SIZE;
    }
    size_t total = 0;
    while (total < req->content_len) {
        int r = httpd_req_recv(req, buf + total, req->content_len - total);
        if (r <= 0) {
            return ESP_FAIL;
        }
        total += (size_t)r;
    }
    buf[total] = '\0';
    return ESP_OK;
}

static esp_err_t handle_api_wifi_add(httpd_req_t *req)
{
    if (wifi_mgr_is_provisioning()) {
        wifi_mgr_touch_prov_activity();
    }
    char body[256];
    if (read_post_body(req, body, sizeof(body)) != ESP_OK || req->content_len == 0) {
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
    if (wifi_mgr_is_provisioning()) {
        wifi_mgr_touch_prov_activity();
    }
    char body[192];
    if (read_post_body(req, body, sizeof(body)) != ESP_OK || req->content_len == 0) {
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

static esp_err_t handle_api_wifi_connect(httpd_req_t *req)
{
    char body[192] = {0};
    char ssid[APP_SSID_MAX_LEN + 1] = {0};
    if (req->content_len > 0 && read_post_body(req, body, sizeof(body)) == ESP_OK) {
        (void)form_get_param(body, "ssid", ssid, sizeof(ssid));
    }
    esp_err_t err = wifi_mgr_request_connect(ssid[0] ? ssid : NULL);
    if (err != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, esp_err_to_name(err));
        return ESP_OK;
    }
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

static esp_err_t handle_api_mode(httpd_req_t *req)
{
    char body[128];
    if (read_post_body(req, body, sizeof(body)) != ESP_OK || req->content_len == 0) {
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

    /* Silence noisy httpd warnings from random captive portal probe requests */
    esp_log_level_set("httpd_uri", ESP_LOG_ERROR);
    esp_log_level_set("httpd_txrx", ESP_LOG_ERROR);
    esp_log_level_set("httpd_parse", ESP_LOG_ERROR);

    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.server_port = APP_CONFIG_HTTP_PORT;
    cfg.stack_size = 6144;
    cfg.max_uri_handlers = 24;
    cfg.max_open_sockets = 6;
    cfg.lru_purge_enable = true;

    ESP_RETURN_ON_ERROR(httpd_start(&s_server, &cfg), TAG, "httpd_start failed");

    const httpd_uri_t uris[] = {
        { .uri = "/",                         .method = HTTP_GET,  .handler = handle_index },
        { .uri = "/api/status",               .method = HTTP_GET,  .handler = handle_api_status },
        { .uri = "/api/wifi",                 .method = HTTP_GET,  .handler = handle_api_wifi_list },
        { .uri = "/api/wifi/scan",            .method = HTTP_GET,  .handler = handle_api_wifi_scan_get },
        { .uri = "/api/wifi/scan",            .method = HTTP_POST, .handler = handle_api_wifi_scan_post },
        { .uri = "/api/wifi/add",             .method = HTTP_POST, .handler = handle_api_wifi_add },
        { .uri = "/api/wifi/del",             .method = HTTP_POST, .handler = handle_api_wifi_del },
        { .uri = "/api/wifi/connect",         .method = HTTP_POST, .handler = handle_api_wifi_connect },
        { .uri = "/api/mode",                 .method = HTTP_POST, .handler = handle_api_mode },
        { .uri = "/api/scan",                 .method = HTTP_POST, .handler = handle_api_scan },
        { .uri = "/api/reboot",               .method = HTTP_POST, .handler = handle_api_reboot },
        /* Captive Portal OS probe endpoints (Android, iOS/macOS, Windows) */
        { .uri = "/generate_204",             .method = HTTP_GET,  .handler = handle_captive_probe },
        { .uri = "/gen_204",                  .method = HTTP_GET,  .handler = handle_captive_probe },
        { .uri = "/hotspot-detect.html",      .method = HTTP_GET,  .handler = handle_captive_probe },
        { .uri = "/library/test/success.html",.method = HTTP_GET,  .handler = handle_captive_probe },
        { .uri = "/connecttest.txt",          .method = HTTP_GET,  .handler = handle_captive_probe },
        { .uri = "/ncsi.txt",                 .method = HTTP_GET,  .handler = handle_captive_probe },
        { .uri = "/fwlink",                   .method = HTTP_GET,  .handler = handle_captive_probe },
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        (void)httpd_register_uri_handler(s_server, &uris[i]);
    }
    (void)httpd_register_err_handler(s_server, HTTPD_404_NOT_FOUND, handle_http_404);

    ESP_LOGI(TAG, "HTTP config + Captive Portal server listening on port %d", APP_CONFIG_HTTP_PORT);
    return ESP_OK;
}

void config_server_stop(void)
{
    if (s_server != NULL) {
        (void)httpd_stop(s_server);
        s_server = NULL;
    }
}
