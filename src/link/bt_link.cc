#include "bt_link.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>

#include <esp_event.h>
#include <esp_log.h>
#include <esp_netif.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <lwip/inet.h>
#include <lwip/sockets.h>

#include "uart_console.h"
#include "s3_pcm_streamer.h"

#define TAG "BtLink"

namespace {

constexpr int kQueueLen = 8;
constexpr int kStatusQueueLen = 24;
constexpr int kCommandRetryGapMs = 500;
constexpr int64_t kCommandRetryWindowUs = 6500 * 1000;
constexpr int64_t kReplyTimeoutUs = 8 * 1000 * 1000;
constexpr int64_t kRemoteBusyTimeoutUs = 60 * 1000 * 1000;

QueueHandle_t g_tx_queue;
QueueHandle_t g_rx_queue;
QueueHandle_t g_cm02_event_queue;
TaskHandle_t g_task;
TaskHandle_t g_server_task;
SemaphoreHandle_t g_socket_mutex;

volatile bool g_wifi_started;
volatile bool g_ap_started;
volatile bool g_ready;
volatile bool g_heard_wroom;
volatile bool g_cm02_workflow_active;
volatile bool g_wroom_busy;
volatile bool g_pending_reply;
volatile int64_t g_last_rx_us;
volatile int64_t g_remote_busy_since_us;
volatile uint8_t g_wroom_busy_seq;
volatile uint8_t g_pending_seq;
volatile bool g_opus_a2dp_ready;   /* WROOM bao A2DP da stream that */
volatile bool g_a2dp_connected;    /* WROOM broadcast 'a2dp: da ket noi/ngat' */
volatile bool g_devices_list_done; /* WROOM da in xong device list ('devices') */
volatile uint32_t g_conn_epoch;    /* dem lan WROOM TCP connect thanh cong */
uint8_t g_seq;
int g_client_socket = -1;
int g_udp_socket = -1;                 /* UDP send OPUS_DATA toi WROOM */
sockaddr_in g_udp_peer{};              /* IP WROOM (tu TCP peer) + port co dinh */
volatile bool g_udp_ready;
char g_pending_command[BT_LINK_TEXT_LEN];
int64_t g_pending_us;
int64_t g_pending_timeout_us;
int64_t g_last_command_tx_us;
esp_netif_t* g_ap_netif;
esp_event_handler_instance_t g_wifi_event_instance;

int64_t TimeoutForCommand(const char* command) {
    /* Quet BT tren WROOM (cm01, ~13-40s + ghi NVS), connect = toi da 3 lan
     * thu x 15s -> can cua so rong de khong bao "khong nhan duoc phan hoi"
     * giua chung (lenh van chay xong, chi la pending flag bi clear som). */
    if (std::strncmp(command, "connect ", 8) == 0 ||
        std::strncmp(command, "cm01", 4) == 0) {
        return 60 * 1000 * 1000;
    }
    if (std::strcmp(command, "list") == 0 || std::strcmp(command, "devices") == 0) {
        return 10 * 1000 * 1000;
    }
    return kReplyTimeoutUs;
}

void CopyText(char* dst, size_t len, const char* src) {
    std::snprintf(dst, len, "%s", src != nullptr ? src : "");
    size_t n = std::strlen(dst);
    while (n > 0 && (dst[n - 1] == '\r' || dst[n - 1] == '\n')) {
        dst[--n] = '\0';
    }
}

bool SendAll(int socket, const void* data, size_t len) {
    const auto* bytes = static_cast<const uint8_t*>(data);
    size_t sent = 0;
    while (sent < len) {
        int ret = send(socket, bytes + sent, len - sent, 0);
        if (ret <= 0) {
            ESP_LOGW(TAG, "send() failed: errno=%d (%s)", errno,
                     ret < 0 ? strerror(errno) : "closed");
            return false;
        }
        sent += static_cast<size_t>(ret);
    }
    return true;
}

/* OPUS_DATA la real-time 50 goi/s: WROOM ban A2DP/BT encode co the khong
 * doc TCP kip -> cua so receive day -> send() blocking giu socket mutex
 * toi da 8s -> toan bo stream dung hang -> audio giat hang giay (da gap:
 * 'goi' dung yen 2-4s, ring WROOM=0). MSG_DONTWAIT tren lwIP la
 * all-or-nothing cho goi 518B -> khong pha framing fixed-record cua
 * WROOM. Nhung drop ngay moi EAGAIN = mat frame 20ms = van nghe giat.
 * => Cho socket writable toi da ~120ms (select) roi moi drop: jitter
 * ngan duoc hap thu (frame tre chu khong mat), chi frame bi mat khi
 * WROOM nghen that su. Partial send (hiem) van hoan tat bang SendAll. */
bool SendOpusDataNb(int socket, const bt_link_packet_t& pkt) {
    static int s_nb_drops = 0;
    /* KHONG dung select() cho socket writable: lwIP select() tung panic
     * tcpip thread (LoadProhibited, select_cb_list hong) - xem comment
     * trong BtLinkServerTask. Retry MSG_DONTWAIT + vTaskDelay(10ms):
     * 12 lan ~ 120 ms, tuong duong ngan sach cho cu cua select cu. */
    for (int attempt = 0; attempt < 12; ++attempt) {
        const int ret = send(socket, &pkt, sizeof(pkt), MSG_DONTWAIT);
        if (ret == static_cast<int>(sizeof(pkt))) {
            return true;
        }
        if (ret < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        if (ret < 0) {
            ESP_LOGW(TAG, "OPUS_DATA send loi: errno=%d (%s)", errno,
                     strerror(errno));
            return false;
        }
        /* Partial write: gui not phan con lai (blocking, rat hiem). */
        return SendAll(socket,
                       reinterpret_cast<const uint8_t*>(&pkt) + ret,
                       sizeof(pkt) - static_cast<size_t>(ret));
    }
    if (++s_nb_drops % 50 == 1) {
        ESP_LOGW(TAG, "OPUS_DATA drop: TCP window day (%d goi)", s_nb_drops);
    }
    return true;    /* bo frame, khong huy stream */
}

bool SendPacket(uint8_t type, uint8_t seq, const char* text) {
    if (!g_ready || g_socket_mutex == nullptr) {
        return false;
    }
    bt_link_packet_t pkt{};
    pkt.magic = BT_LINK_MAGIC;
    pkt.version = BT_LINK_VERSION;
    pkt.type = type;
    pkt.seq = seq;
    CopyText(pkt.data.text, sizeof(pkt.data.text), text);
    pkt.length = static_cast<uint16_t>(std::strlen(pkt.data.text) + 1);

    xSemaphoreTake(g_socket_mutex, portMAX_DELAY);
    const int socket = g_client_socket;
    const bool sent = socket >= 0 && SendAll(socket, &pkt, sizeof(pkt));
    xSemaphoreGive(g_socket_mutex);
    if (!sent) {
        ESP_LOGD(TAG, "TCP send failed or WROOM is not connected");
    }
    return sent;
}

void QueueStatusText(const char* text) {
    if (g_rx_queue == nullptr || text == nullptr || text[0] == '\0') {
        return;
    }
    char copy[BT_LINK_TEXT_LEN];
    CopyText(copy, sizeof(copy), text);
    xQueueSend(g_rx_queue, copy, 0);
}

void HandleStatus(const bt_link_packet_t& pkt) {
    if (pkt.type != BT_LINK_MSG_STATUS || pkt.length == 0 ||
        pkt.length > sizeof(pkt.data.text) ||
        std::memchr(pkt.data.text, '\0', pkt.length) == nullptr) {
        return;
    }
    const char* text = pkt.data.text;
    const bool first_contact = !g_heard_wroom;
    g_last_rx_us = esp_timer_get_time();
    g_heard_wroom = true;

    if (std::strcmp(text, "link:busy") == 0) {
        g_wroom_busy = true;
        g_wroom_busy_seq = pkt.seq;
        g_remote_busy_since_us = g_last_rx_us;
        return;
    }
    if (std::strcmp(text, "link:idle") == 0) {
        if (pkt.seq == g_wroom_busy_seq) {
            g_wroom_busy = false;
            g_remote_busy_since_us = 0;
        }
        return;
    }
    if (std::strcmp(text, "link:connected") == 0) {
        if (first_contact) {
            /* Link local S3<->WROOM qua SoftAP AI_BOT - KHONG phai STA/
             * internet, khong lien quan AI server. */
            QueueStatusText("WROOM link local OK (AP AI_BOT, khong phai internet)");
        }
        return;
    }
    if (std::strcmp(text, "stream:pause") == 0) {
        S3PcmStreamer::SetPaused(true);
        return;
    }
    if (std::strcmp(text, "opus:a2dp-ready") == 0) {
        g_opus_a2dp_ready = true;
        return;
    }
    /* WROOM broadcast trang thai A2DP moi khi ACL/A2DP connect/disconnect;
     * console dung de kiem tra precondition truoc khi test audio.
     * "a2dp: da ket noi" la prefix (dong that co them " (MTU ...)"). */
    if (std::strncmp(text, "a2dp: da ket noi", 16) == 0) {
        g_a2dp_connected = true;
    } else if (std::strcmp(text, "a2dp: da ngat ket noi") == 0) {
        g_a2dp_connected = false;
    }
    /* Cuoi device list WROOM luon in 1 trong 2 dong nay -> danh dau list
     * da ve xong de console khoi phai doan bang delay co dinh. */
    if (std::strncmp(text, "(chon thiet bi", 12) == 0 ||
        std::strncmp(text, "Chua co thiet bi", 15) == 0) {
        g_devices_list_done = true;
    }
    if (std::strcmp(text, "stream:resume") == 0) {
        S3PcmStreamer::SetPaused(false);
        return;
    }

    static const char* kCm02Events[] = {
        "cm02-event:devices-ready",
        "cm02-event:files-ready",
        "cm02-event:connect-failed",
        "cm02-event:files-empty",
        "cm02-event:devices-empty",
        "cm02-event:playback-ready",
        "cm02-event:stream-ready",
        "cm02-event:connect-ok",
    };
    for (size_t i = 0; i < sizeof(kCm02Events) / sizeof(kCm02Events[0]); i++) {
        if (std::strcmp(text, kCm02Events[i]) == 0) {
            if (pkt.seq != g_pending_seq) {
                return;
            }
            g_pending_reply = false;
            g_pending_command[0] = '\0';
            const uint8_t event = static_cast<uint8_t>(i + 1);
            if (g_cm02_event_queue != nullptr) {
                xQueueSend(g_cm02_event_queue, &event, 0);
            }
            return;
        }
    }

    if (std::strncmp(text, "da nhan lenh: channel ", 22) == 0) {
        return;
    }

    g_pending_reply = false;
    QueueStatusText(text);
}

void OnWifiEvent(void*, esp_event_base_t base, int32_t id, void*) {
    if (base != WIFI_EVENT) {
        return;
    }
    if (id == WIFI_EVENT_STA_START) {
        g_wifi_started = true;
        ESP_LOGI(TAG, "Wi-Fi STA da khoi dong; bat AP AI_BOT");
    } else if (id == WIFI_EVENT_STA_STOP) {
        g_wifi_started = false;
    } else if (id == WIFI_EVENT_AP_START) {
        g_ap_started = true;
        ESP_LOGI(TAG, "SoftAP AI_BOT san sang tai 192.168.4.1");
    } else if (id == WIFI_EVENT_AP_STOP) {
        g_ap_started = false;
        ESP_LOGW(TAG, "SoftAP AI_BOT da dung");
    }
}

bool StartAccessPoint() {
    if (g_ap_netif == nullptr) {
        g_ap_netif = esp_netif_create_default_wifi_ap();
        if (g_ap_netif == nullptr) {
            ESP_LOGE(TAG, "khong tao duoc AP netif");
            return false;
        }
    }

    esp_err_t err = esp_wifi_set_mode(WIFI_MODE_APSTA);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_set_mode(APSTA): %s", esp_err_to_name(err));
        return false;
    }

    wifi_config_t config{};
    std::snprintf(reinterpret_cast<char*>(config.ap.ssid),
                  sizeof(config.ap.ssid), "%s", BT_LINK_AP_SSID);
    std::snprintf(reinterpret_cast<char*>(config.ap.password),
                  sizeof(config.ap.password), "%s", BT_LINK_AP_PASSWORD);
    config.ap.ssid_len = std::strlen(BT_LINK_AP_SSID);
    config.ap.channel = 1;
    config.ap.max_connection = 1;
    config.ap.authmode = WIFI_AUTH_WPA2_PSK;
    /* Tat PMF: capable=true khien AP gui SA Query dinh ky (802.11w). WROOM
     * vua stream A2DP vua decode Opus/WiFi -> doi khi miss 6 response ->
     * AP disassoc (reason 209 SA_QUERY_TIMEOUT) -> TCP rot, A2DP re.
     * Link point-to-point nay khong can protected management frames. */
    config.ap.pmf_cfg.capable = false;
    config.ap.pmf_cfg.required = false;
    err = esp_wifi_set_config(WIFI_IF_AP, &config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_set_config(AP): %s", esp_err_to_name(err));
        return false;
    }
    ESP_LOGI(TAG, "SoftAP SSID=%s; TCP port=%u", BT_LINK_AP_SSID,
             static_cast<unsigned>(BT_LINK_TCP_PORT));
    return true;
}

void CloseClientSocket() {
    xSemaphoreTake(g_socket_mutex, portMAX_DELAY);
    if (g_client_socket >= 0) {
        shutdown(g_client_socket, SHUT_RDWR);
        close(g_client_socket);
        g_client_socket = -1;
    }
    xSemaphoreGive(g_socket_mutex);
}

void BtLinkServerTask(void*) {
    while (!g_ap_started) {
        if (g_wifi_started && !StartAccessPoint()) {
            vTaskDelay(pdMS_TO_TICKS(1000));
        } else {
            vTaskDelay(pdMS_TO_TICKS(200));
        }
    }

    const int listener = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    if (listener < 0) {
        ESP_LOGE(TAG, "TCP socket create failed: errno=%d", errno);
        vTaskDelete(nullptr);
        return;
    }
    int reuse = 1;
    if (setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)) != 0) {
        ESP_LOGW(TAG, "TCP SO_REUSEADDR setup failed: errno=%d", errno);
    }
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(BT_LINK_TCP_PORT);
    address.sin_addr.s_addr = htonl(INADDR_ANY);
    if (bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 ||
        listen(listener, 1) != 0) {
        ESP_LOGE(TAG, "TCP listen failed: errno=%d", errno);
        close(listener);
        vTaskDelete(nullptr);
        return;
    }

    g_ready = true;
    ESP_LOGI(TAG, "TCP server san sang tai %s:%u", BT_LINK_AP_IP,
             static_cast<unsigned>(BT_LINK_TCP_PORT));
    UartConsole::Notify("[BT] AP S3 AI_BOT san sang; TCP port 3333");

    /* KHONG dung select() cho listener/client: tren lwIP cua ESP-IDF, khi
     * packet TCP den dung luc mot task dang nam trong select(), danh sach
     * noi bo `select_cb_list` bi ghi hong va tcpip thread panic
     * (LoadProhibited trong event_callback). Thay bang accept() non-blocking
     * + recv() co SO_RCVTIMEO -> khong con duong nao cham vao select. */
    const int listener_flags = fcntl(listener, F_GETFL, 0);
    if (listener_flags < 0 ||
        fcntl(listener, F_SETFL, listener_flags | O_NONBLOCK) < 0) {
        ESP_LOGW(TAG, "Khong dat duoc O_NONBLOCK cho listener: errno=%d", errno);
    }

    for (;;) {
        if (!g_ap_started) {
            if (g_wifi_started) {
                StartAccessPoint();
            }
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }
        sockaddr_in peer{};
        socklen_t peer_len = sizeof(peer);
        int client = accept(listener, reinterpret_cast<sockaddr*>(&peer), &peer_len);
        if (client < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                vTaskDelay(pdMS_TO_TICKS(100));
            } else if (errno != EINTR) {
                ESP_LOGW(TAG, "TCP accept failed: errno=%d", errno);
                vTaskDelay(pdMS_TO_TICKS(500));
            }
            continue;
        }
        /* Client phai o che do blocking (co timeout rieng ben duoi); lwIP co
         * the ke thua O_NONBLOCK tu listener nen xoa co nay di. */
        const int client_flags = fcntl(client, F_GETFL, 0);
        if (client_flags >= 0) {
            fcntl(client, F_SETFL, client_flags & ~O_NONBLOCK);
        }
        /* Stream audio co the backpressure (WROOM giai ma cham / dang pause):
         * send() block toi da 8s. Trong luc block, g_socket_mutex dang bi giu
         * nen cac goi status/lenh bi tre; 8s la du dai cho jitter WiFi binh
         * thuong va du ngan de khong treo UART khi WROOM chet that. */
        timeval send_timeout{8, 0};
        if (setsockopt(client, SOL_SOCKET, SO_SNDTIMEO,
                       &send_timeout, sizeof(send_timeout)) != 0) {
            ESP_LOGW(TAG, "TCP send timeout setup failed: errno=%d", errno);
        }
        /* recv() blocking 200 ms: tuong duong timeout cua select cu. */
        timeval recv_timeout{0, 200 * 1000};
        if (setsockopt(client, SOL_SOCKET, SO_RCVTIMEO,
                       &recv_timeout, sizeof(recv_timeout)) != 0) {
            ESP_LOGW(TAG, "TCP recv timeout setup failed: errno=%d", errno);
        }
        int nodelay = 1;
        setsockopt(client, IPPROTO_TCP, TCP_NODELAY, &nodelay, sizeof(nodelay));
        CloseClientSocket();
        xSemaphoreTake(g_socket_mutex, portMAX_DELAY);
        g_client_socket = client;
        g_conn_epoch = static_cast<uint32_t>(g_conn_epoch) + 1u;
        xSemaphoreGive(g_socket_mutex);
        /* UDP OPUS_DATA: hoc IP WROOM tu TCP peer, gui toi port co dinh
         * BT_LINK_UDP_PORT. Socket tao luoi 1 lan, dung lai moi ket noi. */
        if (g_udp_socket < 0) {
            g_udp_socket = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        }
        sockaddr_in udp_peer{};
        socklen_t udp_peer_len = sizeof(udp_peer);
        if (g_udp_socket >= 0 &&
            getpeername(client, reinterpret_cast<sockaddr*>(&udp_peer),
                        &udp_peer_len) == 0) {
            udp_peer.sin_port = htons(BT_LINK_UDP_PORT);
            std::memcpy(&g_udp_peer, &udp_peer, sizeof(udp_peer));
            g_udp_ready = true;
        }
        g_heard_wroom = false;
        int64_t last_packet_us = esp_timer_get_time();
        ESP_LOGI(TAG, "WROOM TCP connected (stack HWM=%u byte)",
                 static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)));

        bt_link_packet_t pkt{};
        size_t received = 0;
        while (true) {
            if (esp_timer_get_time() - last_packet_us > 15 * 1000 * 1000) {
                ESP_LOGW(TAG, "WROOM heartbeat timeout; closing stale TCP session");
                break;
            }
            int ret = recv(client, reinterpret_cast<uint8_t*>(&pkt) + received,
                           sizeof(pkt) - received, 0);
            if (ret == 0) {
                break;      /* WROOM dong ket noi */
            }
            if (ret < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
                    /* Het 200 ms timeout (err_to_errno(ERR_TIMEOUT) = EWOULDBLOCK):
                     * nghi 1 tick de khong quay vong nong neu socket lo o
                     * non-blocking, roi kiem tra heartbeat. */
                    vTaskDelay(1);
                    continue;
                }
                break;
            }
            received += static_cast<size_t>(ret);
            if (received == sizeof(pkt)) {
                uint8_t* raw = reinterpret_cast<uint8_t*>(&pkt);
                if (raw[0] == BT_LINK_MAGIC && raw[1] == BT_LINK_VERSION) {
                    HandleStatus(pkt);
                    last_packet_us = esp_timer_get_time();
                    received = 0;
                } else {
                    /* Desync framing: peer partial-send record -> moi
                     * record sau lech pha, magic sai mai mai (heartbeat
                     * timeout gia). Quet header that, giu phan duoi lam
                     * dau record moi - tu resync trong 1-2 block. */
                    size_t k = 1;
                    for (; k + 1 < sizeof(pkt); ++k) {
                        if (raw[k] == BT_LINK_MAGIC &&
                            raw[k + 1] == BT_LINK_VERSION) {
                            break;
                        }
                    }
                    static int s_resync_count;
                    if (k + 1 < sizeof(pkt)) {
                        std::memmove(raw, raw + k, sizeof(pkt) - k);
                        received = sizeof(pkt) - k;
                        if (++s_resync_count <= 5 ||
                            (s_resync_count % 100) == 0) {
                            ESP_LOGW(TAG,
                                     "WROOM TCP resync: lech %u byte, giu %u byte (lan %d)",
                                     static_cast<unsigned>(k),
                                     static_cast<unsigned>(received),
                                     s_resync_count);
                        }
                    } else {
                        received = 0;
                    }
                }
            }
        }
        CloseClientSocket();
        g_heard_wroom = false;
        g_wroom_busy = false;
        ESP_LOGW(TAG, "WROOM TCP disconnected (stack HWM=%u byte)",
                 static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)));
    }
}

void BtLinkTask(void*) {
    char command[BT_LINK_TEXT_LEN];
    char status[BT_LINK_TEXT_LEN];

    for (;;) {
        if (!g_ready) {
            vTaskDelay(pdMS_TO_TICKS(250));
            continue;
        }

        while (xQueueReceive(g_rx_queue, status, 0) == pdTRUE) {
            UartConsole::Notify(std::string("[WROOM] ") + status);
        }

        if (xQueueReceive(g_tx_queue, command, 0) == pdTRUE) {
            ++g_seq;
            g_pending_seq = g_seq;
            CopyText(g_pending_command, sizeof(g_pending_command), command);
            g_pending_us = esp_timer_get_time();
            g_pending_timeout_us = TimeoutForCommand(command);
            g_pending_reply = true;
            ESP_LOGI(TAG, "TCP -> WROOM: %s (seq %u)", command,
                     static_cast<unsigned>(g_seq));
            SendPacket(BT_LINK_MSG_COMMAND, g_seq, command);
            g_last_command_tx_us = esp_timer_get_time();
            continue;
        }

        const int64_t now = esp_timer_get_time();
        if (g_wroom_busy && now - g_remote_busy_since_us > kRemoteBusyTimeoutUs) {
            g_wroom_busy = false;
            g_remote_busy_since_us = 0;
        }
        if (g_pending_reply && g_pending_command[0] != '\0' &&
            now - g_last_command_tx_us >= kCommandRetryGapMs * 1000 &&
            now - g_pending_us < kCommandRetryWindowUs) {
            g_last_command_tx_us = now;
            SendPacket(BT_LINK_MSG_COMMAND, g_pending_seq, g_pending_command);
        }
        if (g_pending_reply && now - g_pending_us > g_pending_timeout_us) {
            g_pending_reply = false;
            g_pending_command[0] = '\0';
            UartConsole::Notify("[WROOM] khong nhan duoc phan hoi TCP - kiem tra WROOM/AP AI_BOT");
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}

}  // namespace

void BtLink::Start() {
    if (g_task != nullptr) {
        return;
    }
    g_tx_queue = xQueueCreate(kQueueLen, BT_LINK_TEXT_LEN);
    g_rx_queue = xQueueCreate(kStatusQueueLen, BT_LINK_TEXT_LEN);
    g_cm02_event_queue = xQueueCreate(4, sizeof(uint8_t));
    g_socket_mutex = xSemaphoreCreateMutex();
    if (g_tx_queue == nullptr || g_rx_queue == nullptr ||
        g_cm02_event_queue == nullptr || g_socket_mutex == nullptr) {
        ESP_LOGE(TAG, "failed to create link queues/mutex");
        return;
    }

    esp_err_t err = esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, OnWifiEvent, nullptr, &g_wifi_event_instance);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "register Wi-Fi events: %s", esp_err_to_name(err));
        return;
    }
    if (xTaskCreate(BtLinkTask, "bt_link", 4096, nullptr, 2, &g_task) != pdPASS) {
        ESP_LOGE(TAG, "failed to create TCP link tasks");
        return;
    }
    if (xTaskCreate(BtLinkServerTask, "bt_tcp_server", 6144, nullptr, 3,
                    &g_server_task) != pdPASS) {
        ESP_LOGE(TAG, "failed to create TCP server task");
        vTaskDelete(g_task);
        g_task = nullptr;
    }
}

bool BtLink::SendPcmPacket(uint8_t type, const void* data, size_t length) {
    if ((type != BT_LINK_MSG_PCM_STOP && type != BT_LINK_MSG_OPUS_START &&
         type != BT_LINK_MSG_OPUS_DATA && type != BT_LINK_MSG_OPUS_END) ||
        length > BT_LINK_PCM_CHUNK_LEN ||
        (length > 0 && data == nullptr) || !g_ready || g_socket_mutex == nullptr) {
        return false;
    }

    /* OPUS_DATA -> UDP raw frame khi da biet IP WROOM: datagram nguyen tu,
     * khong window/ACK/retransmit/desync nhu TCP fixed-record - dung cho
     * audio real-time tren radio chung WiFi+BT (TCP qua it byte/giay).
     * Khong can socket mutex (peer addr on dinh sau accept); EAGAIN thi bo
     * frame - mat 1 frame 20ms tot hon stall ca stream. */
    if (type == BT_LINK_MSG_OPUS_DATA && g_udp_ready && g_udp_socket >= 0 &&
        length > 0) {
        static int s_udp_drops = 0;
        const int uret = sendto(g_udp_socket, data, length, MSG_DONTWAIT,
                                 reinterpret_cast<const sockaddr*>(&g_udp_peer),
                                 sizeof(g_udp_peer));
        if (uret == static_cast<int>(length)) {
            return true;
        }
        if (uret < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (++s_udp_drops % 100 == 1) {
                ESP_LOGW(TAG, "OPUS_DATA UDP drop: tx queue day (%d)",
                         s_udp_drops);
            }
            return true;    /* bo frame, stream tiep tuc */
        }
        ESP_LOGW(TAG, "OPUS_DATA UDP send loi: ret=%d errno=%d", uret, errno);
        return false;
    }

    bt_link_packet_t pkt{};
    pkt.magic = BT_LINK_MAGIC;
    pkt.version = BT_LINK_VERSION;
    pkt.type = type;
    pkt.length = static_cast<uint16_t>(length);
    if (length > 0) {
        std::memcpy(pkt.data.pcm, data, length);
    }

    /* PCM_STOP duoc goi tu task UART khi nguoi dung doi bai/dung: khong duoc
     * treo UART neu task stream dang block trong send() (giu mutex) -> cho
     * toi da 3s, qua han thi bo (task stream se tu gui STOP sau). */
    /* OPUS_DATA: cho mutex toi da 100 ms - neu 1 send blocking (command/
     * status) dang giu mutex, bo frame nay thay vi xep hang gay stall.
     * Cac loai khac giu hanh vi cu. */
    const TickType_t mutex_wait = (type == BT_LINK_MSG_PCM_STOP)
                                      ? pdMS_TO_TICKS(3000)
                                      : (type == BT_LINK_MSG_OPUS_DATA)
                                            ? pdMS_TO_TICKS(100)
                                            : portMAX_DELAY;
    if (xSemaphoreTake(g_socket_mutex, mutex_wait) != pdTRUE) {
        if (type == BT_LINK_MSG_OPUS_DATA) {
            return true;    /* bo frame, stream tiep tuc */
        }
        ESP_LOGW(TAG, "PCM_STOP: socket dang ban, bo qua (stream task se gui)");
        return false;
    }
    const int socket = g_client_socket;
    const bool sent = socket >= 0 &&
        (type == BT_LINK_MSG_OPUS_DATA
             ? SendOpusDataNb(socket, pkt)
             : SendAll(socket, &pkt, sizeof(pkt)));
    xSemaphoreGive(g_socket_mutex);
    if (!sent) {
        ESP_LOGW(TAG, "Packet send failed (type=%u, length=%u, errno=%d)",
                 static_cast<unsigned>(type), static_cast<unsigned>(length), errno);
    }
    return sent;
}

bool BtLink::SendCommand(const std::string& command) {
    Start();
    if (g_tx_queue == nullptr || command.empty() || command.size() >= BT_LINK_TEXT_LEN) {
        return false;
    }
    char item[BT_LINK_TEXT_LEN];
    CopyText(item, sizeof(item), command.c_str());
    return xQueueSend(g_tx_queue, item, 0) == pdTRUE;
}

void BtLink::ClearCm02Events() {
    if (g_cm02_event_queue == nullptr) {
        return;
    }
    uint8_t event;
    while (xQueueReceive(g_cm02_event_queue, &event, 0) == pdTRUE) {
    }
}

bool BtLink::WaitForCm02Event(Cm02Event* event, uint32_t timeout_ms) {
    if (event == nullptr || g_cm02_event_queue == nullptr) {
        return false;
    }
    /* Cho theo lat 500 ms de abort som khi TCP toi WROOM roi: khong the
     * co reply/event nao nua, khoi cho het timeout. */
    const int64_t deadline = esp_timer_get_time() +
                             static_cast<int64_t>(timeout_ms) * 1000;
    while (true) {
        if (g_client_socket < 0) {
            return false;
        }
        const int64_t remain_us = deadline - esp_timer_get_time();
        if (remain_us <= 0) {
            return false;
        }
        const uint32_t slice_ms = static_cast<uint32_t>(
            std::min<int64_t>(remain_us / 1000, 500));
        uint8_t value = 0;
        if (xQueueReceive(g_cm02_event_queue, &value,
                          pdMS_TO_TICKS(slice_ms)) != pdTRUE) {
            continue;
        }
        if (value < static_cast<uint8_t>(Cm02Event::DevicesReady) ||
            value > static_cast<uint8_t>(Cm02Event::ConnectOk)) {
            return false;
        }
        *event = static_cast<Cm02Event>(value);
        return true;
    }
}

void BtLink::SetCm02WorkflowActive(bool active) {
    g_cm02_workflow_active = active;
}

bool BtLink::IsReady() {
    return g_ready;
}

bool BtLink::HeardWroom() {
    return g_heard_wroom;
}

bool BtLink::WroomTcpConnected() {
    return g_client_socket >= 0;
}

void BtLink::ResetOpusA2dpReady() {
    g_opus_a2dp_ready = false;
}

bool BtLink::OpusA2dpReady() {
    return g_opus_a2dp_ready;
}

bool BtLink::A2dpConnected() {
    return g_a2dp_connected;
}

void BtLink::ResetDevicesListDone() {
    g_devices_list_done = false;
}

/* Cho WROOM in xong device list (dong trailer). Abort som khi TCP roi:
 * socket chet thi khong the co packet nao nua. Tra false khi timeout. */
bool BtLink::WaitDevicesList(uint32_t timeout_ms) {
    const int64_t deadline = esp_timer_get_time() +
                             static_cast<int64_t>(timeout_ms) * 1000;
    while (esp_timer_get_time() < deadline) {
        if (!WroomTcpConnected()) {
            return false;
        }
        if (g_devices_list_done) {
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    return false;
}

uint32_t BtLink::ConnectionEpoch() {
    return g_conn_epoch;
}
