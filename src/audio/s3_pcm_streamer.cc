#include "s3_pcm_streamer.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

extern "C" {
#include "opus.h"
}

#include "audio_codec.h"
#include "bt_link.h"
#include "board.h"
#include "uart_console.h"

namespace {

constexpr char TAG[] = "S3PcmStream";

/* PCM mic: 24000 Hz mono 16-bit (SelectableAudioCodec doc INMP441 24 kHz,
 * da qua bandpass + gain) -> encode Opus -> TCP -> WROOM.
 * Mono 24 kHz: WROOM resample len 44.1k stereo cho A2DP; tiet kiem RAM +
 * CPU ca 2 ben (opus CELT fixed-point alloca ti le theo sample/frame). */
constexpr int      kOutRate      = 24000;
constexpr int      kOutChannels  = 1;
constexpr int      kOpusFrameSamples = 480;    /* 20 ms @ 24 kHz / kenh */
constexpr size_t   kOpusFramePcmBytes =
    kOpusFrameSamples * kOutChannels * sizeof(int16_t);   /* 960 B mono */
constexpr int      kOpusBitrate  = 24000;      /* bps mono: du cho giong noi */
constexpr size_t   kOpusOutBytes = 512;        /* 1 frame Opus toi da */
constexpr size_t   kFifoBytes    = 96 * 1024;  /* ~2 s PCM 24k mono (PSRAM) */

/* Stack task phai chua opus_encode (CELT fixed-point, alloca ~20-25 KB
 * o 24 kHz mono). Dat trong PSRAM 64 KB; fallback internal 40/32 KB. */
constexpr uint32_t kPsramStackBytes    = 64 * 1024;
constexpr uint32_t kTaskStackBytes     = 40 * 1024;
constexpr uint32_t kFallbackStackBytes = 32 * 1024;
/* Nhip 20 ms = 2 tick (CONFIG_FREERTOS_HZ=100) -> vTaskDelayUntil ngu that su. */
constexpr TickType_t kFrameTicks        = pdMS_TO_TICKS(20);
constexpr TickType_t kMaxPacingLagTicks = pdMS_TO_TICKS(400);

volatile bool s_stop_requested;
volatile bool s_active;
volatile bool s_paused;
volatile bool s_drop_opus_data;   /* debug: encode nhung khong gui TCP */

/* Chan doan stall: dem MicStep cham/tra 0 va SendPcmPacket cham, in ra
 * moi ~5 s. Stall da gap: 'goi' dung yen 2-4 s trong khi send path khong
 * bao gio EAGAIN -> can biet thoi gian ket trong MicStep (i2s read) hay
 * send (mutex/TCP). */
uint32_t s_dbg_mic_calls;
uint32_t s_dbg_mic_zero;
uint32_t s_dbg_mic_slow;      /* MicStep > 30 ms */
int64_t  s_dbg_mic_max_us;
uint32_t s_dbg_send_slow;     /* SendPcmPacket > 30 ms */
int64_t  s_dbg_send_max_us;
int64_t  s_dbg_last_us;

/* Vung nho task stream cap 1 lan (PSRAM), ping-pong 2 slot de khong bao gio
 * dung lai buffer cua task vua ket thuc trong luc no con chay vai lenh cuoi. */
constexpr int       kTaskSlots = 2;
StaticTask_t*       s_task_tcb[kTaskSlots];
StackType_t*        s_task_stack[kTaskSlots];
uint32_t            s_task_stack_bytes[kTaskSlots];
const char*         s_task_stack_where[kTaskSlots];
int                 s_task_slot = -1;   /* -1 = chua lan nao */
TaskHandle_t        s_task;

void WaitWhilePaused() {
    while (s_paused && !s_stop_requested) {
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

/* ------------------------------ PCM FIFO ------------------------------ */

/* Ring buffer that su: head/tail theo vong, KHONG memmove. Ban cu goi
 * Compact() (memmove toan bo `len` byte) moi lan Push ~40 ms -> o steady
 * state ~8-16 KB x 25 lan/s = hang tram KB/s PSRAM traffic an, nguon
 * corrupt lon nhat tren board PSRAM marginal (IDFGH-17930). */
struct PcmFifo {
    uint8_t* buf = nullptr;
    size_t   cap = 0;
    size_t   head = 0;   /* offset byte dau tien chua doc */
    size_t   len = 0;

    bool Init(size_t bytes) {
        buf = static_cast<uint8_t*>(heap_caps_malloc(bytes, MALLOC_CAP_SPIRAM));
        if (buf == nullptr) {
            buf = static_cast<uint8_t*>(heap_caps_malloc(bytes, MALLOC_CAP_8BIT));
        }
        if (buf == nullptr) {
            return false;
        }
        cap = bytes;
        return true;
    }

    size_t Free() const {
        return cap - len;
    }

    /* Ghi them byte vao cuoi FIFO (vong theo modulo cap). head < cap,
     * len <= cap -> head + len < 2*cap, mot phep tru la du. */
    size_t Push(const uint8_t* data, size_t n) {
        const size_t count = std::min(n, Free());
        if (count == 0) {
            return 0;
        }
        size_t wpos = head + len;
        if (wpos >= cap) {
            wpos -= cap;
        }
        const size_t first = std::min(count, cap - wpos);
        std::memcpy(buf + wpos, data, first);
        if (count > first) {
            std::memcpy(buf, data + first, count - first);
        }
        len += count;
        return count;
    }

    /* So byte lien tuc tu head (min(len, khoang cach toi cuoi buffer)).
     * Frame 960 B chi encode zero-copy khi Contiguous() >= frame bytes;
     * truong hop wrap quanh cuoi buffer thi di duong Pop memcpy. */
    size_t Contiguous() const {
        return std::min(len, cap - head);
    }

    const uint8_t* Data() const {
        return buf + head;
    }

    /* Vi tri byte ghi tiep theo vong (head + len co the >= cap). */
    size_t WritePos() const {
        size_t p = head + len;
        if (p >= cap) {
            p -= cap;
        }
        return p;
    }

    /* Xac nhan `n` byte vua duoc ghi truc tiep vao buf + WritePos()
     * (chi tang len, khong copy). Caller phai dam bao n <= Free(). */
    void Commit(size_t n) {
        len += n;
    }

    /* Tien head di n byte (n <= len), khong copy. */
    void Skip(size_t n) {
        head += n;
        if (head >= cap) {
            head -= cap;
        }
        len -= n;
    }

    /* Doc `n` byte dau ra (<= len); dst=nullptr chi nhay head.
     * head + n < 2*cap nen mot phep tru modulo la du. */
    void Pop(uint8_t* dst, size_t n) {
        if (n > len) {
            n = len;
        }
        if (dst != nullptr) {
            const size_t first = std::min(n, cap - head);
            std::memcpy(dst, buf + head, first);
            if (n > first) {
                std::memcpy(dst + first, buf, n - first);
            }
        }
        Skip(n);
    }
};

constexpr int kMicChunkSamples = 960;   /* 40 ms @ 24 kHz mono */
constexpr size_t kMicChunkBytes =
    kMicChunkSamples * sizeof(int16_t);  /* 1920 B */

/* Doc INMP441 qua codec->ReadInput (24 kHz mono 16-bit, da qua bandpass +
 * gain trong SelectableAudioCodec::Read) -> day thang vao FIFO.
 * mic_buf doc 1 lan: dat INTERNAL RAM (1920 B) de giam PSRAM write.
 * Tra ve 1 = da ghi PCM, 0 = chua co du lieu, 2 = FIFO gan day. */
int MicStep(int16_t* mic_buf, PcmFifo& fifo) {
    if (fifo.Free() < kOpusFramePcmBytes && fifo.len > 0) {
        return 2;
    }
    AudioCodec* codec = Board::GetInstance().GetAudioCodec();
    if (codec == nullptr) {
        vTaskDelay(pdMS_TO_TICKS(1));
        return 0;
    }
    /* Media OFF -> AudioService tat codec input sau ~15 s khong hoat dong.
     * Mic stream doc codec truc tiep (khong qua AudioService) nen phai tu
     * bat lai I2S RX, neu khong mic se im lang giua chung. */
    if (!codec->input_enabled()) {
        codec->EnableInput(true);
    }
    /* Fast path (~moi MicStep): doc mic ghi THANG vao vung trong lien tuc
     * cua FIFO (PSRAM), bo qua mic_buf + memcpy Push -> cat ~50% PSRAM
     * write con lai tren duong audio. wpos/head/len luon chan (head boi
     * so 960, len buoc 2 byte) nen dia chi int16 luon thang hang. */
    const size_t wpos = fifo.WritePos();
    const size_t room = std::min(fifo.Free(), fifo.cap - wpos);
    if (room >= kMicChunkBytes) {
        const int got = codec->ReadInput(
            reinterpret_cast<int16_t*>(fifo.buf + wpos), kMicChunkSamples);
        if (got <= 0) {
            vTaskDelay(pdMS_TO_TICKS(1));
            return 0;
        }
        fifo.Commit(static_cast<size_t>(got) * sizeof(int16_t));
        return 1;
    }
    /* wpos sat cuoi buffer (vung trong khong du 1 chunk): doc vao mic_buf
     * roi Push de FIFO tu wrap 2 doan. Hiếm: ~1 lan / 48 MicStep. */
    const int got = codec->ReadInput(mic_buf, kMicChunkSamples);
    if (got <= 0) {
        vTaskDelay(pdMS_TO_TICKS(1));
        return 0;
    }
    /* Read co the tra it hon requested (I2S underrun): chi push phan
     * sample that, tranh day du lieu stale cuoi buffer vao stream. */
    const size_t bytes = static_cast<size_t>(got) * sizeof(int16_t);
    const size_t pushed = fifo.Push(reinterpret_cast<const uint8_t*>(mic_buf),
                                    bytes);
    if (pushed < bytes) {
        ESP_LOGW(TAG, "FIFO day, drop %u byte PCM mic",
                 static_cast<unsigned>(bytes - pushed));
    }
    return 1;
}

/* MicStep + ghi nhan thong ke stall (goi tu vong lap chinh). */
int MicStepTimed(int16_t* mic_buf, PcmFifo& fifo) {
    const int64_t t0 = esp_timer_get_time();
    const int rc = MicStep(mic_buf, fifo);
    const int64_t dt = esp_timer_get_time() - t0;
    ++s_dbg_mic_calls;
    if (rc == 0) {
        ++s_dbg_mic_zero;
    }
    if (dt > 30000) {
        ++s_dbg_mic_slow;
        if (dt > s_dbg_mic_max_us) {
            s_dbg_mic_max_us = dt;
        }
    }
    return rc;
}

void RunMicStream() {
    s_dbg_last_us = esp_timer_get_time();
    PcmFifo fifo;
    if (!fifo.Init(kFifoBytes)) {
        ESP_LOGE(TAG, "Khong cap phat duoc FIFO PCM %u byte",
                 static_cast<unsigned>(kFifoBytes));
        UartConsole::Notify("[PCM] Khong du RAM cho buffer PCM.");
        return;
    }

    /* Opus encoder: 24 kHz mono, frame 20 ms, 24 kbps -> ~3 KB/s.
     * State ~25 KB dat trong INTERNAL RAM (khong phai PSRAM): board nay
     * co PSRAM AP gen3 marginal (S3 rev v0.2, IDFGH-17930) -> PSRAM heap
     * thinh thoang bi corrupt boi traffic mang/PSRAM dong thoi; encoder
     * la nan nhan lap lai nhieu nhat (silk/celt crash doc pointer rac).
     * opus_encoder_init tren buffer tu cap cho phep chon heap. */
    int opus_err = OPUS_OK;
    OpusEncoder* opus_enc = static_cast<OpusEncoder*>(
        heap_caps_malloc(opus_encoder_get_size(kOutChannels),
                         MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    const bool enc_internal = (opus_enc != nullptr);
    if (!enc_internal) {
        /* Internal RAM phan manh (khong con block ~25KB lien tuc) ->
         * fallback PSRAM: van dung duoc, chi mat lop bao ve corruption. */
        opus_enc = static_cast<OpusEncoder*>(
            heap_caps_malloc(opus_encoder_get_size(kOutChannels),
                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    }
    if (opus_enc != nullptr) {
        opus_err = opus_encoder_init(opus_enc, kOutRate, kOutChannels,
                                     OPUS_APPLICATION_VOIP);
    }
    if (opus_enc == nullptr || opus_err != OPUS_OK) {
        ESP_LOGE(TAG, "opus_encoder_init failed: %d", opus_err);
        UartConsole::Notify("[PCM] Khong khoi tao duoc Opus encoder.");
        heap_caps_free(opus_enc);
        heap_caps_free(fifo.buf);
        return;
    }
    if (!enc_internal) {
        ESP_LOGW(TAG, "Encoder state o PSRAM (internal RAM khong du block)");
    }
    ESP_LOGI(TAG, "Opus encoder: %d Hz, %d ch, %d byte state, %d kbps",
             kOutRate, kOutChannels, opus_encoder_get_size(kOutChannels),
             kOpusBitrate / 1000);
    /* Log dia chi buffer lon: khi heap corrupt, dump PSRAM se cho biet
     * block nao bi ghi de -> doi chieu voi dia chi nay. */
    ESP_LOGI(TAG, "Addr: fifo=%p stack=%p", fifo.buf,
             s_task_slot >= 0 ? static_cast<void*>(s_task_stack[s_task_slot])
                              : nullptr);
    opus_encoder_ctl(opus_enc, OPUS_SET_BITRATE(kOpusBitrate));
    /* Complexity 5 encode ~20+ ms/frame tren S3 -> vuot chu ky 20 ms,
     * vTaskDelayUntil luon overdue -> task chiem 100% CPU0, IDLE0 chet
     * doi va TWDT ban each 10 s. Complexity 3 du chat luong cho giong noi
     * 24 kbps ma encode ~5-8 ms. */
    opus_encoder_ctl(opus_enc, OPUS_SET_COMPLEXITY(3));
    opus_encoder_ctl(opus_enc, OPUS_SET_SIGNAL(OPUS_SIGNAL_VOICE));

    /* OPUS_START: [0]=channels, [1..2]=sample_rate (LE). */
    const uint8_t opus_start[3] = {
        static_cast<uint8_t>(kOutChannels),
        static_cast<uint8_t>(kOutRate & 0xFF),
        static_cast<uint8_t>((kOutRate >> 8) & 0xFF),
    };
    BtLink::ResetOpusA2dpReady();
    if (s_drop_opus_data) {
        /* Bisect: bo luon OPUS_START -> WROOM khong nhan gi, RX status
         * cung khong co -> stream = thuan encoder+mic+I2S, zero TCP. */
        ESP_LOGW(TAG, "pcmtx drop: bo OPUS_START, stream chi encode local");
    } else if (!BtLink::SendPcmPacket(BT_LINK_MSG_OPUS_START, opus_start,
                                     sizeof(opus_start))) {
        ESP_LOGE(TAG, "Khong gui duoc OPUS_START toi WROOM");
        UartConsole::Notify("[PCM] WROOM chua ket noi (chay cm04/cmc05 truoc).");
        opus_encoder_destroy(opus_enc);
        heap_caps_free(fifo.buf);
        return;
    }
    /* Cho WROOM bao "opus:a2dp-ready" (A2DP that su dang stream + decoder/
     * ring da san sang) truoc khi bom OPUS_DATA: neu bom som, ring WROOM
     * day va mat ~0.5-2 s audio dau. Timeout 5 s phong truong hop A2DP
     * loi/token lac -> van stream nhu cu. */
    /* Abort som neu TCP toi WROOM roi giua chung: khong the nhan
     * 'opus:a2dp-ready' nua, stream OPUS_DATA cung se fail. */
    for (int i = 0; i < 250 && !s_drop_opus_data &&
                        !BtLink::OpusA2dpReady() &&
                        !BtLink::WroomTcpConnected() &&
                        !s_stop_requested; ++i) {
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    if (!BtLink::WroomTcpConnected() && !s_stop_requested) {
        ESP_LOGW(TAG, "TCP toi WROOM roi truoc khi A2DP ready; dung stream");
        UartConsole::Notify("[PCM] Mat ket noi WROOM; da dung stream.");
        BtLink::SendPcmPacket(BT_LINK_MSG_PCM_STOP, nullptr, 0);
        opus_encoder_destroy(opus_enc);
        heap_caps_free(fifo.buf);
        return;
    }

    UartConsole::Notify("[PCM] Mic INMP441 -> bandpass -> Opus 24k mono -> WROOM -> Bluetooth");
    UartConsole::Notify("[PCM] Noi thu vao mic; dung bang 'stop' hoac cm03.");

    uint64_t packets = 0;
    uint64_t bytes_sent = 0;
    bool failed = false;
    bool logged_first_frame = false;
    /* Theo doi phien TCP toi WROOM: khi WROOM chu dong mat ket noi (WiFi
     * chop / reboot) roi tu noi lai, decoder phia WROOM da stop -> phai
     * gui lai OPUS_START truoc khi bom DATA tiep. Stream KHONG chet: van
     * lay mic + encode theo nhip, frame trong luc mat link bi drop. */
    uint32_t link_epoch = BtLink::ConnectionEpoch();
    bool link_was_down = false;
    int64_t link_down_since_us = 0;
    TickType_t next_wake = xTaskGetTickCount();
    /* Buffer encode khong dat tren stack: task nay da chiem stack cho
     * opus_encode alloca. */
    /* Cung de INTERNAL: buffer nho dung moi frame, giam PSRAM traffic
     * tren duong audio nong (PSRAM marginal - IDFGH-17930). */
    int16_t* opus_pcm = static_cast<int16_t*>(
        heap_caps_malloc(kOpusFramePcmBytes,
                         MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    uint8_t* opus_out = static_cast<uint8_t*>(
        heap_caps_malloc(kOpusOutBytes,
                         MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    int16_t* mic_buf = static_cast<int16_t*>(
        heap_caps_malloc(kMicChunkBytes,
                         MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    if (mic_buf == nullptr) {
        /* Internal phan manh -> fallback PSRAM (van dung, chi them traffic). */
        mic_buf = static_cast<int16_t*>(
            heap_caps_malloc(kMicChunkBytes,
                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    }
    ESP_LOGI(TAG, "Addr: opus_pcm=%p opus_out=%p mic_buf=%p enc_state=%p",
             static_cast<void*>(opus_pcm), static_cast<void*>(opus_out),
             static_cast<void*>(mic_buf),
             static_cast<void*>(opus_enc));
    if (opus_pcm == nullptr || opus_out == nullptr || mic_buf == nullptr) {
        ESP_LOGE(TAG, "Khong du RAM cho buffer Opus");
        UartConsole::Notify("[PCM] Khong du RAM cho buffer Opus.");
        heap_caps_free(opus_pcm);
        heap_caps_free(opus_out);
        heap_caps_free(mic_buf);
        BtLink::SendPcmPacket(BT_LINK_MSG_PCM_STOP, nullptr, 0);
        opus_encoder_destroy(opus_enc);
        heap_caps_free(fifo.buf);
        return;
    }

    /* Prefill: doc mic toi khi FIFO du ~8 frame hoac 400 vong, jitter dau. */
    for (int i = 0; i < 400 && fifo.len < kOpusFramePcmBytes * 8 &&
                        !s_stop_requested; ++i) {
        MicStepTimed(mic_buf, fifo);
    }
    ESP_LOGI(TAG, "Prefill %u byte PCM 24k mic, stack HWM=%u byte",
             static_cast<unsigned>(fifo.len),
             static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)));

    /* Encode + gui 1 frame Opus 20 ms tu FIFO. Tra ve false neu loi gui.
     * Zero-copy: frame 960 B nam gon trong FIFO (da la vung PSRAM) thi
     * encode doc thang tu do, chi Skip head - khong memcpy. Wrap quanh
     * cuoi buffer (~1 lan/2 s) hoac frame le thi moi qua opus_pcm. */
    auto drain_one_frame = [&]() -> bool {
        /* TCP toi WROOM dang down: bo luon opus_encode (tiet kiem ~25%
         * CPU0 trong suot outage co the keo dai phut) - mic van duoc doc
         * vao FIFO o nhanh MicStep, frame PCM nay discard, pace 20ms ben
         * duoi giu nhip de FIFO khong phinh. */
        if (!s_drop_opus_data && !BtLink::WroomTcpConnected()) {
            if (fifo.Contiguous() >= kOpusFramePcmBytes) {
                fifo.Skip(kOpusFramePcmBytes);
            } else {
                fifo.Pop(reinterpret_cast<uint8_t*>(opus_pcm),
                         kOpusFramePcmBytes);
            }
            if (!link_was_down) {
                link_was_down = true;
                link_down_since_us = esp_timer_get_time();
                UartConsole::Notify("[PCM] MAT KET NOI WROOM - stream tam dung gui, cho noi lai...");
            }
        } else {
        int enc_len;
        if (fifo.Contiguous() >= kOpusFramePcmBytes) {
            enc_len = opus_encode(
                opus_enc,
                reinterpret_cast<const int16_t*>(fifo.Data()),
                kOpusFrameSamples, opus_out, kOpusOutBytes);
            fifo.Skip(kOpusFramePcmBytes);
        } else {
            fifo.Pop(reinterpret_cast<uint8_t*>(opus_pcm),
                     kOpusFramePcmBytes);
            enc_len = opus_encode(opus_enc, opus_pcm, kOpusFrameSamples,
                                  opus_out, kOpusOutBytes);
        }
        if (enc_len < 0) {
            /* Rate-limit: loi lap lai hang chuc lan/s se ngam UART va
             * tao churn log; chi can vai mau de chan doan. */
            static int s_enc_err_count = 0;
            if (++s_enc_err_count <= 3 || (s_enc_err_count % 100) == 0) {
                ESP_LOGW(TAG, "opus_encode loi %d (lan %d)", enc_len,
                         s_enc_err_count);
            }
            return true;
        }
        if (enc_len == 0) {
            return true;    /* frame rong: bo qua, khong huy stream */
        }
        /* Debug bisect: 'pcmtx drop' -> bo qua send TCP, chi encode. Dung
         * de tach thu pham heap corrupt giua duong lwIP/TCP va encoder. */
        if (!s_drop_opus_data) {
            if (!BtLink::WroomTcpConnected()) {
                /* TCP dang down: van encode + pace, frame nay drop. */
                if (!link_was_down) {
                    link_was_down = true;
                    link_down_since_us = esp_timer_get_time();
                    UartConsole::Notify("[PCM] MAT KET NOI WROOM - stream tam dung gui, cho noi lai...");
                }
            } else {
                const uint32_t epoch = BtLink::ConnectionEpoch();
                if (epoch != link_epoch) {
                    /* Session TCP moi: decoder WROOM da reset -> OPUS_START
                     * lai, neu khong frame DATA bi bo "chua co OPUS_START".
                     * Chi commit epoch SAU KHI START gui duoc: fail thi
                     * frame sau lai thu, khong bao gio DATA truoc START. */
                    BtLink::ResetOpusA2dpReady();
                    if (BtLink::SendPcmPacket(BT_LINK_MSG_OPUS_START, opus_start,
                                              sizeof(opus_start))) {
                        link_epoch = epoch;
                        link_was_down = false;
                        const int64_t down_s = link_down_since_us > 0
                            ? (esp_timer_get_time() - link_down_since_us) / 1000000
                            : 0;
                        char note[96];
                        std::snprintf(note, sizeof(note),
                                      "[PCM] WROOM TCP moi - da gui lai OPUS_START, stream tiep tuc (mat link %llds).",
                                      static_cast<long long>(down_s));
                        UartConsole::Notify(note);
                    } else {
                        /* TCP rot dung luc nay: khong giet stream, danh dau
                         * down - frame sau se thu OPUS_START lai. */
                        link_was_down = true;
                        link_down_since_us = esp_timer_get_time();
                    }
                }
                /* Chi bom DATA khi START da xong (epoch khop): tranh
                 * DATA toi WROOM truoc OPUS_START -> bi bo. */
                if (link_epoch == epoch) {
                    const int64_t send_t0 = esp_timer_get_time();
                    const bool pcm_sent =
                        BtLink::SendPcmPacket(BT_LINK_MSG_OPUS_DATA, opus_out,
                                              static_cast<size_t>(enc_len));
                    const int64_t send_dt = esp_timer_get_time() - send_t0;
                    if (send_dt > 30000) {
                        ++s_dbg_send_slow;
                        if (send_dt > s_dbg_send_max_us) {
                            s_dbg_send_max_us = send_dt;
                        }
                    }
                    if (!pcm_sent && BtLink::WroomTcpConnected()) {
                        /* TCP van up ma send loi -> loi that, huy stream
                         * nhu cu. Neu TCP vua rot thi frame sau di nhanh
                         * link_was_down. */
                        return false;
                    }
                }
            }
        }
        if (!logged_first_frame) {
            /* Do sau stack thuc te cua opus_encode. */
            logged_first_frame = true;
            ESP_LOGI(TAG,
                     "Frame Opus dau tien: %d byte, stack HWM=%u byte, free heap=%u byte",
                     enc_len,
                     static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)),
                     static_cast<unsigned>(esp_get_free_heap_size()));
        }
        ++packets;
        bytes_sent += static_cast<uint64_t>(enc_len);
        }
        /* 1 frame = 20 ms audio. vTaskDelayUntil ngu that su theo tick;
         * neu tre qua (WiFi/encode) thi bo qua phan bu de khong burst. */
        vTaskDelayUntil(&next_wake, kFrameTicks);
        if (xTaskGetTickCount() - next_wake > kMaxPacingLagTicks) {
            next_wake = xTaskGetTickCount();
        }
        return true;
    };

    while (!s_stop_requested) {
        WaitWhilePaused();
        if (s_stop_requested) {
            break;
        }

        /* Drain FIFO theo nhip thoi gian thuc: moi 960 B PCM = 1 frame
         * Opus 20 ms (24 kHz mono). */
        while (!s_stop_requested && fifo.len >= kOpusFramePcmBytes) {
            if (!drain_one_frame()) {
                failed = true;
                break;
            }
        }
        if (failed || s_stop_requested) {
            break;
        }

        /* Mic stream khong co "het file": doc them khi FIFO con trong.
         * Neu gan day thi vong drain o tren se tu hut. */
        if (fifo.Free() < kOpusFramePcmBytes * 4 && fifo.len > 0) {
            vTaskDelay(pdMS_TO_TICKS(2));
            continue;
        }
        MicStepTimed(mic_buf, fifo);

        /* Debug stall 5 s/lan: mic_* = so lan doc mic cham/tra rong,
         * send_* = SendPcmPacket cham. Phan biet stall do I2S hay TCP. */
        const int64_t now_us = esp_timer_get_time();
        if (now_us - s_dbg_last_us >= 5000000) {
            s_dbg_last_us = now_us;
            ESP_LOGI(TAG,
                     "dbg: mic %u lan (%u rong, %u cham>%ldms max), send cham %u (max %ldms)",
                     (unsigned)s_dbg_mic_calls, (unsigned)s_dbg_mic_zero,
                     (unsigned)s_dbg_mic_slow, (long)(s_dbg_mic_max_us / 1000),
                     (unsigned)s_dbg_send_slow, (long)(s_dbg_send_max_us / 1000));
            s_dbg_mic_calls = s_dbg_mic_zero = s_dbg_mic_slow = 0;
            s_dbg_send_slow = 0;
            s_dbg_mic_max_us = s_dbg_send_max_us = 0;
        }
    }

    if (failed || s_stop_requested) {
        BtLink::SendPcmPacket(BT_LINK_MSG_PCM_STOP, nullptr, 0);
        if (failed) {
            ESP_LOGE(TAG, "Opus stream failed sau %llu goi", packets);
            UartConsole::Notify("[PCM] Gui Opus that bai; xem log S3.");
        } else {
            UartConsole::Notify("[PCM] Da dung mic stream.");
        }
    } else {
        BtLink::SendPcmPacket(BT_LINK_MSG_OPUS_END, nullptr, 0);
    }
    ESP_LOGI(TAG, "Opus xong: %llu goi, %llu byte, stack HWM=%u byte",
             packets, bytes_sent,
             static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)));

    heap_caps_free(opus_out);
    heap_caps_free(opus_pcm);
    heap_caps_free(mic_buf);
    opus_encoder_destroy(opus_enc);
    heap_caps_free(fifo.buf);
}

void MicStreamTask(void*) {
    RunMicStream();
    s_active = false;
    s_task = nullptr;
    vTaskDelete(nullptr);
}

/* Cap stack dat o vung nho chi dinh, canh 16 byte: FreeRTOS assert dia chi goc
 * cua static stack phai chia het cho portBYTE_ALIGNMENT (Xtensa = 16). */
StackType_t* AllocAlignedStack(uint32_t bytes, uint32_t caps) {
    void* raw = heap_caps_malloc(bytes + portBYTE_ALIGNMENT, caps);
    if (raw == nullptr) {
        return nullptr;
    }
    const uintptr_t aligned =
        (reinterpret_cast<uintptr_t>(raw) + (portBYTE_ALIGNMENT - 1)) &
        ~static_cast<uintptr_t>(portBYTE_ALIGNMENT - 1);
    return reinterpret_cast<StackType_t*>(aligned);
}

/* Cap (1 lan cho moi slot) vung stack cua task stream.
 * Thu tu: INTERNAL 32 KB truoc (stack traffic = PSRAM traffic nong, nguon
 * corrupt chinh tren PSRAM marginal - IDFGH-17930) -> PSRAM 64 KB ->
 * internal 40 KB -> xTaskCreate fallback. Peak do duoc ~22.6 KB nen 32 KB
 * du margin; neu internal khong du block thi roi ve PSRAM nhu cu. */
bool EnsureStreamTaskMemory(int slot) {
    if (s_task_tcb[slot] == nullptr) {
        s_task_tcb[slot] = static_cast<StaticTask_t*>(
            heap_caps_malloc(sizeof(StaticTask_t), MALLOC_CAP_INTERNAL));
    }
    if (s_task_stack[slot] == nullptr) {
        s_task_stack[slot] = AllocAlignedStack(kFallbackStackBytes,
                                               MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (s_task_stack[slot] != nullptr) {
            s_task_stack_bytes[slot] = kFallbackStackBytes;
            s_task_stack_where[slot] = "internal 32KB";
        }
    }
    if (s_task_stack[slot] == nullptr) {
        s_task_stack[slot] = AllocAlignedStack(kPsramStackBytes,
                                               MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (s_task_stack[slot] != nullptr) {
            s_task_stack_bytes[slot] = kPsramStackBytes;
            s_task_stack_where[slot] = "PSRAM";
        }
    }
    if (s_task_stack[slot] == nullptr) {
        s_task_stack[slot] = AllocAlignedStack(kTaskStackBytes,
                                               MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (s_task_stack[slot] != nullptr) {
            s_task_stack_bytes[slot] = kTaskStackBytes;
            s_task_stack_where[slot] = "internal";
            ESP_LOGW(TAG, "Khong du RAM cho stack; dung internal %u byte",
                     static_cast<unsigned>(kTaskStackBytes));
        }
    }
    return s_task_tcb[slot] != nullptr && s_task_stack[slot] != nullptr;
}

}  // namespace

static bool LaunchStreamTask() {
    s_stop_requested = false;
    s_paused = false;
    s_active = true;

    /* Doi slot moi lan chay: tranh dung lai vung stack cua task vua ket thuc
     * (task cu con vai lenh cuoi truoc vTaskDelete). */
    s_task_slot = (s_task_slot + 1) % kTaskSlots;
    BaseType_t created = pdFAIL;
    if (EnsureStreamTaskMemory(s_task_slot)) {
        ESP_LOGI(TAG, "Stack task stream: %u byte o %s",
                 static_cast<unsigned>(s_task_stack_bytes[s_task_slot]),
                 s_task_stack_where[s_task_slot]);
        s_task = xTaskCreateStatic(MicStreamTask, "s3_mic_stream",
                                   s_task_stack_bytes[s_task_slot] / sizeof(StackType_t),
                                   nullptr, 10, s_task_stack[s_task_slot],
                                   s_task_tcb[s_task_slot]);
        created = s_task != nullptr ? pdPASS : pdFAIL;
    } else {
        ESP_LOGW(TAG, "Khong cap duoc stack static (%u byte PSRAM / %u byte internal)",
                 static_cast<unsigned>(kPsramStackBytes),
                 static_cast<unsigned>(kTaskStackBytes));
    }
    if (created != pdPASS) {
        /* Du phong cuoi: xTaskCreate (stack cap tu heap noi bo). */
        created = xTaskCreate(MicStreamTask, "s3_mic_stream", kFallbackStackBytes,
                              nullptr, 10, &s_task);
    }
    if (created != pdPASS) {
        s_active = false;
        s_task = nullptr;
        ESP_LOGE(TAG, "Khong tao duoc mic stream task (heap int=%u max=%u)",
                 static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                 static_cast<unsigned>(heap_caps_get_largest_free_block(
                     MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)));
        UartConsole::Notify("[PCM] Khong du RAM tao task stream.");
        return false;
    }
    return true;
}

bool S3PcmStreamer::StartMic() {
    if (s_active) {
        return false;
    }
    AudioCodec* codec = Board::GetInstance().GetAudioCodec();
    if (codec == nullptr ||
        codec->GetAudioInputType() != AudioInputType::kInmp441) {
        UartConsole::Notify("[PCM] Mic test can input_type=mic (go: input_type mic).");
        return false;
    }
    return LaunchStreamTask();
}

void S3PcmStreamer::Stop() {
    if (!s_active) {
        return;
    }
    s_stop_requested = true;
    s_paused = false;
    BtLink::SendPcmPacket(BT_LINK_MSG_PCM_STOP, nullptr, 0);
}

void S3PcmStreamer::SetPaused(bool paused) {
    s_paused = paused;
}

bool S3PcmStreamer::IsActive() {
    return s_active;
}

void S3PcmStreamer::SetDropOpusData(bool drop) {
    s_drop_opus_data = drop;
}
