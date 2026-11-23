#include "wifi_hid_bridge.h"
#include "app_types.h"
#include "uhid_proto.h"
#include "ui_screen.h"

#include <errno.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_check.h"
#include "esp_log.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "lwip/tcp.h"

static const char *TAG = "wifi_hid";

#define WIFI_HID_TX_QUEUE_DEPTH     16
#define WIFI_HID_MAX_REPORT_BYTES   128

typedef struct {
    uint8_t iface;
    uint16_t len;
    uint8_t data[WIFI_HID_MAX_REPORT_BYTES];
} hid_tx_item_t;

static SemaphoreHandle_t s_tx_mutex = NULL;
static QueueHandle_t s_tx_queue = NULL;
static TaskHandle_t s_task = NULL;
static TaskHandle_t s_tx_task = NULL;
static volatile bool s_running = false;
static volatile int s_listen_sock = -1;
static volatile int s_client_sock = -1;

static void put_le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
}

static void put_le32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFU);
    p[1] = (uint8_t)((v >> 8) & 0xFFU);
    p[2] = (uint8_t)((v >> 16) & 0xFFU);
    p[3] = (uint8_t)((v >> 24) & 0xFFU);
}

static uint32_t get_le32(const uint8_t *p)
{
    return (uint32_t)p[0] |
           ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

typedef struct {
    bool connected;
    const char *ip;
} client_ui_ctx_t;

static void client_ui_mutator(app_status_t *st, void *ctx)
{
    const client_ui_ctx_t *c = (const client_ui_ctx_t *)ctx;
    st->bridge_client_connected = c->connected;
    if (c->ip != NULL) {
        strlcpy(st->bridge_client_ip, c->ip, sizeof(st->bridge_client_ip));
    } else {
        st->bridge_client_ip[0] = '\0';
    }
}

static void set_client_ui(bool connected, const char *ip)
{
    client_ui_ctx_t ctx = { .connected = connected, .ip = ip };
    ui_screen_update(client_ui_mutator, &ctx);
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

static bool send_frame(uhid_msg_type_t type, const uint8_t *payload, size_t len)
{
    if (s_tx_mutex == NULL) return false;
    xSemaphoreTake(s_tx_mutex, portMAX_DELAY);
    int sock = s_client_sock;
    if (sock < 0) {
        xSemaphoreGive(s_tx_mutex);
        return false;
    }

    uint8_t hdr[UHID_PROTO_HEADER_SIZE];
    hdr[0] = UHID_PROTO_MAGIC_0;
    hdr[1] = UHID_PROTO_MAGIC_1;
    hdr[2] = UHID_PROTO_VERSION;
    hdr[3] = (uint8_t)type;
    put_le32(&hdr[4], (uint32_t)len);

    bool ok = send_all(sock, hdr, sizeof(hdr));
    if (ok && len > 0 && payload != NULL) {
        ok = send_all(sock, payload, len);
    }
    if (!ok) {
        shutdown(sock, SHUT_RDWR);
    }
    xSemaphoreGive(s_tx_mutex);
    return ok;
}

static void send_attach_for_info(const usb_hid_iface_info_t *info)
{
    if (info == NULL) return;
    size_t nlen = strlen(info->product);
    if (nlen > 63) nlen = 63;
    const size_t total = 1 + 2 + 2 + 2 + 1 + nlen + 2 + info->rdesc_len;
    if (total > UHID_PROTO_MAX_PAYLOAD) {
        return;
    }
    uint8_t *buf = malloc(total);
    if (buf == NULL) {
        return;
    }
    size_t off = 0;
    buf[off++] = info->iface_num;
    put_le16(&buf[off], info->vid); off += 2;
    put_le16(&buf[off], info->pid); off += 2;
    put_le16(&buf[off], info->bcd_device); off += 2;
    buf[off++] = (uint8_t)nlen;
    if (nlen > 0) {
        memcpy(&buf[off], info->product, nlen);
        off += nlen;
    }
    put_le16(&buf[off], info->rdesc_len); off += 2;
    if (info->rdesc_len > 0) {
        memcpy(&buf[off], info->rdesc, info->rdesc_len);
        off += info->rdesc_len;
    }

    (void)send_frame(UHID_MSG_DEV_ATTACH, buf, off);
    free(buf);
}

static void replay_cb(const usb_hid_iface_info_t *info, void *ctx)
{
    (void)ctx;
    send_attach_for_info(info);
}

static void handle_client_msg(uint8_t msg_type, const uint8_t *payload, size_t len)
{
    switch (msg_type) {
    case UHID_MSG_OUTPUT_REPORT:
        if (len >= 3) {
            uint8_t iface = payload[0];
            uint8_t rtype = payload[1];
            uint8_t rnum  = payload[2];
            (void)usb_host_mgr_hid_set_report(iface, rtype, rnum, payload + 3, len - 3);
        }
        break;

    case UHID_MSG_GET_REPORT_REQ:
        if (len >= 7) {
            uint8_t iface = payload[0];
            uint32_t req_id = get_le32(&payload[1]);
            uint8_t rnum = payload[5];
            uint8_t rtype = payload[6];

            uint8_t rsp[7 + 256];
            size_t got = 0;
            esp_err_t err = usb_host_mgr_hid_get_report(iface, rtype, rnum,
                                                        rsp + 7, 256, &got);
            rsp[0] = iface;
            put_le32(&rsp[1], req_id);
            put_le16(&rsp[5], (err == ESP_OK) ? 0 : 5 /* EIO */);
            (void)send_frame(UHID_MSG_GET_REPORT_RSP, rsp, 7 + ((err == ESP_OK) ? got : 0));
        }
        break;

    case UHID_MSG_PING:
        if (len >= 4) {
            (void)send_frame(UHID_MSG_PONG, payload, 4);
        }
        break;

    default:
        break;
    }
}

static void wifi_hid_server_task(void *arg)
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
    addr.sin_port = htons(APP_WIFI_HID_TCP_PORT);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);

    if (bind(lsock, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(lsock, 2) != 0) {
        ESP_LOGE(TAG, "bind/listen port %d failed: errno=%d", APP_WIFI_HID_TCP_PORT, errno);
        close(lsock);
        s_running = false;
        s_task = NULL;
        vTaskDelete(NULL);
        return;
    }
    s_listen_sock = lsock;
    ESP_LOGI(TAG, "Wi-Fi HID bridge listening on TCP %d", APP_WIFI_HID_TCP_PORT);

    uint8_t *rx_buf = malloc(UHID_PROTO_MAX_PAYLOAD);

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
        struct timeval rcv_tv = { .tv_sec = 10, .tv_usec = 0 };
        setsockopt(csock, SOL_SOCKET, SO_RCVTIMEO, &rcv_tv, sizeof(rcv_tv));
        struct timeval snd_tv = { .tv_sec = 2, .tv_usec = 0 };
        setsockopt(csock, SOL_SOCKET, SO_SNDTIMEO, &snd_tv, sizeof(snd_tv));

        char peer_ip[20] = "";
        inet_ntop(AF_INET, &peer.sin_addr, peer_ip, sizeof(peer_ip));
        ESP_LOGI(TAG, "HID host client connected: %s", peer_ip);

        xSemaphoreTake(s_tx_mutex, portMAX_DELAY);
        s_client_sock = csock;
        xSemaphoreGive(s_tx_mutex);
        set_client_ui(true, peer_ip);

        /* Immediately advertise all already-attached USB HID interfaces */
        usb_host_mgr_hid_replay_attached(replay_cb, NULL);

        while (s_running) {
            uint8_t hdr[UHID_PROTO_HEADER_SIZE];
            if (!recv_exact(csock, hdr, sizeof(hdr))) {
                break;
            }
            if (hdr[0] != UHID_PROTO_MAGIC_0 || hdr[1] != UHID_PROTO_MAGIC_1 ||
                hdr[2] != UHID_PROTO_VERSION) {
                ESP_LOGW(TAG, "Bad UHID frame header from %s", peer_ip);
                break;
            }
            uint32_t plen = get_le32(&hdr[4]);
            if (plen > UHID_PROTO_MAX_PAYLOAD || rx_buf == NULL) {
                break;
            }
            if (plen > 0 && !recv_exact(csock, rx_buf, plen)) {
                break;
            }
            handle_client_msg(hdr[3], rx_buf, plen);
        }

        xSemaphoreTake(s_tx_mutex, portMAX_DELAY);
        s_client_sock = -1;
        close(csock);
        xSemaphoreGive(s_tx_mutex);
        set_client_ui(false, "");
        ESP_LOGI(TAG, "HID host client disconnected: %s", peer_ip);
    }

    free(rx_buf);
    close(lsock);
    s_listen_sock = -1;
    s_task = NULL;
    vTaskDelete(NULL);
}

static void wifi_hid_tx_task(void *arg)
{
    (void)arg;
    hid_tx_item_t item;
    uint8_t frame_payload[1 + WIFI_HID_MAX_REPORT_BYTES];

    while (s_running) {
        if (xQueueReceive(s_tx_queue, &item, pdMS_TO_TICKS(100)) != pdTRUE) {
            continue;
        }
        if (s_client_sock < 0 || item.len == 0 || item.len > WIFI_HID_MAX_REPORT_BYTES) {
            continue;
        }
        frame_payload[0] = item.iface;
        memcpy(frame_payload + 1, item.data, item.len);
        (void)send_frame(UHID_MSG_INPUT_REPORT, frame_payload, 1 + item.len);
    }

    s_tx_task = NULL;
    vTaskDelete(NULL);
}

esp_err_t wifi_hid_bridge_start(void)
{
    if (s_running) {
        return ESP_OK;
    }
    if (s_tx_mutex == NULL) {
        s_tx_mutex = xSemaphoreCreateMutex();
        ESP_RETURN_ON_FALSE(s_tx_mutex != NULL, ESP_ERR_NO_MEM, TAG, "mutex alloc failed");
    }
    if (s_tx_queue == NULL) {
        s_tx_queue = xQueueCreate(WIFI_HID_TX_QUEUE_DEPTH, sizeof(hid_tx_item_t));
        ESP_RETURN_ON_FALSE(s_tx_queue != NULL, ESP_ERR_NO_MEM, TAG, "tx queue alloc failed");
    }
    xQueueReset(s_tx_queue);
    s_running = true;
    BaseType_t ok1 = xTaskCreate(wifi_hid_server_task, "wifi_hid", 5120, NULL, 7, &s_task);
    BaseType_t ok2 = xTaskCreate(wifi_hid_tx_task, "wifi_hid_tx", 3072, NULL, 7, &s_tx_task);
    if (ok1 != pdPASS || ok2 != pdPASS) {
        wifi_hid_bridge_stop();
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void wifi_hid_bridge_stop(void)
{
    if (!s_running) {
        return;
    }
    s_running = false;
    if (s_client_sock >= 0) {
        shutdown(s_client_sock, SHUT_RDWR);
    }
    if (s_listen_sock >= 0) {
        shutdown(s_listen_sock, SHUT_RDWR);
        close(s_listen_sock);
        s_listen_sock = -1;
    }
    for (int i = 0; i < 40 && (s_task != NULL || s_tx_task != NULL); i++) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    set_client_ui(false, "");
}

bool wifi_hid_bridge_has_client(void)
{
    return (s_client_sock >= 0);
}

void wifi_hid_bridge_on_attach(const usb_hid_iface_info_t *info)
{
    if (s_client_sock >= 0) {
        send_attach_for_info(info);
    }
}

void wifi_hid_bridge_on_detach(uint8_t iface_num)
{
    if (s_client_sock >= 0) {
        (void)send_frame(UHID_MSG_DEV_DETACH, &iface_num, 1);
    }
}

void wifi_hid_bridge_on_report(uint8_t iface_num, const uint8_t *data, size_t len)
{
    if (s_client_sock < 0 || s_tx_queue == NULL || data == NULL ||
        len == 0 || len > WIFI_HID_MAX_REPORT_BYTES) {
        return;
    }
    hid_tx_item_t item;
    item.iface = iface_num;
    item.len = (uint16_t)len;
    memcpy(item.data, data, len);

    /* Never block USB Host event pump; drop oldest stale report if queue is full */
    if (xQueueSend(s_tx_queue, &item, 0) != pdTRUE) {
        hid_tx_item_t dropped;
        (void)xQueueReceive(s_tx_queue, &dropped, 0);
        (void)xQueueSend(s_tx_queue, &item, 0);
    }
}
