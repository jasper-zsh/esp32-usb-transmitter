#include "dns_portal.h"

#include <string.h>

#define DNS_HEADER_LEN  12U
#define DNS_TYPE_A      1U
#define DNS_TYPE_ANY    255U
#define DNS_CLASS_IN    1U
#define DNS_ANSWER_LEN  16U

static bool dns_skip_name(const uint8_t *pkt, size_t len, size_t *inout_off)
{
    size_t pos = *inout_off;
    unsigned guard = 0;

    while (pos < len && guard++ < 128U) {
        const uint8_t lab = pkt[pos];
        if (lab == 0U) {
            pos++;
            *inout_off = pos;
            return true;
        }
        if ((lab & 0xC0U) == 0xC0U) {
            if (pos + 2U > len) {
                return false;
            }
            pos += 2U;
            *inout_off = pos;
            return true;
        }
        if (lab > 63U || pos + 1U + lab > len) {
            return false;
        }
        pos += 1U + lab;
    }
    return false;
}

int dns_portal_build_reply(const uint8_t *req, size_t req_len,
                           const uint8_t ipv4[4],
                           uint8_t *rsp, size_t rsp_cap)
{
    if (req == NULL || ipv4 == NULL || rsp == NULL || req_len < DNS_HEADER_LEN || rsp_cap < DNS_HEADER_LEN) {
        return -1;
    }

    const uint16_t id = (uint16_t)(((uint16_t)req[0] << 8) | req[1]);
    const uint16_t flags_in = (uint16_t)(((uint16_t)req[2] << 8) | req[3]);
    const uint16_t qdcount = (uint16_t)(((uint16_t)req[4] << 8) | req[5]);

    /* Ignore responses (QR=1), non-standard opcodes, or empty questions */
    if ((flags_in & 0x8000U) != 0U || (flags_in & 0x7800U) != 0U || qdcount == 0U) {
        return -1;
    }

    size_t pos = DNS_HEADER_LEN;
    uint16_t first_qtype = 0;
    uint16_t first_qclass = 0;

    for (uint16_t qi = 0; qi < qdcount; qi++) {
        if (!dns_skip_name(req, req_len, &pos)) {
            return -1;
        }
        if (pos + 4U > req_len) {
            return -1;
        }
        if (qi == 0U) {
            first_qtype = (uint16_t)(((uint16_t)req[pos] << 8) | req[pos + 1U]);
            first_qclass = (uint16_t)(((uint16_t)req[pos + 2U] << 8) | req[pos + 3U]);
        }
        pos += 4U;
    }

    const size_t qsec_end = pos;
    if (first_qclass != DNS_CLASS_IN) {
        return -1;
    }

    const uint16_t rsp_flags = (uint16_t)(0x8000U | 0x0400U | (flags_in & 0x0100U)); /* QR=1, AA=1, copy RD */

    /* Non-A queries (e.g. AAAA, HTTPS/SVCB): return clean NOERROR empty answer */
    if (first_qtype != DNS_TYPE_A && first_qtype != DNS_TYPE_ANY) {
        if (qsec_end > rsp_cap) {
            return -1;
        }
        memcpy(rsp, req, qsec_end);
        rsp[0] = (uint8_t)(id >> 8);
        rsp[1] = (uint8_t)(id & 0xFFU);
        rsp[2] = (uint8_t)(rsp_flags >> 8);
        rsp[3] = (uint8_t)(rsp_flags & 0xFFU);
        rsp[4] = req[4];
        rsp[5] = req[5];
        rsp[6] = 0;
        rsp[7] = 0;
        rsp[8] = 0;
        rsp[9] = 0;
        rsp[10] = 0;
        rsp[11] = 0;
        return (int)qsec_end;
    }

    const size_t total = qsec_end + DNS_ANSWER_LEN;
    if (total > rsp_cap) {
        return -1;
    }

    memcpy(rsp, req, qsec_end);
    rsp[0] = (uint8_t)(id >> 8);
    rsp[1] = (uint8_t)(id & 0xFFU);
    rsp[2] = (uint8_t)(rsp_flags >> 8);
    rsp[3] = (uint8_t)(rsp_flags & 0xFFU);
    rsp[4] = req[4];
    rsp[5] = req[5];
    rsp[6] = 0;
    rsp[7] = 1; /* ANCOUNT = 1 */
    rsp[8] = 0;
    rsp[9] = 0;
    rsp[10] = 0;
    rsp[11] = 0;

    size_t o = qsec_end;
    rsp[o++] = 0xC0; /* Compression pointer to offset 12 (first QNAME) */
    rsp[o++] = 0x0C;
    rsp[o++] = 0x00;
    rsp[o++] = 0x01; /* TYPE = A */
    rsp[o++] = 0x00;
    rsp[o++] = 0x01; /* CLASS = IN */
    rsp[o++] = 0x00;
    rsp[o++] = 0x00;
    rsp[o++] = 0x00;
    rsp[o++] = 60;   /* TTL = 60s */
    rsp[o++] = 0x00;
    rsp[o++] = 0x04; /* RDLENGTH = 4 */
    rsp[o++] = ipv4[0];
    rsp[o++] = ipv4[1];
    rsp[o++] = ipv4[2];
    rsp[o++] = ipv4[3];

    return (int)total;
}

#ifdef ESP_PLATFORM

#include <errno.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_check.h"
#include "esp_log.h"
#include "lwip/sockets.h"

#define DNS_PORT        53
#define DNS_MAX_PKT     512
#define DNS_TASK_STACK  4096
#define DNS_TASK_PRIO   4

static const char *TAG = "dns_portal";

static volatile bool s_running = false;
static TaskHandle_t s_task = NULL;
static SemaphoreHandle_t s_done_sem = NULL;
static uint8_t s_ipv4[4] = {192, 168, 4, 1};

static void dns_portal_task(void *arg)
{
    (void)arg;
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
    if (sock < 0) {
        ESP_LOGE(TAG, "socket() failed: errno=%d", errno);
        goto exit;
    }

    int reuse = 1;
    (void)setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

    struct sockaddr_in bind_addr;
    memset(&bind_addr, 0, sizeof(bind_addr));
    bind_addr.sin_family = AF_INET;
    bind_addr.sin_port = htons(DNS_PORT);
    bind_addr.sin_addr.s_addr = htonl(INADDR_ANY);

    if (bind(sock, (struct sockaddr *)&bind_addr, sizeof(bind_addr)) != 0) {
        ESP_LOGE(TAG, "bind(:%d) failed: errno=%d", DNS_PORT, errno);
        close(sock);
        goto exit;
    }

    ESP_LOGI(TAG, "Captive Portal DNS listening on UDP/%d -> %u.%u.%u.%u",
             DNS_PORT, s_ipv4[0], s_ipv4[1], s_ipv4[2], s_ipv4[3]);

    uint8_t rx[DNS_MAX_PKT];
    uint8_t tx[DNS_MAX_PKT];

    while (s_running) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(sock, &rfds);
        struct timeval tv = {
            .tv_sec = 0,
            .tv_usec = 200 * 1000,
        };
        int ready = select(sock + 1, &rfds, NULL, NULL, &tv);
        if (ready < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (ready == 0 || !s_running) {
            continue;
        }

        struct sockaddr_in from;
        socklen_t fromlen = sizeof(from);
        memset(&from, 0, sizeof(from));
        ssize_t n = recvfrom(sock, rx, sizeof(rx), 0, (struct sockaddr *)&from, &fromlen);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        int reply_len = dns_portal_build_reply(rx, (size_t)n, s_ipv4, tx, sizeof(tx));
        if (reply_len > 0) {
            (void)sendto(sock, tx, (size_t)reply_len, 0, (struct sockaddr *)&from, fromlen);
        }
    }

    close(sock);
    ESP_LOGI(TAG, "Captive Portal DNS stopped");

exit:
    s_running = false;
    s_task = NULL;
    if (s_done_sem != NULL) {
        xSemaphoreGive(s_done_sem);
    }
    vTaskDelete(NULL);
}

esp_err_t dns_portal_start(const uint8_t ipv4[4])
{
    ESP_RETURN_ON_FALSE(ipv4 != NULL, ESP_ERR_INVALID_ARG, TAG, "null ipv4");
    if (s_running) {
        memcpy(s_ipv4, ipv4, sizeof(s_ipv4));
        return ESP_OK;
    }

    if (s_done_sem == NULL) {
        s_done_sem = xSemaphoreCreateBinary();
        ESP_RETURN_ON_FALSE(s_done_sem != NULL, ESP_ERR_NO_MEM, TAG, "sem alloc failed");
    } else {
        (void)xSemaphoreTake(s_done_sem, 0);
    }

    memcpy(s_ipv4, ipv4, sizeof(s_ipv4));
    s_running = true;

    BaseType_t ok = xTaskCreate(dns_portal_task, "dns_portal", DNS_TASK_STACK,
                                NULL, DNS_TASK_PRIO, &s_task);
    if (ok != pdPASS) {
        s_running = false;
        s_task = NULL;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void dns_portal_stop(void)
{
    if (!s_running && s_task == NULL) {
        return;
    }
    s_running = false;
    if (s_done_sem != NULL) {
        (void)xSemaphoreTake(s_done_sem, pdMS_TO_TICKS(1500));
    }
}

bool dns_portal_is_running(void)
{
    return s_running;
}

#endif /* ESP_PLATFORM */
