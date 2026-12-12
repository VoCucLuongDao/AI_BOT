#include "bt_link.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <string>

#include <esp_event.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <lwip/inet.h>
#include <lwip/sockets.h>

#include "ble_store.h"
#include "wifi_station.h"
#include "web/web_console.h"
#include "s3_pcm_streamer.h"

#define TAG "BtLink"

namespace {

constexpr int kQueueLen = 8;
constexpr int kStatusQueueLen = 24;
constexpr int kCommandRetryGapMs = 500;
constexpr int64_t kReplyTimeoutUs = 8 * 1000 * 1000;
/* lenh connect (quet + 4 lan page) co the chiem ~55 s tren WROOM; giu co
 * "busy" lau hon the de S3 khong retry lenh lap trong luc WROOM dang lam. */
constexpr int64_t kRemoteBusyTimeoutUs = 120 * 1000 * 1000;
/* Khong tu dong disconnect khi heartbeat tre: luc A2DP stream + phat nhac,
 * coex co the nghen chieu TX Wi-Fi hang chuc giay -> S3 tu dong dong session,
 * WROOM reconnect va mat trang thai A2DP ("a2dp: da ngat ket noi"). Session
 * chet that van duoc don: TCP recv() tra 0/loi khi WROOM tat that, va accept()
 * CloseClientSocket() socket cu khi WROOM reconnect. Chi con busy-timeout. */

QueueHandle_t g_tx_queue;
QueueHandle_t g_rx_queue;
TaskHandle_t g_task;
TaskHandle_t g_server_task;
SemaphoreHandle_t g_socket_mutex;

volatile bool g_wifi_started;
volatile bool g_ap_started;
volatile bool g_ready;
volatile bool g_heard_wroom;
volatile bool g_wroom_busy;
volatile bool g_pending_reply;
volatile int64_t g_last_rx_us;
std::atomic<int64_t> g_remote_busy_since_us{0};
volatile uint8_t g_wroom_busy_seq;
volatile uint8_t g_pending_seq;
volatile bool g_opus_a2dp_ready;   /* WROOM bao A2DP da stream that */
volatile bool g_a2dp_connected;    /* WROOM broadcast 'a2dp: da ket noi/ngat' */
/* Ten thiet bi A2DP dang ket noi (WROOM gui kem sau ' | peer='). */
std::mutex g_a2dp_name_mutex;
std::string g_a2dp_name;
volatile uint32_t g_conn_epoch;    /* dem lan WROOM TCP connect thanh cong */
uint8_t g_seq;
int g_client_socket = -1;
int g_udp_socket = -1;                 /* UDP send OPUS_DATA toi WROOM */
sockaddr_in g_udp_peer{};              /* IP WROOM (tu TCP peer) + port co dinh */
volatile bool g_udp_ready;
std::atomic<uint16_t> g_udp_seq{0};    /* seq 16-bit cho datagram OPUS_DATA */
/* Datagram OPUS_DATA bi bo (TX queue day / lwIP het pbuf). In trong dong
 * "pcm 5s" cua S3PcmStreamer de phan biet mat goi do S3 gui loi hay do
 * song WiFi (WROOM dem "mat" theo seq). */
std::atomic<uint32_t> g_udp_drops{0};
char g_pending_command[BT_LINK_TEXT_LEN];
int64_t g_pending_us;
int64_t g_pending_timeout_us;
int64_t g_last_command_tx_us;
esp_event_handler_instance_t g_wifi_event_instance;

int64_t TimeoutForCommand(const char* command) {
    /* Quet BT tren WROOM (cm01, ~13-40s + ghi NVS), connect = toi da 3 lan
     * thu x 15s.  Tu firmware moi, 'connect <ten>' co the tu quet lai truoc
     * khi ket noi (WROOM vua xoa flash/chua scan) nen cua so phai du cho ca
     * scan lan connect; ACK LINK_BUSY van den ngay. */
    if (std::strncmp(command, "connect ", 8) == 0 ||
        std::strncmp(command, "cm01", 4) == 0 ||
        std::strcmp(command, "scan") == 0) {
        /* 'scan' tren WROOM = quet BT ~13-40s + ghi NVS (nhu cm01). */
        return 150 * 1000 * 1000;
    }
    if (std::strcmp(command, "test-mp3") == 0) {
        return 75 * 1000 * 1000;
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

/* Gui tron 1 record (control/status packet).
 *
 * EAGAIN = cua so TCP day TAM THOI (WROOM dang ban encode A2DP/BT, hoac vua
 * mat song -> phia S3 con retransmit). Truoc day EAGAIN -> false -> caller
 * dong socket ngay ("Socket chet, da dong") du link con song, WROOM phai
 * reconnect + suspend/resume A2DP -> im tieng 8-10 s. Log 12/2026:
 * "W BtLink: send() failed: errno=11" ngay sau lenh 'disconnect', roi
 * "Socket chet, da dong (type=10)" va S3 mat link ~70 s.
 * => MSG_DONTWAIT + thu lai toi 10 x 10 ms (100 ms) truoc khi ket luan chet;
 * khong bao gio block vo han (socket khong co SO_SNDTIMEO).
 * Partial send: gui not phan con lai (framing fixed-record cua WROOM doi hoi
 * du record, khong duoc bo giua). */
bool SendAll(int socket, const void* data, size_t len) {
    const auto* bytes = static_cast<const uint8_t*>(data);
    size_t sent = 0;
    int full_streak = 0;
    while (sent < len) {
        const int ret = send(socket, bytes + sent, len - sent, MSG_DONTWAIT);
        if (ret > 0) {
            sent += static_cast<size_t>(ret);
            full_streak = 0;
            continue;
        }
        if (ret < 0 && (errno == EAGAIN || errno == EWOULDBLOCK) &&
            full_streak < 10) {
            ++full_streak;
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        ESP_LOGW(TAG, "send() failed: errno=%d (%s) sau %u/%u byte", errno,
                 ret < 0 ? (errno == EAGAIN || errno == EWOULDBLOCK
                                ? "EAGAIN - cua so TCP day"
                                : strerror(errno))
                         : "closed",
                 static_cast<unsigned>(sent), static_cast<unsigned>(len));
        return false;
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
    /* STATUS payload (protocol v3): [0]=code, [1..]=NUL-terminated text.
     * Quyet dinh dua tren `code`; `text` chi de hien thi nen doi cau chu /
     * ngon ngu khong lam hong peer. */
    if (pkt.type != BT_LINK_MSG_STATUS || pkt.length < 2 ||
        pkt.length > sizeof(pkt.data.text) ||
        std::memchr(pkt.data.text + 1, '\0', pkt.length - 1) == nullptr) {
        return;
    }
    const uint8_t code = static_cast<uint8_t>(pkt.data.text[0]);
    const char* text = pkt.data.text + 1;
    const bool first_contact = !g_heard_wroom;
    g_last_rx_us = esp_timer_get_time();
    g_heard_wroom = true;

    switch (code) {
        case BT_LINK_STATUS_LINK_BUSY:
            /* Lenh da duoc nhan nhung CHUA xong (scan/connect dai). */
            g_wroom_busy = true;
            g_wroom_busy_seq = pkt.seq;
            g_remote_busy_since_us = g_last_rx_us;
            return;
        case BT_LINK_STATUS_LINK_IDLE:
            if (pkt.seq == g_wroom_busy_seq) {
                g_wroom_busy = false;
                g_remote_busy_since_us = 0;
            }
            /* Forward text den web console neu co (vd. cm02-event:devices-ready
             * tu WROOM sau lenh scan) de UI biet ket qua quet. */
            QueueStatusText(text);
            /* Neu la reply toi lenh dang cho (connect/scan co the tra ve
             * LINK_IDLE thay vi COMMAND_DONE) thi xoa pending de khong block
             * cac lenh ke tiep. */
            if (g_pending_reply && pkt.seq == g_pending_seq) {
                g_pending_reply = false;
                g_pending_command[0] = '\0';
            }
            return;
        case BT_LINK_STATUS_LINK_CONNECTED:
            if (first_contact) {
                /* Link local S3<->WROOM qua SoftAP AI_BOT - KHONG phai STA/
                 * internet, khong lien quan AI server. */
                QueueStatusText("WROOM link local OK (AP AI_BOT, khong phai internet)");
            }
            return;
        case BT_LINK_STATUS_STREAM_PAUSE:
            S3PcmStreamer::SetPaused(true);
            return;
        case BT_LINK_STATUS_STREAM_RESUME:
            S3PcmStreamer::SetPaused(false);
            return;
        case BT_LINK_STATUS_OPUS_A2DP_READY:
            g_opus_a2dp_ready = true;
            return;
        case BT_LINK_STATUS_OPUS_STATS:
        case BT_LINK_STATUS_OPUS_START_FAILED:
        case BT_LINK_STATUS_A2DP_STREAMING:
            break;   /* chi hien thi tren console */
        case BT_LINK_STATUS_A2DP_CONNECTED:
            g_a2dp_connected = true;
            {
                /* WROOM kem ten thiet bi sau ' | peer=' (protocol v3, text
                 * chi de hien thi nen thieu cung khong sao). */
                const char* kPeerMarker = " | peer=";
                const char* peer = std::strstr(text, kPeerMarker);
                std::string name =
                    peer ? std::string(peer + std::strlen(kPeerMarker)) : std::string();
                while (!name.empty() && (name.back() == ' ' || name.back() == '\r')) {
                    name.pop_back();
                }
                {
                    std::lock_guard<std::mutex> lock(g_a2dp_name_mutex);
                    g_a2dp_name = name;
                }
                /* Danh sach BLE chi chua thiet bi DA TUNG ket noi: uu tien
                 * ten do web yeu cau (pending), neu khong co thi dung ten
                 * WROOM bao (auto-reconnect / ket noi tu phia dien thoai). */
                const std::string saved = ble_store::OnA2dpConnected(name);
                if (!saved.empty()) {
                    const std::string msg =
                        "BLE device '" + saved + "' ket noi OK - da luu";
                    QueueStatusText(msg.c_str());
                }
            }
            break;
        case BT_LINK_STATUS_A2DP_DISCONNECTED:
            g_a2dp_connected = false;
            {
                std::lock_guard<std::mutex> lock(g_a2dp_name_mutex);
                g_a2dp_name.clear();
            }
            break;
        case BT_LINK_STATUS_COMMAND_DONE:
            /* Chi status mang dung seq cua lenh dang cho moi la reply that.
             * Broadcast nen (heartbeat, opus stats, a2dp) dung seq 0; truoc
             * day chung cung xoa g_pending_reply nen mot status dinh ky lam
             * mat retry va bao "da co phan hoi" sai. */
            if (std::strcmp(text, "cm02-event:connect-failed") == 0) {
                ble_store::ClearPendingConnect();
            }
            if (g_pending_reply && pkt.seq == g_pending_seq) {
                g_pending_reply = false;
                g_pending_command[0] = '\0';
            }
            break;
        case BT_LINK_STATUS_INFO:
        default:
            break;
    }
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
        /* Boot: driver restart AP 1 lan khi doi mode STA->AP|STA (CSA sang
         * kenh cua STA). Khong phai loi -> INFO de khong doa nguoi doc log. */
        ESP_LOGI(TAG, "SoftAP AI_BOT dung (driver restart AP)");
    }
}

/* SoftAP do WifiStation tao (chu so huu duy nhat cua esp_wifi). Ham nay chi
 * con la lop dat ten cho tham so AP cua link: SSID/password/kenh/client lay
 * tu protocol header, khong con goi esp_wifi_set_mode/set_config o day. */
bool StartAccessPoint() {
    if (!WifiStation::GetInstance().StartSoftAp(
            BT_LINK_AP_SSID, BT_LINK_AP_PASSWORD, BT_LINK_AP_CHANNEL,
            BT_LINK_AP_MAX_CLIENTS)) {
        return false;
    }
    /* Set ngay de BtLinkServerTask khong goi lai StartSoftAp() truoc khi
     * event AP_START den (race gay restart AP). */
    g_ap_started = true;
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
    web_console::Notify("[BT] AP S3 AI_BOT san sang; TCP port 3333, web http://192.168.4.1");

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
            /* Buffer gui lon hon (lwIP mac dinh ~5.7 KB): mot dot coex lam
             * WiFi nghen 50-100 ms van du cho ~5 frame 20 ms thay vi bo
             * ngay (log "OPUS_DATA UDP drop"). Khong dung cho TCP. */
            if (g_udp_socket >= 0) {
                int sndbuf = 8 * 1024;
                setsockopt(g_udp_socket, SOL_SOCKET, SO_SNDBUF, &sndbuf,
                           sizeof(sndbuf));
            }
        }
        sockaddr_in udp_peer{};
        socklen_t udp_peer_len = sizeof(udp_peer);
        if (g_udp_socket >= 0 &&
            getpeername(client, reinterpret_cast<sockaddr*>(&udp_peer),
                        &udp_peer_len) == 0) {
            udp_peer.sin_port = htons(BT_LINK_UDP_PORT);
            std::memcpy(&g_udp_peer, &udp_peer, sizeof(udp_peer));
            g_udp_ready = true;
            /* Phien UDP moi: WROOM chua co baseline seq -> bat dau tu 0. */
            g_udp_seq.store(0, std::memory_order_relaxed);
        }
        g_heard_wroom = false;
        ESP_LOGI(TAG, "WROOM TCP connected (stack HWM=%u byte)",
                 static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)));

        bt_link_packet_t pkt{};
        size_t received = 0;
        while (true) {
            const int64_t now = esp_timer_get_time();
            const int64_t busy_since_us =
                g_remote_busy_since_us.load(std::memory_order_relaxed);
            const bool remote_busy = g_wroom_busy && busy_since_us > 0;
            const bool busy_timeout =
                remote_busy && now - busy_since_us > kRemoteBusyTimeoutUs;
            if (busy_timeout) {
                ESP_LOGW(TAG, "WROOM command-busy timeout; closing stale TCP session");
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
        /* UDP peer gio la stale: OPUS_DATA se bay vao IP chet cho toi khi
         * WROOM reconnect (accept() set lai g_udp_peer). Chan som hon. */
        g_udp_ready = false;
        /* WROOM la A2DP source: TCP rot = khong the con A2DP. Truoc day co
         * g_a2dp_connected giu true -> /api/state van bao a2dp=true, web hien
         * nut "Disconnect" cho mot link da chet va bam vao chi nhan 503. */
        if (g_a2dp_connected) {
            g_a2dp_connected = false;
            std::lock_guard<std::mutex> lock(g_a2dp_name_mutex);
            g_a2dp_name.clear();
        }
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
            web_console::Wroom(status);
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
        if (g_wroom_busy &&
            now - g_remote_busy_since_us.load(std::memory_order_relaxed) >
                kRemoteBusyTimeoutUs) {
            g_wroom_busy = false;
            g_remote_busy_since_us = 0;
        }
        const bool remote_processing_command =
            g_wroom_busy && g_wroom_busy_seq == g_pending_seq;
        if (g_pending_reply && !remote_processing_command &&
            g_pending_command[0] != '\0' &&
            now - g_last_command_tx_us >= kCommandRetryGapMs * 1000 &&
            now - g_pending_us < g_pending_timeout_us) {
            g_last_command_tx_us = now;
            SendPacket(BT_LINK_MSG_COMMAND, g_pending_seq, g_pending_command);
        }
        if (g_pending_reply && now - g_pending_us > g_pending_timeout_us) {
            g_pending_reply = false;
            g_pending_command[0] = '\0';
            web_console::Notify("[WROOM] khong nhan duoc phan hoi TCP - kiem tra WROOM/AP AI_BOT");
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
    g_socket_mutex = xSemaphoreCreateMutex();
    if (g_tx_queue == nullptr || g_rx_queue == nullptr ||
        g_socket_mutex == nullptr) {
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

    /* Neu WiFi STA da start truoc khi handler dang ky (race do goi
     * BtLink::Start() sau board.StartNetwork()), event STA_START da lo
     * -> tu set g_wifi_started de BtLinkServerTask start AP ngay. */
    wifi_mode_t mode = WIFI_MODE_NULL;
    if (esp_wifi_get_mode(&mode) == ESP_OK && (mode & WIFI_MODE_STA) != 0) {
        g_wifi_started = true;
        ESP_LOGI(TAG, "Wi-Fi STA da san sang; san sang bat AP AI_BOT");
    }
}

bool BtLink::SendPcmPacket(uint8_t type, const void* data, size_t length) {
    if ((type != BT_LINK_MSG_PCM_STOP && type != BT_LINK_MSG_OPUS_START &&
         type != BT_LINK_MSG_OPUS_DATA && type != BT_LINK_MSG_OPUS_END) ||
        length > BT_LINK_PCM_CHUNK_LEN ||
        (length > 0 && data == nullptr) || !g_ready || g_socket_mutex == nullptr) {
        return false;
    }

    /* OPUS_DATA -> UDP datagram khi da biet IP WROOM: datagram nguyen tu,
     * khong window/ACK/retransmit/desync nhu TCP fixed-record - dung cho
     * audio real-time tren radio chung WiFi+BT (TCP qua it byte/giay).
     * Datagram = [seq u16 LE][Opus frame]: WROOM phat hien mat goi va chen
     * PLC cho 1..5 frame thieu. seq tang cho MOI frame (ke ca khi sendto
     * loi) de mot datagram bi drop hien ra dung la 1 gap.
     * Khong can socket mutex (peer addr on dinh sau accept); EAGAIN thi bo
     * frame - mat 1 frame 20ms tot hon stall ca stream. */
    if (type == BT_LINK_MSG_OPUS_DATA && g_udp_ready && g_udp_socket >= 0 &&
        length > 0) {
        uint8_t datagram[BT_LINK_UDP_MAX_LEN];
        const uint16_t seq = g_udp_seq.fetch_add(1, std::memory_order_relaxed);
        datagram[0] = static_cast<uint8_t>(seq & 0xFF);
        datagram[1] = static_cast<uint8_t>((seq >> 8) & 0xFF);
        std::memcpy(datagram + BT_LINK_UDP_SEQ_LEN, data, length);
        const int total = static_cast<int>(length) + BT_LINK_UDP_SEQ_LEN;
        const int uret = sendto(g_udp_socket, datagram, total, MSG_DONTWAIT,
                                 reinterpret_cast<const sockaddr*>(&g_udp_peer),
                                 sizeof(g_udp_peer));
        if (uret == total) {
            return true;
        }
        if (uret < 0 && (errno == EAGAIN || errno == EWOULDBLOCK ||
                         errno == ENOMEM)) {
            /* ENOMEM (12) = lwIP het pbuf, khong the cap datagram ngay lap tuc:
             * bo frame, stream tiep tuc (mat 1 frame 20ms tot hon stall/nhieng).
             * Dem lai de doi chieu voi "mat" ben WROOM (xem PcmUdpDropCount). */
            const uint32_t drops =
                g_udp_drops.fetch_add(1, std::memory_order_relaxed) + 1;
            if (drops % 100 == 1) {
                ESP_LOGW(TAG, "OPUS_DATA UDP drop: tx queue day/bo nho (%u)",
                         static_cast<unsigned>(drops));
            }
            return true;    /* bo frame, stream tiep tuc */
        }
        ESP_LOGW(TAG, "OPUS_DATA UDP send loi: ret=%d errno=%d", uret, errno);
        return false;
    }

    /* OPUS_START mo phien stream moi: WROOM dat lai baseline seq ve 0. */
    if (type == BT_LINK_MSG_OPUS_START) {
        g_udp_seq.store(0, std::memory_order_relaxed);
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
    if (!sent && socket >= 0 && g_client_socket == socket) {
        /* Socket chet (WROOM disconnect dot ngot): dong NGAY trong khi
         * con giu mutex, nhung CHI KHI g_client_socket van la socket nay
         * (neu WROOM da reconnect, g_client_socket la socket moi -> khong
         * dong nham). Task khac thay g_client_socket=-1 -> fail nhanh. */
        shutdown(socket, SHUT_RDWR);
        close(socket);
        g_client_socket = -1;
        g_udp_ready = false;
        g_heard_wroom = false;
        g_wroom_busy = false;
        ESP_LOGW(TAG, "Socket chet, da dong (type=%u)",
                 static_cast<unsigned>(type));
    }
    xSemaphoreGive(g_socket_mutex);
    static int s_send_fail_count = 0;
    if (sent) {
        s_send_fail_count = 0;
    } else if (socket >= 0) {
        /* Chi coi la loi khi DA co peer luc gui. Luc chua co WROOM (boot,
         * OPUS_START som tu AudioService) thi khong co gi de gui -> im lang. */
        if (++s_send_fail_count % 50 == 1) {
            ESP_LOGW(TAG, "Packet send failed (type=%u, length=%u, errno=%d, count=%d)",
                     static_cast<unsigned>(type), static_cast<unsigned>(length), errno,
                     s_send_fail_count);
        }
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

std::string BtLink::A2dpName() {
    std::lock_guard<std::mutex> lock(g_a2dp_name_mutex);
    return g_a2dp_name;
}

uint32_t BtLink::ConnectionEpoch() {
    return g_conn_epoch;
}

uint32_t BtLink::PcmUdpDropCount() {
    return g_udp_drops.load(std::memory_order_relaxed);
}
