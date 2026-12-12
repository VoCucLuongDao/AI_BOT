#include "bt_link.h"

#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>

#include <driver/gpio.h>
#include <driver/spi_master.h>
#include <esp_attr.h>
#include <esp_err.h>
#include <esp_log.h>
#include <esp_rom_sys.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include "ble_store.h"
#include "wifi_station.h"
#include "web/web_console.h"
#include "s3_pcm_streamer.h"

#define TAG "BtLink"

namespace {

constexpr int kQueueLen = 8;
constexpr int kStatusQueueLen = 24;
constexpr int kCommandRetryGapMs = 500;
constexpr int kBusLoopMs = 10;
/* Khi khong co audio/lenh nao khac chiem SPI, S3 poll WROOM moi 20 ms bang
 * frame HEARTBEAT de lay STATUS tren MISO -> do tre dieu khien <= ~20 ms. */
constexpr int kIdlePollIntervalMs = 20;
constexpr int kPollReadyTimeoutMs = 20;
constexpr int kControlMutexWaitMs = 100;
constexpr int kControlReadyTimeoutMs = 100;
constexpr int64_t kReplyTimeoutUs = 8 * 1000 * 1000;
/* lenh connect (quet + 4 lan page) co the chiem ~55 s tren WROOM; giu co
 * "busy" lau hon the de S3 khong retry lenh lap trong luc WROOM dang lam. */
constexpr int64_t kRemoteBusyTimeoutUs = 120 * 1000 * 1000;

constexpr spi_host_device_t kSpiHost = SPI2_HOST;
constexpr gpio_num_t kReadyPin =
    static_cast<gpio_num_t>(BT_LINK_S3_SPI_READY_PIN);

enum SpiSendResult {
    kSpiOk = 0,
    kSpiNotReady,
    kSpiMutexTimeout,
    kSpiBuildError,
    kSpiReadyTimeout,
    kSpiTxError,
};

QueueHandle_t g_tx_queue;
QueueHandle_t g_rx_queue;
TaskHandle_t g_task;
TaskHandle_t g_bus_task;
SemaphoreHandle_t g_spi_mutex;
SemaphoreHandle_t g_ready_sem;
spi_device_handle_t g_spi_dev;

volatile bool g_ap_started;
volatile bool g_ready;
volatile bool g_wroom_alive;      /* co frame hop le trong BT_LINK_LINK_TIMEOUT_MS */
volatile bool g_heard_wroom;
volatile bool g_wroom_busy;
volatile bool g_pending_reply;
volatile int64_t g_last_rx_us;
/* Moc lan cuoi gui OPUS_DATA (audio dang chay). Khi khac 0 va moi hon
 * kAudioBusyWindowUs thi bt_bus KHONG gui HEARTBEAT: chinh cac transaction
 * OPUS_DATA da poll MISO va duy tri liveness, con HEARTBEAT se tranh mutex
 * voi frame audio -> OPUS_DATA bi bo (spi drop) -> WROOM underrun -> tieng
 * ngat quang + TWS mat dong bo kenh (mot ben tai doi qua lai). */
volatile int64_t g_last_audio_us;
constexpr int64_t kAudioBusyWindowUs = 200 * 1000;
std::atomic<int64_t> g_remote_busy_since_us{0};
volatile uint8_t g_wroom_busy_seq;
volatile uint8_t g_pending_seq;
volatile bool g_opus_a2dp_ready;   /* WROOM bao A2DP da stream that */
volatile bool g_a2dp_connected;    /* WROOM broadcast 'a2dp: da ket noi/ngat' */
/* Ten thiet bi A2DP dang ket noi (WROOM gui kem sau ' | peer='). */
std::mutex g_a2dp_name_mutex;
std::string g_a2dp_name;
volatile uint32_t g_conn_epoch;    /* dem phien WROOM moi / alive tro lai */
uint8_t g_seq;
std::atomic<uint16_t> g_opus_seq{0};   /* seq 16-bit trong payload OPUS_DATA */
/* Frame OPUS_DATA bi bo (mutex/READY timeout/SPI loi). In trong dong
 * "pcm 5s" cua S3PcmStreamer de doi chieu voi so goi thieu ben WROOM. */
std::atomic<uint32_t> g_spi_drops{0};
char g_pending_command[BT_LINK_TEXT_LEN];
int64_t g_pending_us;
int64_t g_pending_timeout_us;
int64_t g_last_command_tx_us;

/* Buffer SPI full-duplex: ca tx (MOSI) va rx (MISO) deu phai DMA-capable +
 * word aligned (DMA_CH_AUTO). Chi dung trong g_spi_mutex nen mot cap buffer
 * tinh la du. */
WORD_ALIGNED_ATTR uint8_t g_spi_tx_frame[BT_LINK_FRAME_LEN];
WORD_ALIGNED_ATTR uint8_t g_spi_rx_frame[BT_LINK_FRAME_LEN];

int64_t TimeoutForCommand(const char* command) {
    /* Quet BT tren WROOM (cm01, ~13-40s + ghi NVS), connect = toi da 3 lan
     * thu x 15s.  Tu firmware moi, 'connect <ten>' co the tu quet lai truoc
     * khi ket noi (WROOM vua xoa flash/chua scan) nen cua so phai du cho ca
     * scan lan connect; ACK LINK_BUSY van den ngay. */
    if (std::strncmp(command, "connect ", 8) == 0 ||
        std::strncmp(command, "cm01", 4) == 0 ||
        std::strcmp(command, "scan") == 0) {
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

void QueueStatusText(const char* text) {
    if (g_rx_queue == nullptr || text == nullptr || text[0] == '\0') {
        return;
    }
    char copy[BT_LINK_TEXT_LEN];
    CopyText(copy, sizeof(copy), text);
    xQueueSend(g_rx_queue, copy, 0);
}

/* STATUS payload (protocol v5): [0]=code, [1..]=NUL-terminated text.
 * Quyet dinh dua tren `code`; `text` chi de hien thi nen doi cau chu /
 * ngon ngu khong lam hong peer. */
void HandleStatus(uint8_t seq, const uint8_t* payload, uint16_t length,
                  bool already_bumped_epoch) {
    if (length < 2 || length > BT_LINK_STATUS_MAX_LEN) {
        return;
    }
    const uint8_t code = payload[0];
    const char* text = reinterpret_cast<const char*>(payload + 1);
    if (std::memchr(text, '\0', length - 1) == nullptr) {
        return;
    }
    const bool first_contact = !g_heard_wroom;
    g_heard_wroom = true;
    bool queue_text = true;

    switch (code) {
        case BT_LINK_STATUS_LINK_BUSY:
            /* Lenh da duoc nhan nhung CHUA xong (scan/connect dai). */
            g_wroom_busy = true;
            g_wroom_busy_seq = seq;
            g_remote_busy_since_us = g_last_rx_us;
            return;
        case BT_LINK_STATUS_LINK_IDLE:
            if (seq == g_wroom_busy_seq) {
                g_wroom_busy = false;
                g_remote_busy_since_us = 0;
            }
            /* Forward text den web console neu co (vd. cm02-event:devices-ready
             * tu WROOM sau lenh scan) de UI biet ket qua quet. */
            QueueStatusText(text);
            /* Neu la reply toi lenh dang cho (connect/scan co the tra ve
             * LINK_IDLE thay vi COMMAND_DONE) thi xoa pending de khong block
             * cac lenh ke tiep. */
            if (g_pending_reply && seq == g_pending_seq) {
                g_pending_reply = false;
                g_pending_command[0] = '\0';
            }
            return;
        case BT_LINK_STATUS_LINK_CONNECTED:
            /* WROOM (re)mo phien link: S3 phai gui lai OPUS_START. Neu frame
             * nay vua lam alive tro lai thi epoch da tang roi. */
            if (!already_bumped_epoch) {
                g_conn_epoch = static_cast<uint32_t>(g_conn_epoch) + 1u;
            }
            if (first_contact) {
                /* Link local S3<->WROOM qua SPI - KHONG phai STA/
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
            /* CHI set co: KHONG goi S3PcmStreamer::RequestRestart() o day.
             * Truoc day WROOM gui READY sau MOI OPUS_START (bt_a2dp_resume
             * -> bt_a2dp_is_streaming) -> S3 RequestRestart -> gui OPUS_START
             * -> WROOM lai READY -> vong lap vo tan moi 30-60 ms; moi lan
             * WROOM opus_stream_start xoa ring -> KHONG CO AM THANH, A2DP ngat.
             * WROOM gio tu idempotent khi OPUS_START trung tham so; S3 chi
             * gui lai START khi epoch link doi (WROOM song lai). */
            g_opus_a2dp_ready = true;
            return;
        case BT_LINK_STATUS_OPUS_STATS:
        case BT_LINK_STATUS_OPUS_START_FAILED:
        case BT_LINK_STATUS_A2DP_STREAMING:
            break;   /* chi hien thi tren console */
        case BT_LINK_STATUS_A2DP_CONNECTED: {
            {
                /* WROOM kem ten thiet bi sau ' | peer=' (text chi de hien
                 * thi nen thieu cung khong sao). */
                const char* kPeerMarker = " | peer=";
                const char* peer = std::strstr(text, kPeerMarker);
                std::string name =
                    peer ? std::string(peer + std::strlen(kPeerMarker)) : std::string();
                while (!name.empty() && (name.back() == ' ' || name.back() == '\r')) {
                    name.pop_back();
                }
                bool was_connected = g_a2dp_connected;
                std::string old_name;
                {
                    std::lock_guard<std::mutex> lock(g_a2dp_name_mutex);
                    old_name = g_a2dp_name;
                    g_a2dp_name = name;
                }
                g_a2dp_connected = true;
                /* WROOM lap lai trang thai A2DP dinh ky de S3 reboot nhanh
                 * van biet loa dang ket noi; chi hien console khi doi. */
                if (was_connected && name == old_name) {
                    queue_text = false;
                    return;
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
        }
        case BT_LINK_STATUS_A2DP_DISCONNECTED:
            if (!g_a2dp_connected) {
                queue_text = false;
                return;
            }
            g_a2dp_connected = false;
            {
                std::lock_guard<std::mutex> lock(g_a2dp_name_mutex);
                g_a2dp_name.clear();
            }
            break;
        case BT_LINK_STATUS_COMMAND_DONE:
            /* Chi status mang dung seq cua lenh dang cho moi la reply that.
             * Broadcast nen (heartbeat, opus stats, a2dp) dung seq 0. */
            if (std::strcmp(text, "cm02-event:connect-failed") == 0) {
                ble_store::ClearPendingConnect();
            }
            if (g_pending_reply && seq == g_pending_seq) {
                g_pending_reply = false;
                g_pending_command[0] = '\0';
            }
            break;
        case BT_LINK_STATUS_INFO:
            /* Heartbeat dinh ky cua WROOM: chi cap nhat liveness, khong dua
             * vao web console (tranh spam 1 dong/5 s). */
            if (std::strcmp(text, "link:hb") == 0) {
                return;
            }
            break;
        default:
            break;
    }
    if (queue_text) {
        QueueStatusText(text);
    }
}

void MarkWroomDown() {
    g_wroom_alive = false;
    g_heard_wroom = false;
    g_wroom_busy = false;
    g_remote_busy_since_us.store(0, std::memory_order_relaxed);
    if (g_a2dp_connected) {
        g_a2dp_connected = false;
        std::lock_guard<std::mutex> lock(g_a2dp_name_mutex);
        g_a2dp_name.clear();
    }
    ESP_LOGW(TAG, "WROOM link mat (%d ms khong co frame hop le)",
             BT_LINK_LINK_TIMEOUT_MS);
}

/* Frame MISO hop le tu WROOM (STATUS hoac HEARTBEAT filler): cap nhat
 * liveness va xu ly STATUS. Duoc goi khi dang giu g_spi_mutex. */
void HandleWroomFrame(const uint8_t* frame, uint16_t payload_len) {
    const uint8_t type = frame[2];
    const uint8_t seq = frame[3];
    const uint8_t* payload = frame + BT_LINK_HEADER_LEN;
    const int64_t now = esp_timer_get_time();
    g_last_rx_us = now;

    bool bumped = false;
    if (!g_wroom_alive) {
        g_wroom_alive = true;
        g_conn_epoch = static_cast<uint32_t>(g_conn_epoch) + 1u;
        bumped = true;
        ESP_LOGI(TAG, "WROOM link alive (SPI, heap %u)",
                 static_cast<unsigned>(esp_get_free_heap_size()));
    }
    if (type == BT_LINK_MSG_STATUS) {
        HandleStatus(seq, payload, payload_len, bumped);
    }
    /* HEARTBEAT / type khac: chi tinh la frame hop le de duy tri liveness. */
}

bool StartAccessPoint() {
    if (!WifiStation::GetInstance().StartSoftAp(
            BT_LINK_AP_SSID, BT_LINK_AP_PASSWORD, BT_LINK_AP_CHANNEL,
            BT_LINK_AP_MAX_CLIENTS)) {
        return false;
    }
    if (!g_ap_started) {
        g_ap_started = true;
        ESP_LOGI(TAG, "SoftAP %s san sang (web http://%s); WROOM link SPI %d Hz",
                 BT_LINK_AP_SSID, BT_LINK_AP_IP, BT_LINK_SPI_CLOCK_HZ);
        web_console::Notify(
            "[BT] WROOM link SPI; AP AI_BOT web http://192.168.4.1");
    }
    return true;
}

void IRAM_ATTR ReadyIsr(void*) {
    BaseType_t higher_woken = pdFALSE;
    if (g_ready_sem != nullptr) {
        xSemaphoreGiveFromISR(g_ready_sem, &higher_woken);
    }
    if (higher_woken == pdTRUE) {
        portYIELD_FROM_ISR();
    }
}

/* Cho WROOM READY = high (slave da arm DMA receive). Dung ISR + semaphore
 * thay polling vTaskDelay(1) vi FREERTOS_HZ=100 (1 tick = 10 ms). */
bool WaitSpiReady(TickType_t timeout) {
    const TickType_t start = xTaskGetTickCount();
    for (;;) {
        if (gpio_get_level(kReadyPin) == 1) {
            return true;
        }
        const TickType_t elapsed = xTaskGetTickCount() - start;
        if (elapsed >= timeout) {
            return false;
        }
        const TickType_t remain = timeout - elapsed;
        if (xSemaphoreTake(g_ready_sem, remain) != pdTRUE) {
            return false;
        }
        /* Thuc day co the do canh cu: kiem tra lai muc READY. */
    }
}

/* Sau khi gui xong 1 khung, WROOM post_trans_cb keo READY xuong. Phai
 * cho thay READY=0 truoc khi gui transaction ke tiep, neu khong co the
 * gui nham khi WROOM chua arm lai DMA (MISO se thanh rac/CRC loi). WROOM
 * giu READY thap >=100 us sau moi transaction de S3 kip thay. */
void WaitSpiReadyRelease() {
    while (xSemaphoreTake(g_ready_sem, 0) == pdTRUE) {
        /* Xoa token cu (canh len cua lan arm truoc). */
    }
    const int64_t start = esp_timer_get_time();
    while (gpio_get_level(kReadyPin) != 0) {
        if (esp_timer_get_time() - start > 5000) {
            static uint32_t release_timeouts;
            if (++release_timeouts <= 5 || (release_timeouts % 200) == 0) {
                ESP_LOGW(TAG, "WROOM READY khong ha sau transaction (lan %u)",
                         static_cast<unsigned>(release_timeouts));
            }
            return;
        }
        esp_rom_delay_us(5);
    }
}

/* Trao doi 1 frame full-duplex tren SPI (dang giu g_spi_mutex): MOSI gui
 * frame S3 -> WROOM, MISO nhan frame WROOM -> S3 (STATUS/HEARTBEAT) va xu ly
 * ngay. Moi transaction luon 524 byte ca hai chieu. */
SpiSendResult SpiExchangeLocked(uint8_t type, uint8_t seq, const void* payload,
                                uint16_t payload_len, TickType_t ready_timeout) {
    if (g_spi_dev == nullptr) {
        return kSpiNotReady;
    }
    const uint16_t total = bt_link_frame_build(
        g_spi_tx_frame, sizeof(g_spi_tx_frame), type, seq, payload, payload_len);
    if (total == 0) {
        return kSpiBuildError;
    }
    /* Padding sau CRC ve 0 cho du khung 524 byte tren SPI. */
    if (total < BT_LINK_FRAME_LEN) {
        std::memset(g_spi_tx_frame + total, 0, BT_LINK_FRAME_LEN - total);
    }
    if (!WaitSpiReady(ready_timeout)) {
        return kSpiReadyTimeout;
    }
    std::memset(g_spi_rx_frame, 0, sizeof(g_spi_rx_frame));
    spi_transaction_t trans{};
    trans.length = BT_LINK_FRAME_LEN * 8;
    trans.rxlength = BT_LINK_FRAME_LEN * 8;
    trans.tx_buffer = g_spi_tx_frame;
    trans.rx_buffer = g_spi_rx_frame;
    const esp_err_t err = spi_device_polling_transmit(g_spi_dev, &trans);
    WaitSpiReadyRelease();
    if (err != ESP_OK) {
        return kSpiTxError;
    }
    const int payload_len_rx =
        bt_link_frame_check(g_spi_rx_frame, BT_LINK_FRAME_LEN);
    if (payload_len_rx >= 0) {
        HandleWroomFrame(g_spi_rx_frame, static_cast<uint16_t>(payload_len_rx));
    } else {
        static uint32_t bad_miso;
        const uint32_t n = ++bad_miso;
        if (n <= 5 || (n % 200) == 0) {
            ESP_LOGW(TAG,
                     "SPI MISO frame khong hop le (lan %u, %02x %02x %02x %02x %02x %02x %02x %02x) - bo qua",
                     static_cast<unsigned>(n),
                     g_spi_rx_frame[0], g_spi_rx_frame[1], g_spi_rx_frame[2],
                     g_spi_rx_frame[3], g_spi_rx_frame[4], g_spi_rx_frame[5],
                     g_spi_rx_frame[6], g_spi_rx_frame[7]);
        }
    }
    return kSpiOk;
}

SpiSendResult SendSpiFrame(uint8_t type, uint8_t seq, const void* payload,
                           uint16_t payload_len, TickType_t mutex_wait,
                           TickType_t ready_timeout) {
    if (!g_ready || g_spi_mutex == nullptr || g_spi_dev == nullptr) {
        return kSpiNotReady;
    }
    if (xSemaphoreTake(g_spi_mutex, mutex_wait) != pdTRUE) {
        return kSpiMutexTimeout;
    }
    const SpiSendResult result =
        SpiExchangeLocked(type, seq, payload, payload_len, ready_timeout);
    xSemaphoreGive(g_spi_mutex);
    return result;
}

bool SendCommandFrame(uint8_t seq, const char* command) {
    char text[BT_LINK_TEXT_LEN];
    CopyText(text, sizeof(text), command);
    const uint16_t len = static_cast<uint16_t>(std::strlen(text) + 1);
    const SpiSendResult result = SendSpiFrame(
        BT_LINK_MSG_COMMAND, seq, text, len,
        pdMS_TO_TICKS(kControlMutexWaitMs),
        pdMS_TO_TICKS(kControlReadyTimeoutMs));
    if (result != kSpiOk) {
        ESP_LOGW(TAG, "COMMAND seq %u gui SPI that bai (result %d)",
                 static_cast<unsigned>(seq), static_cast<int>(result));
    }
    return result == kSpiOk;
}

/* Task poll bus SPI: khi khong co audio/lenh khac chiem bus, gui HEARTBEAT
 * moi 20 ms de nhan STATUS tren MISO; WROOM luon tra loi bang STATUS hoac
 * HEARTBEAT nen moi transaction thanh cong cung cap nhat liveness ca hai
 * phia. Khi audio dang chay, chinh cac transaction OPUS_DATA da dong vai tro
 * poll/status duy tri liveness, khong can gui them HEARTBEAT. */
void BtLinkBusTask(void*) {
    for (;;) {
        const int64_t now = esp_timer_get_time();
        /* Audio dang chay: bo HEARTBEAT de khong tranh mutex/READY voi
         * OPUS_DATA (xem g_last_audio_us). */
        const bool audio_active =
            g_last_audio_us != 0 &&
            now - g_last_audio_us < kAudioBusyWindowUs;
        if (!audio_active &&
            (g_last_rx_us == 0 ||
             now - g_last_rx_us >=
                 static_cast<int64_t>(kIdlePollIntervalMs) * 1000)) {
            SendSpiFrame(BT_LINK_MSG_HEARTBEAT, 0, nullptr, 0, 0,
                         pdMS_TO_TICKS(kPollReadyTimeoutMs));
        }
        const int64_t after = esp_timer_get_time();
        if (g_wroom_alive &&
            after - g_last_rx_us >
                static_cast<int64_t>(BT_LINK_LINK_TIMEOUT_MS) * 1000) {
            MarkWroomDown();
        }
        vTaskDelay(pdMS_TO_TICKS(kBusLoopMs));
    }
}

void BtLinkTask(void*) {
    char command[BT_LINK_TEXT_LEN];
    char status[BT_LINK_TEXT_LEN];
    int64_t last_ap_retry_us = 0;

    for (;;) {
        if (!g_ready) {
            vTaskDelay(pdMS_TO_TICKS(250));
            continue;
        }

        if (!g_ap_started) {
            const int64_t now = esp_timer_get_time();
            if (now - last_ap_retry_us >= 2000 * 1000) {
                last_ap_retry_us = now;
                StartAccessPoint();
            }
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
            ESP_LOGI(TAG, "SPI -> WROOM: %s (seq %u)", command,
                     static_cast<unsigned>(g_seq));
            SendCommandFrame(g_seq, command);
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
            SendCommandFrame(g_pending_seq, g_pending_command);
        }
        if (g_pending_reply && now - g_pending_us > g_pending_timeout_us) {
            g_pending_reply = false;
            g_pending_command[0] = '\0';
            web_console::Notify(
                "[WROOM] khong nhan duoc phan hoi SPI - kiem tra day SPI/READY");
        }
        vTaskDelay(pdMS_TO_TICKS(kBusLoopMs));
    }
}

}  // namespace

void BtLink::Start() {
    if (g_task != nullptr) {
        return;
    }
    g_tx_queue = xQueueCreate(kQueueLen, BT_LINK_TEXT_LEN);
    g_rx_queue = xQueueCreate(kStatusQueueLen, BT_LINK_TEXT_LEN);
    g_spi_mutex = xSemaphoreCreateMutex();
    g_ready_sem = xSemaphoreCreateBinary();
    if (g_tx_queue == nullptr || g_rx_queue == nullptr ||
        g_spi_mutex == nullptr || g_ready_sem == nullptr) {
        ESP_LOGE(TAG, "failed to create link queues/mutexes");
        return;
    }

    /* SPI2 master -> WROOM slave, mode 1 (xem BT_LINK_SPI_MODE trong
     * bt_link_protocol.h). Pins khong phai IOMUX cua SPI2 (SCLK 14 != 12)
     * -> route qua GPIO matrix. */
    spi_bus_config_t buscfg{};
    buscfg.mosi_io_num = BT_LINK_S3_SPI_MOSI_PIN;
    buscfg.miso_io_num = BT_LINK_S3_SPI_MISO_PIN;
    buscfg.sclk_io_num = BT_LINK_S3_SPI_SCK_PIN;
    buscfg.quadwp_io_num = -1;
    buscfg.quadhd_io_num = -1;
    buscfg.max_transfer_sz = BT_LINK_FRAME_LEN;
    buscfg.flags = SPICOMMON_BUSFLAG_MASTER | SPICOMMON_BUSFLAG_GPIO_PINS;
    esp_err_t err = spi_bus_initialize(kSpiHost, &buscfg, SPI_DMA_CH_AUTO);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "spi_bus_initialize: %s", esp_err_to_name(err));
    } else {
        spi_device_interface_config_t devcfg{};
        devcfg.clock_speed_hz = BT_LINK_SPI_CLOCK_HZ;
        devcfg.mode = BT_LINK_SPI_MODE;
        devcfg.spics_io_num = BT_LINK_S3_SPI_CS_PIN;
        devcfg.cs_ena_posttrans = 3;
        devcfg.queue_size = 3;
        err = spi_bus_add_device(kSpiHost, &devcfg, &g_spi_dev);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "spi_bus_add_device: %s", esp_err_to_name(err));
            g_spi_dev = nullptr;
        }
    }

    /* READY input + ISR (WROOM keo high khi da arm full-duplex DMA). */
    gpio_config_t io{};
    io.pin_bit_mask = 1ULL << BT_LINK_S3_SPI_READY_PIN;
    io.mode = GPIO_MODE_INPUT;
    io.pull_up_en = GPIO_PULLUP_DISABLE;
    io.pull_down_en = GPIO_PULLDOWN_ENABLE;
    io.intr_type = GPIO_INTR_POSEDGE;
    err = gpio_config(&io);
    if (err == ESP_OK) {
        const esp_err_t isr_err = gpio_install_isr_service(0);
        if (isr_err != ESP_OK && isr_err != ESP_ERR_INVALID_STATE) {
            ESP_LOGW(TAG, "gpio_install_isr_service: %s", esp_err_to_name(isr_err));
        }
        err = gpio_isr_handler_add(kReadyPin, ReadyIsr, nullptr);
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "READY GPIO setup: %s", esp_err_to_name(err));
    }

    /* SoftAP chi con cho web UI dien thoai (WROOM khong join Wi-Fi nua). */
    if (!StartAccessPoint()) {
        ESP_LOGW(TAG, "SoftAP chua san sang, se thu lai trong BtLinkTask");
    }

    g_ready = true;
    if (xTaskCreate(BtLinkBusTask, "bt_bus", 6144, nullptr, 3,
                    &g_bus_task) != pdPASS) {
        ESP_LOGE(TAG, "failed to create SPI bus task");
        g_ready = false;
        return;
    }
    if (xTaskCreate(BtLinkTask, "bt_link", 4096, nullptr, 2, &g_task) != pdPASS) {
        ESP_LOGE(TAG, "failed to create bt_link task");
        vTaskDelete(g_bus_task);
        g_bus_task = nullptr;
        g_ready = false;
    }
}

bool BtLink::SendPcmPacket(uint8_t type, const void* data, size_t length) {
    if ((type != BT_LINK_MSG_PCM_STOP && type != BT_LINK_MSG_OPUS_START &&
         type != BT_LINK_MSG_OPUS_DATA && type != BT_LINK_MSG_OPUS_END) ||
        length > BT_LINK_PCM_CHUNK_LEN ||
        (length > 0 && data == nullptr) || !g_ready ||
        g_spi_mutex == nullptr || g_spi_dev == nullptr) {
        return false;
    }

    uint8_t payload[BT_LINK_DATA_MAX_LEN];
    uint16_t payload_len = 0;
    if (type == BT_LINK_MSG_OPUS_DATA) {
        if (length == 0) {
            return false;
        }
        /* [seq u16 LE][Opus frame]: seq tang cho MOI frame (ke ca frame bi
         * drop) de mot frame mat hien ra dung la 1 gap -> WROOM PLC. */
        const uint16_t seq = g_opus_seq.fetch_add(1, std::memory_order_relaxed);
        payload[0] = static_cast<uint8_t>(seq & 0xFF);
        payload[1] = static_cast<uint8_t>((seq >> 8) & 0xFF);
        std::memcpy(payload + BT_LINK_OPUS_SEQ_LEN, data, length);
        payload_len = static_cast<uint16_t>(length + BT_LINK_OPUS_SEQ_LEN);
    } else if (type == BT_LINK_MSG_OPUS_START) {
        /* OPUS_START mo phien stream moi: WROOM dat lai baseline seq ve 0. */
        g_opus_seq.store(0, std::memory_order_relaxed);
        if (length > 0) {
            std::memcpy(payload, data, length);
        }
        payload_len = static_cast<uint16_t>(length);
    } else {
        if (length != 0) {
            return false;
        }
    }

    /* PCM_STOP duoc goi tu task dieu khien khi nguoi dung doi bai/dung:
     * khong duoc treo qua lau neu task stream dang gui. OPUS_DATA: cho rat
     * ngan, bo frame thay vi xep hang gay stall. */
    const TickType_t mutex_wait =
        (type == BT_LINK_MSG_PCM_STOP)
            ? pdMS_TO_TICKS(3000)
            : (type == BT_LINK_MSG_OPUS_DATA ? pdMS_TO_TICKS(12)
                                             : pdMS_TO_TICKS(200));
    /* READY timeout cho OPUS_DATA: 15 ms truoc day qua ngan khi mot
     * transaction khac (HEARTBEAT) vua chiem bus (0.84 ms SPI + xu ly
     * STATUS + re-arm DMA) hoac WROOM dang ma hoa SBC. Boost len 25 ms
     * de chi drop khi WROOM that su ket; frame 20 ms nen van kip. */
    const TickType_t ready_timeout =
        (type == BT_LINK_MSG_OPUS_DATA) ? pdMS_TO_TICKS(25)
                                        : pdMS_TO_TICKS(200);
    const SpiSendResult result =
        SendSpiFrame(type, 0, payload, payload_len, mutex_wait, ready_timeout);
    if (type == BT_LINK_MSG_OPUS_DATA) {
        /* Danh dau audio dang chay bat ke thanh cong/that bai: bt_bus se
         * nhin thay va khong chen HEARTBEAT giua cac frame. */
        g_last_audio_us = esp_timer_get_time();
    }
    if (result == kSpiOk) {
        return true;
    }
    if (result == kSpiNotReady) {
        return false;
    }
    if (result == kSpiBuildError) {
        ESP_LOGW(TAG, "frame build failed (type=%u, len=%u)",
                 static_cast<unsigned>(type),
                 static_cast<unsigned>(payload_len));
        return false;
    }
    if (type == BT_LINK_MSG_OPUS_DATA) {
        const uint32_t drops =
            g_spi_drops.fetch_add(1, std::memory_order_relaxed) + 1;
        if (drops % 100 == 1) {
            const char* why = (result == kSpiMutexTimeout) ? "mutex ban"
                              : (result == kSpiReadyTimeout)
                                  ? "WROOM READY timeout"
                                  : "tx error";
            ESP_LOGW(TAG, "OPUS_DATA SPI drop: %s (%u)", why,
                     static_cast<unsigned>(drops));
        }
        return true;    /* bo frame, stream tiep tuc */
    }
    switch (result) {
        case kSpiMutexTimeout:
            ESP_LOGW(TAG, "SPI mutex ban, bo qua type=%u",
                     static_cast<unsigned>(type));
            break;
        case kSpiReadyTimeout:
            ESP_LOGW(TAG, "WROOM READY timeout (type=%u)",
                     static_cast<unsigned>(type));
            break;
        case kSpiTxError:
            ESP_LOGW(TAG, "SPI transmit loi (type=%u)",
                     static_cast<unsigned>(type));
            break;
        default:
            break;
    }
    return false;
}

bool BtLink::SendCommand(const std::string& command) {
    Start();
    if (g_tx_queue == nullptr || command.empty() ||
        command.size() >= BT_LINK_TEXT_LEN) {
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
    return g_wroom_alive;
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
    return g_spi_drops.load(std::memory_order_relaxed);
}
