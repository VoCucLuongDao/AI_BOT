#include "ai_bot_dns.h"

#include <errno.h>
#include <string.h>

#include <esp_log.h>
#include <esp_netif.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <lwip/inet.h>
#include <lwip/sockets.h>

namespace {

const char* TAG = "ai_bot_dns";

constexpr uint16_t kDnsPort = 53;
constexpr size_t kPacketSize = 512;
constexpr uint32_t kTtlSeconds = 60;
constexpr int64_t kIpRefreshUs = 5 * 1000 * 1000;

int g_sock = -1;
TaskHandle_t g_task = nullptr;
uint32_t g_answer_ip = 0;          /* network byte order */
int64_t g_ip_checked_us = 0;

/* IP cua SoftAP (192.168.4.1). Doc tu netif de dung neu nguoi dung doi
 * AP config; fallback hang so khi netif chua san sang. */
uint32_t ReadApIp() {
    esp_netif_t* ap = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
    esp_netif_ip_info_t info = {};
    if (ap != nullptr && esp_netif_get_ip_info(ap, &info) == ESP_OK &&
        info.ip.addr != 0) {
        return info.ip.addr;
    }
    return htonl(0xC0A80401u);   /* 192.168.4.1 */
}

uint32_t CurrentAnswerIp() {
    int64_t now = esp_timer_get_time();
    if (g_answer_ip == 0 || now - g_ip_checked_us > kIpRefreshUs) {
        g_answer_ip = ReadApIp();
        g_ip_checked_us = now;
    }
    return g_answer_ip;
}

bool EqualsLen(const char* name, size_t len, const char* literal) {
    return strlen(literal) == len && memcmp(name, literal, len) == 0;
}

bool IsOurName(const char* name) {
    size_t len = strlen(name);
    /* Bo dau cham cuoi cua FQDN ("ai_bot.local.") */
    while (len > 0 && name[len - 1] == '.') {
        --len;
    }
    return EqualsLen(name, len, "ai_bot.local") ||
           EqualsLen(name, len, "ai_bot") ||
           EqualsLen(name, len, "aibot.local") ||
           EqualsLen(name, len, "aibot");
}

/* Doc QNAME (khong ho tro compression pointer trong cau hoi) va ha chu
 * thanh chu thuong. Tra ve offset ngay sau byte 0 ket thuc ten. */
bool ParseName(const uint8_t* pkt, size_t len, size_t pos, char* out,
               size_t out_size, size_t* name_end) {
    size_t written = 0;
    size_t cur = pos;
    bool first_label = true;
    for (;;) {
        if (cur >= len) {
            return false;
        }
        uint8_t label_len = pkt[cur];
        if ((label_len & 0xC0) != 0) {
            return false;   /* pointer: khong gap trong question thuc te */
        }
        ++cur;
        if (label_len == 0) {
            break;
        }
        if (cur + label_len > len) {
            return false;
        }
        if (!first_label) {
            if (written + 1 >= out_size) {
                return false;
            }
            out[written++] = '.';
        }
        for (uint8_t i = 0; i < label_len; ++i) {
            if (written + 1 >= out_size) {
                return false;
            }
            char c = static_cast<char>(pkt[cur + i]);
            if (c >= 'A' && c <= 'Z') {
                c = static_cast<char>(c - 'A' + 'a');
            }
            out[written++] = c;
        }
        cur += label_len;
        first_label = false;
    }
    out[written] = '\0';
    *name_end = cur;
    return true;
}

/* Tra ve do dai response, 0 = bo qua goi tin. */
size_t BuildResponse(const uint8_t* req, size_t req_len, uint8_t* out,
                     size_t out_size) {
    if (req_len < 12 || out_size < 12) {
        return 0;
    }
    if (req[4] != 0 || req[5] != 1) {
        return 0;   /* chi xu ly dung 1 question */
    }
    char qname[128];
    size_t name_end = 0;
    if (!ParseName(req, req_len, 12, qname, sizeof(qname), &name_end)) {
        return 0;
    }
    if (name_end + 4 > req_len) {
        return 0;
    }
    const uint16_t qtype = static_cast<uint16_t>((req[name_end] << 8) |
                                                 req[name_end + 1]);
    const uint16_t qclass = static_cast<uint16_t>((req[name_end + 2] << 8) |
                                                  req[name_end + 3]);
    if (qclass != 1 && qclass != 255) {   /* IN / ANY */
        return 0;
    }

    const size_t question_len = name_end + 4 - 12;
    const bool our_name = IsOurName(qname);
    /* Chi tra A record; AAAA/khac -> NOERROR + 0 answer (NODATA) de client
     * khong ket luan ten khong ton tai. */
    const bool want_a = (qtype == 1 || qtype == 255);
    const size_t answer_len = (our_name && want_a) ? 16 : 0;
    if (out_size < 12 + question_len + answer_len) {
        return 0;
    }

    memcpy(out, req, 12);
    /* QR=1, AA=1, giu opcode (bit 3-6) va RD (bit 0) cua cau hoi. */
    out[2] = static_cast<uint8_t>(0x84 | (req[2] & 0x79));
    out[3] = our_name ? 0x00 : 0x03;                        /* NOERROR / NXDOMAIN */
    out[4] = 0x00;
    out[5] = 0x01;                                          /* QDCOUNT = 1 */
    out[6] = 0x00;
    out[7] = static_cast<uint8_t>(answer_len != 0 ? 1 : 0); /* ANCOUNT */
    out[8] = 0x00;
    out[9] = 0x00;                                          /* NSCOUNT */
    out[10] = 0x00;
    out[11] = 0x00;                                         /* ARCOUNT */

    memcpy(out + 12, req + 12, question_len);
    size_t pos = 12 + question_len;
    if (answer_len == 0) {
        return pos;
    }

    out[pos++] = 0xC0;   /* ten = pointer toi offset 12 */
    out[pos++] = 0x0C;
    out[pos++] = 0x00;   /* TYPE = A */
    out[pos++] = 0x01;
    out[pos++] = 0x00;   /* CLASS = IN */
    out[pos++] = 0x01;
    out[pos++] = 0x00;   /* TTL */
    out[pos++] = 0x00;
    out[pos++] = 0x00;
    out[pos++] = static_cast<uint8_t>(kTtlSeconds);
    out[pos++] = 0x00;   /* RDLENGTH = 4 */
    out[pos++] = 0x04;
    const uint32_t ip = CurrentAnswerIp();
    memcpy(out + pos, &ip, 4);
    pos += 4;
    return pos;
}

void DnsTask(void*) {
    uint8_t req[kPacketSize];
    uint8_t resp[kPacketSize];

    while (g_sock >= 0) {
        sockaddr_in from = {};
        socklen_t from_len = sizeof(from);
        int received = recvfrom(g_sock, req, sizeof(req), 0,
                                reinterpret_cast<sockaddr*>(&from), &from_len);
        if (received <= 0) {
            if (g_sock < 0) {
                break;   /* Stop() da dong socket */
            }
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        size_t resp_len = BuildResponse(req, static_cast<size_t>(received),
                                        resp, sizeof(resp));
        if (resp_len == 0) {
            continue;
        }
        sendto(g_sock, resp, resp_len, 0,
               reinterpret_cast<sockaddr*>(&from), from_len);
    }

    ESP_LOGI(TAG, "DNS server dung");
    g_task = nullptr;
    vTaskDelete(nullptr);
}

}  // namespace

namespace ai_bot_dns {

esp_err_t Start() {
    if (g_sock >= 0) {
        return ESP_OK;
    }

    g_answer_ip = ReadApIp();
    g_ip_checked_us = esp_timer_get_time();

    g_sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (g_sock < 0) {
        ESP_LOGE(TAG, "socket UDP loi: errno=%d", errno);
        return ESP_FAIL;
    }
    int reuse = 1;
    setsockopt(g_sock, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    /* Timeout de task tu thoat khi Stop() dong socket (lwIP khong danh thuc
     * recvfrom dang block bang close tu task khac mot cach chac chan). */
    struct timeval tv = {};
    tv.tv_sec = 1;
    setsockopt(g_sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    sockaddr_in addr = {};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(kDnsPort);
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(g_sock, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
        ESP_LOGW(TAG, "bind UDP:53 loi errno=%d (bo qua DNS noi bo)", errno);
        close(g_sock);
        g_sock = -1;
        return ESP_FAIL;
    }

    if (xTaskCreate(DnsTask, "ai_bot_dns", 4096, nullptr, 2, &g_task) != pdPASS) {
        ESP_LOGE(TAG, "tao task DNS loi");
        close(g_sock);
        g_sock = -1;
        g_task = nullptr;
        return ESP_ERR_NO_MEM;
    }

    const uint8_t* ip = reinterpret_cast<const uint8_t*>(&g_answer_ip);
    ESP_LOGI(TAG,
             "DNS noi bo: ai_bot.local/aibot.local -> %u.%u.%u.%u (AP AI_BOT)",
             ip[0], ip[1], ip[2], ip[3]);
    return ESP_OK;
}

void Stop() {
    if (g_sock < 0) {
        return;
    }
    const int sock = g_sock;
    g_sock = -1;
    shutdown(sock, SHUT_RDWR);
    close(sock);
}

}  // namespace ai_bot_dns
