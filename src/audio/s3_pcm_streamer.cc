#include "s3_pcm_streamer.h"

#include <algorithm>
#include <cmath>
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
#include "web/web_console.h"

namespace {

constexpr char TAG[] = "S3PcmStream";

/* PCM mic: 24000 Hz mono 16-bit (SelectableAudioCodec doc INMP441 24 kHz,
 * da qua bandpass + gain) -> encode Opus -> SPI -> WROOM.
 * Mono 24 kHz: WROOM resample len 44.1k stereo cho A2DP; tiet kiem RAM +
 * CPU ca 2 ben (opus CELT fixed-point alloca ti le theo sample/frame). */
constexpr int      kOutRate      = 24000;
constexpr int      kOutChannels  = 1;
constexpr int      kOpusFrameSamples = 480;    /* 20 ms @ 24 kHz / kenh */
constexpr size_t   kOpusFramePcmBytes =
    kOpusFrameSamples * kOutChannels * sizeof(int16_t);   /* 960 B mono */
constexpr int      kOpusBitrate  = CONFIG_WROOM_VOICE_BITRATE;
constexpr size_t   kOpusOutBytes = 512;        /* 1 frame Opus toi da */
constexpr size_t   kFifoBytes    = 32 * 1024;  /* ~0.7 s PCM 24k mono (PSRAM) — giam lap day internal RAM neu PSRAM bi pha mui */
/* FIFO rieng cho nguon nhac/radio (PushPcm): HLS phat theo cum ~2 s/segment
 * + playlist refetch -> PCM den theo dot, khong phai deu. FIFO nho (24 KB ~
 * 0.5 s) khong hap thu duoc do giat nay -> encoder doi FIFO -> mat frame SPI
 * 200-2500 ms -> WROOM underrun -> tieng giat (do thuc te tren VOV3 HLS).
 * 96 KB ~ 2 s: du dem dot HLS, van nam trong PSRAM (con ~4 MB free).
 * Doi lai: backlog = tre them ~1.5-2 s so voi truoc (radio khong quan
 * trong; voice AI van uu tien nho VoiceStreamBlocking). */
constexpr size_t   kPcmFifoBytes = 160 * 1024;
/* Nguong "giu trong" cua FIFO: PushPcm block khi phan con trong < bytes +
 * 40 KB (~25 % FIFO) => FIFO thuong giu ~3.3 s audio. 96 KB/12 KB truoc
 * day khong du cho VOV (shotcast/HLS burst + playlist refetch): sau ~1
 * phut FIFO day -> block 5 s -> drop -> "VOV phat mot thoi gian bi giat
 * lac". PSRAM con >4 MB nen 160 KB khong dang ke. */
constexpr size_t   kPcmFifoHighWaterFree = 40 * 1024;

/* Stack task phai chua opus_encode (CELT fixed-point, alloca ~20-25 KB
 * o 24 kHz mono). Uu tien PSRAM stack de tiet kiem internal RAM:
 * 32 KB internal chiet het DRAM, khien free SRAM xuong ~419 byte khi test
 * mic. PSRAM co 8 MB, bo 32 KB stack khong tac dong.
 *
 * 24 KB -> 32 KB: dinh muc 24 KB chi do duoc tren duong MIC (VOIP,
 * "Frame Opus dau tien ... stack HWM"), con duong nhac/radio dung
 * OPUS_APPLICATION_AUDIO (band CELT 20 ms + alloca lon hon) va chay voi
 * encoder state trong PSRAM; peak 22.6/24 KB = chi con 1.4 KB du phong.
 * Tran stack ghi xuong duoi vung stack = ghi de metadata heap PSRAM ngay
 * sau no -> bieu hien rat kho doan (panic trong tlsf_walk_pool hoac trong
 * mot task khac, vd wakenet). PSRAM con 4.4 MB nen bo them 8 KB la re.
 * Ha xuong lai chi khi co log stack HWM thuc te cua duong nhac/radio. */
constexpr uint32_t kPsramStackBytes    = 32 * 1024;  /* PSRAM stack 32 KB */
constexpr uint32_t kTaskStackBytes     = 24 * 1024;  /* internal fallback 24 KB */
constexpr uint32_t kFallbackStackBytes = 24 * 1024;  /* xTaskCreate fallback 24 KB */
/* Nhip 20 ms = 2 tick (CONFIG_FREERTOS_HZ=100) -> vTaskDelayUntil ngu that su. */
constexpr TickType_t kFrameTicks        = pdMS_TO_TICKS(20);
constexpr TickType_t kMaxPacingLagTicks = pdMS_TO_TICKS(400);
/* QUAN TRONG: voi CONFIG_FREERTOS_HZ=100 thi pdMS_TO_TICKS(1..9) = 0 va
 * vTaskDelay(0) KHONG ngu -> vong cho thanh busy-loop chiem 100% CPU.
 * Truoc day vong cho FIFO trong PushPcm va vong "chua co frame" cua task
 * stream dung pdMS_TO_TICKS(5)/pdMS_TO_TICKS(2) = 0 tick, nen task stream
 * (prio 10) va task phat (prio 6) quay lien tuc: IDLE1 bi doi -> task_wdt,
 * IDLE1/CPU1 khong con thoi gian cho task wake word (prio 3) -> khong goi
 * duoc AI khi dang phat tin tuc/nhac, va tieng bi ngat quang.
 * Moi cho cho ngan phai dung it nhat 1 tick (10 ms). */
constexpr TickType_t kShortSleepTicks   = 1;

volatile bool s_stop_requested;
volatile bool s_active;
volatile bool s_paused;
volatile bool s_drop_opus_data;   /* debug: encode nhung khong gui SPI */

/* Chan doan stall: dem MicStep cham/tra 0 va SendPcmPacket cham, in ra
 * moi ~5 s. Stall da gap: 'goi' dung yen 2-4 s trong khi send path khong
 * bao gio EAGAIN -> can biet thoi gian ket trong MicStep (i2s read) hay
 * send (mutex/SPI). */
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
            /* KHONG fallback sang internal RAM: FIFO 32 KB o internal se
             * chiet het DRAM, khien free SRAM xuong ~331 byte va het he thong.
             * Neu PSRAM khong du block, bao loi va bo stream. */
            ESP_LOGE(TAG, "Khong cap phat duoc %u byte PSRAM cho FIFO PCM",
                     static_cast<unsigned>(bytes));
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

/* ------------------- Nguon PCM thu 2: music/radio ------------------- */
/* Cung encoder 24 kHz mono voi mic, nhung du lieu do AudioCodec::Write
 * day vao (PushPcm) thay vi doc I2S. FIFO + mutex rieng vi producer la
 * task audio player, khong phai task stream. */
constexpr int      kPcmBitrate       = CONFIG_WROOM_PCM_BITRATE;
/* Complexity 3 giong nhu mic stream: do duoc complexity 5 > 20 ms/frame
 * tren S3 -> vuot chu ky 20 ms, task chiem 100% CPU va TWDT ban. */
constexpr int      kPcmComplexity    = 3;
constexpr int      kPcmIdleStopMs    = 12000;   /* het nhac -> OPUS_END */
/* Dai truc tuyen: HTTP stream dut do WiFi flap / server dong ket noi la
 * chuyen thuong — SourceDataLoop tu noi lai va PCM se chay tiep. Timeout
 * 12 s cu giet stream giua chung (log: "PCM -> WROOM xong: 4949 goi (het
 * du lieu)" sau ~99 s phat VOV1). Cho toi da 10 phut; khi user Stop()
 * radio, Esp32Radio xoa co live -> timeout 12 s thuong ket thuc stream. */
constexpr int      kPcmIdleStopLiveMs = 600000;
constexpr int64_t  kPcmPushWaitMaxUs = 8000000; /* chan an toan: 8 s (truoc 5 s -> drop khi burst HLS) */
constexpr int64_t  kPcmLaunchRetryUs = 3000000; /* 3 s sau khi launch fail */

PcmFifo            s_pcm_fifo;                  /* 24 kHz mono, PSRAM */
SemaphoreHandle_t  s_pcm_mutex;
volatile bool      s_pcm_source;      /* true = task dang phuc vu s_pcm_fifo */
volatile bool      s_pcm_live;        /* true = nguon la dai truc tuyen */
volatile bool      s_pcm_restart;     /* phai gui lai OPUS_START */
volatile bool      s_pcm_launching;   /* dang tao task, tranh launch trung */
volatile bool      s_voice_active;    /* voice AI dang forward Opus */
volatile int64_t   s_voice_last_us;   /* lan cuoi con thay goi voice */
volatile int64_t   s_pcm_last_push_us;
int64_t            s_pcm_launch_block_us;
volatile int64_t   s_pcm_wait_max_us;   /* cho FIFO lau nhat (chan doan pace) */

/* ---------- Resampler PCM tong quat (44.1/48 kHz -> 24 kHz) ----------
 * OpusResampler (SILK) KHONG dung duoc cho duong nay:
 *   - 48000 -> 24000: nhanh decoder chi nhan input 8/12/16 kHz
 *   - 44100, 32000, 22050...: SILK khong ho tro o bat ky nhanh nao
 * Truoc day PushPcm goi Configure() lai moi packet khi that bai ->
 * "Failed to initialize resampler" ~130 lan/s va nhac/radio phat nhanh
 * ~2x (48k bi coi la 24k).
 * Polyphase 16 tap / 256 pha: bang he so tinh 1 lan khi doi sample rate
 * (8 KB PSRAM), dung duoc cho moi ty le 8..48 kHz -> 24 kHz. */
constexpr int kRsTaps   = 16;
constexpr int kRsHalf   = kRsTaps / 2;    /* so mau lich su */
constexpr int kRsPhases = 256;            /* pha trong 1 mau input */
constexpr double kRsPi  = 3.14159265358979323846;

struct PcmResampler {
    int16_t* coefs;      /* [kRsPhases][kRsTaps] Q15 */
    int16_t* hist;       /* kRsHalf mau cuoi cua block truoc */
    int16_t* buf_in;     /* hist + data + pad */
    int16_t* buf_out;    /* PCM sau resample */
    size_t   in_cap;     /* samples */
    size_t   out_cap;    /* samples */
    int      in_rate;
    int      out_rate;
    uint32_t pos_q16;    /* vi tri mau ra tiep theo trong block hien tai */
    int      fail_rate;  /* da bao loi cho rate nay (tranh spam log) */
};
PcmResampler s_rs = {};

static bool RsBuildCoefs(PcmResampler& rs, int in_rate, int out_rate) {
    if (rs.coefs == nullptr) {
        rs.coefs = static_cast<int16_t*>(
            heap_caps_malloc(static_cast<size_t>(kRsPhases) * kRsTaps *
                                 sizeof(int16_t),
                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (rs.coefs == nullptr) {
            return false;
        }
    }
    const double ratio = static_cast<double>(out_rate) / in_rate;
    /* cat o 0.5 * ty le (Nyquist cua ben thap hon), chua 2% mep */
    const double cut = 0.5 * (ratio < 1.0 ? ratio : 1.0) * 0.98;
    for (int p = 0; p < kRsPhases; ++p) {
        const double frac = static_cast<double>(p) / kRsPhases;
        double c[kRsTaps];
        double sum = 0.0;
        for (int m = 0; m < kRsTaps; ++m) {
            const double i = m - kRsHalf;          /* -8..7 */
            const double x = frac - i;
            const double s = (std::fabs(x) < 1e-9)
                ? 2.0 * cut
                : std::sin(2.0 * kRsPi * cut * x) / (kRsPi * x);
            /* cua so Blackman tren 16 tap */
            const double w = 0.42 + 0.5 * std::cos(kRsPi * i / kRsHalf) +
                             0.08 * std::cos(2.0 * kRsPi * i / kRsHalf);
            c[m] = s * w;
            sum += c[m];
        }
        if (std::fabs(sum) < 1e-9) {
            return false;
        }
        for (int m = 0; m < kRsTaps; ++m) {
            long v = std::lrint(c[m] / sum * 32768.0);
            if (v > 32767) v = 32767;
            if (v < -32768) v = -32768;
            rs.coefs[p * kRsTaps + m] = static_cast<int16_t>(v);
        }
    }
    return true;
}

static bool RsPrepare(PcmResampler& rs, int in_rate, int out_rate,
                      size_t samples) {
    if (rs.in_rate != in_rate || rs.out_rate != out_rate) {
        if (!RsBuildCoefs(rs, in_rate, out_rate)) {
            return false;
        }
        rs.in_rate  = in_rate;
        rs.out_rate = out_rate;
        rs.pos_q16  = 0;
        if (rs.hist != nullptr) {
            std::memset(rs.hist, 0, kRsHalf * sizeof(int16_t));
        }
    }
    if (rs.hist == nullptr) {
        rs.hist = static_cast<int16_t*>(
            heap_caps_malloc(kRsHalf * sizeof(int16_t),
                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (rs.hist == nullptr) {
            return false;
        }
        std::memset(rs.hist, 0, kRsHalf * sizeof(int16_t));
    }
    const size_t need_in = kRsHalf + samples + kRsTaps + 1;
    if (need_in > rs.in_cap) {
        int16_t* p = static_cast<int16_t*>(
            heap_caps_malloc(need_in * sizeof(int16_t),
                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (p == nullptr) {
            return false;
        }
        heap_caps_free(rs.buf_in);
        rs.buf_in = p;
        rs.in_cap = need_in;
    }
    const size_t need_out =
        samples * static_cast<size_t>(out_rate) / static_cast<size_t>(in_rate) + 8;
    if (need_out > rs.out_cap) {
        int16_t* p = static_cast<int16_t*>(
            heap_caps_malloc(need_out * sizeof(int16_t),
                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (p == nullptr) {
            return false;
        }
        heap_caps_free(rs.buf_out);
        rs.buf_out = p;
        rs.out_cap = need_out;
    }
    return true;
}

/* Tra ve so mau da tao trong rs.buf_out (0 = khong tao duoc). */
static int RsProcess(PcmResampler& rs, const int16_t* data, int samples) {
    const uint64_t step_q16 =
        (static_cast<uint64_t>(rs.in_rate) << 16) / rs.out_rate;
    std::memcpy(rs.buf_in, rs.hist, kRsHalf * sizeof(int16_t));
    std::memcpy(rs.buf_in + kRsHalf, data, samples * sizeof(int16_t));
    std::memset(rs.buf_in + kRsHalf + samples, 0,
                (kRsTaps + 1) * sizeof(int16_t));

    const uint64_t limit = static_cast<uint64_t>(samples) << 16;
    uint64_t pos = rs.pos_q16;
    int produced = 0;
    int16_t* out = rs.buf_out;
    while (pos < limit) {
        const int j  = static_cast<int>(pos >> 16);
        const int ph = static_cast<int>((pos >> 8) & (kRsPhases - 1));
        const int16_t* c = rs.coefs + ph * kRsTaps;
        const int16_t* x = rs.buf_in + j;   /* x[m] = buf_in[j + m] */
        int32_t acc = 0;
        for (int m = 0; m < kRsTaps; ++m) {
            acc += static_cast<int32_t>(c[m]) * x[m];
        }
        int32_t v = acc >> 15;
        if (v > 32767) v = 32767;
        if (v < -32768) v = -32768;
        out[produced++] = static_cast<int16_t>(v);
        pos += step_q16;
    }
    rs.pos_q16 = static_cast<uint32_t>(pos - limit);

    if (samples >= kRsHalf) {
        std::memcpy(rs.hist, data + samples - kRsHalf,
                    kRsHalf * sizeof(int16_t));
    } else {
        std::memmove(rs.hist, rs.hist + samples,
                     (kRsHalf - samples) * sizeof(int16_t));
        std::memcpy(rs.hist + kRsHalf - samples, data,
                    samples * sizeof(int16_t));
    }
    return produced;
}

/* Voice AI giu doc quyen PCM (mic test / nhac / radio) trong luc TTS.
 * Quyen do chi duoc nha khi SelectableAudioCodec::EndCompressedStream()
 * duoc goi (ResetDecoder / tat mic test). Nhung khi server khong gui lenh
 * stop, hoac OPUS_END bi rot, co nay ket true VINH VIEN -> moi PCM bi vut:
 * radio/mic test "khong phat" sau mot luot hoi dap (dung trieu chung da gap).
 * TTS that su gui 20-60 ms/goi, nen im > 2 s la da ket thuc. */
constexpr int64_t  kVoiceStaleUs = 2LL * 1000 * 1000;
static bool VoiceStreamBlocking() {
    if (!s_voice_active) {
        return false;
    }
    if (esp_timer_get_time() - s_voice_last_us > kVoiceStaleUs) {
        s_voice_active = false;   /* tu nha quyen: TTS da xong */
        s_pcm_restart  = true;    /* lan bom PCM toi phai OPUS_START lai */
        return false;
    }
    return true;
}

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
        vTaskDelay(kShortSleepTicks);
        return 0;
    }
    /* Mic idle -> AudioService tat codec input sau ~15 s khong hoat dong.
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
            vTaskDelay(kShortSleepTicks);
            return 0;
        }
        fifo.Commit(static_cast<size_t>(got) * sizeof(int16_t));
        return 1;
    }
    /* wpos sat cuoi buffer (vung trong khong du 1 chunk): doc vao mic_buf
     * roi Push de FIFO tu wrap 2 doan. Hiếm: ~1 lan / 48 MicStep. */
    const int got = codec->ReadInput(mic_buf, kMicChunkSamples);
    if (got <= 0) {
        vTaskDelay(kShortSleepTicks);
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

/* Tao Opus encoder 24 kHz mono, uu tien INTERNAL RAM (PSRAM board nay
 * marginal - IDFGH-17930), fallback PSRAM. Dung chung cho mic (VOIP) va
 * nhac/radio (AUDIO) de hai duong khong lech cau hinh.
 * Complexity 5 encode ~20+ ms/frame tren S3 -> vuot chu ky 20 ms,
 * vTaskDelayUntil luon overdue -> task chiem 100% CPU0, IDLE0 chet doi va
 * TWDT ban moi 10 s. Complexity 3 du chat luong o 24-32 kbps ma chi ~5-8 ms. */
OpusEncoder* CreateEncoder(int application, int bitrate, int complexity,
                           int signal, bool prefer_psram = false) {
    const size_t enc_size = opus_encoder_get_size(kOutChannels);
    OpusEncoder* enc = nullptr;
    /* Duong NHAC/RADIO (prefer_psram): state encoder ~44 KB. Trong khi phat
     * radio, decoder AAC/MP3 da giu ~18 KB internal (free chi con ~26 KB),
     * nen neu encoder lay internal truoc thi no chiet HET internal (do duoc:
     * free tut ve 159 B) va hai buffer nho ngay sau do (frame 960 B, out
     * 512 B) khong cap duoc -> task stream chet ngay tu frame dau ->
     * trieu chung "moi kenh stream khong co am thanh" (10-12/2026).
     * Uu tien PSRAM cho encoder (con 7 MB), giu internal cho lwIP/httpd/AFE. */
    if (prefer_psram) {
        enc = static_cast<OpusEncoder*>(
            heap_caps_malloc(enc_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (enc != nullptr) {
            ESP_LOGI(TAG, "Encoder state o PSRAM (%u B) - uu tien internal RAM "
                          "cho duong nhac/radio (internal con %u B)",
                     static_cast<unsigned>(enc_size),
                     static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)));
        }
    }
    if (enc == nullptr) {
        enc = static_cast<OpusEncoder*>(
            heap_caps_malloc(enc_size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    }
    if (enc == nullptr) {
        enc = static_cast<OpusEncoder*>(
            heap_caps_malloc(enc_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (enc != nullptr) {
            ESP_LOGW(TAG, "Encoder state o PSRAM (can %u B, internal con %u B, "
                          "block lon nhat %u B)",
                     static_cast<unsigned>(enc_size),
                     static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                     static_cast<unsigned>(heap_caps_get_largest_free_block(
                         MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)));
        }
    }
    if (enc == nullptr) {
        ESP_LOGE(TAG, "Khong cap phat duoc Opus encoder");
        return nullptr;
    }
    const int err = opus_encoder_init(enc, kOutRate, kOutChannels, application);
    if (err != OPUS_OK) {
        ESP_LOGE(TAG, "opus_encoder_init failed: %d", err);
        heap_caps_free(enc);
        return nullptr;
    }
    opus_encoder_ctl(enc, OPUS_SET_BITRATE(bitrate));
    opus_encoder_ctl(enc, OPUS_SET_COMPLEXITY(complexity));
    opus_encoder_ctl(enc, OPUS_SET_SIGNAL(signal));
    return enc;
}

void RunMicStream() {
    s_dbg_last_us = esp_timer_get_time();
    PcmFifo fifo;
    if (!fifo.Init(kFifoBytes)) {
        ESP_LOGE(TAG, "Khong cap phat duoc FIFO PCM %u byte",
                 static_cast<unsigned>(kFifoBytes));
        web_console::Notify("[PCM] Khong du RAM cho buffer PCM.");
        return;
    }

    /* Opus encoder: 24 kHz mono, frame 20 ms. State ~25 KB dat trong
     * INTERNAL RAM (khong phai PSRAM): board nay co PSRAM AP gen3 marginal
     * (S3 rev v0.2, IDFGH-17930) -> PSRAM heap thinh thoang bi corrupt boi
     * traffic mang/PSRAM dong thoi; encoder la nan nhan lap lai nhieu nhat
     * (silk/celt crash doc pointer rac). opus_encoder_init tren buffer tu
     * cap cho phep chon heap. */
    OpusEncoder* opus_enc = CreateEncoder(OPUS_APPLICATION_VOIP, kOpusBitrate,
                                          3, OPUS_SIGNAL_VOICE);
    if (opus_enc == nullptr) {
        web_console::Notify("[PCM] Khong khoi tao duoc Opus encoder.");
        heap_caps_free(fifo.buf);
        return;
    }
    ESP_LOGI(TAG, "Opus encoder: %d Hz, %d ch, %d byte state, %d kbps",
             kOutRate, kOutChannels, opus_encoder_get_size(kOutChannels),
             kOpusBitrate / 1000);
    /* Log dia chi buffer lon: khi heap corrupt, dump PSRAM se cho biet
     * block nao bi ghi de -> doi chieu voi dia chi nay. */
    ESP_LOGI(TAG, "Addr: fifo=%p stack=%p", fifo.buf,
             s_task_slot >= 0 ? static_cast<void*>(s_task_stack[s_task_slot])
                              : nullptr);

    /* OPUS_START: [0]=channels, [1..2]=sample_rate (LE). */
    const uint8_t opus_start[3] = {
        static_cast<uint8_t>(kOutChannels),
        static_cast<uint8_t>(kOutRate & 0xFF),
        static_cast<uint8_t>((kOutRate >> 8) & 0xFF),
    };
    BtLink::ResetOpusA2dpReady();
    if (s_drop_opus_data) {
        /* Bisect: bo luon OPUS_START -> WROOM khong nhan gi, RX status
         * cung khong co -> stream = thuan encoder+mic+I2S, zero SPI. */
        ESP_LOGW(TAG, "pcmtx drop: bo OPUS_START, stream chi encode local");
    } else if (!BtLink::SendPcmPacket(BT_LINK_MSG_OPUS_START, opus_start,
                                     sizeof(opus_start))) {
        ESP_LOGE(TAG, "Khong gui duoc OPUS_START toi WROOM");
        web_console::Notify("[PCM] WROOM chua ket noi SPI - kiem tra WROOM da bat va day SPI.");
        opus_encoder_destroy(opus_enc);
        heap_caps_free(fifo.buf);
        return;
    }
    /* Cho WROOM bao "opus:a2dp-ready" (A2DP that su dang stream + decoder/
     * ring da san sang) truoc khi bom OPUS_DATA: neu bom som, ring WROOM
     * day va mat ~0.5-2 s audio dau. Timeout 5 s phong truong hop A2DP
     * loi/token lac -> van stream nhu cu. */
    /* Abort som neu link SPI toi WROOM mat giua chung: khong the nhan
     * 'opus:a2dp-ready' nua, stream OPUS_DATA cung se fail. */
    for (int i = 0; i < 120 && !s_drop_opus_data &&
                        !BtLink::OpusA2dpReady() &&
                        !BtLink::WroomTcpConnected() &&
                        !s_stop_requested; ++i) {
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    if (!BtLink::WroomTcpConnected() && !s_stop_requested) {
        ESP_LOGW(TAG, "Link SPI toi WROOM mat truoc khi A2DP ready; dung stream");
        web_console::Notify("[PCM] Mat ket noi WROOM; da dung stream.");
        BtLink::SendPcmPacket(BT_LINK_MSG_PCM_STOP, nullptr, 0);
        opus_encoder_destroy(opus_enc);
        heap_caps_free(fifo.buf);
        return;
    }

    web_console::Notify("[PCM] Mic INMP441 -> bandpass -> Opus 24k mono -> WROOM -> Bluetooth");
    web_console::Notify("[PCM] Noi thu vao mic; dung bang lenh stop tren web.");

    uint64_t packets = 0;
    uint64_t bytes_sent = 0;
    bool failed = false;
    bool logged_first_frame = false;
    /* Theo doi phien link SPI toi WROOM: khi WROOM chu dong mat ket noi
     * (reboot / day roi) roi tu noi lai, decoder phia WROOM da stop -> phai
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
    if (opus_pcm == nullptr) {
        opus_pcm = static_cast<int16_t*>(
            heap_caps_malloc(kOpusFramePcmBytes,
                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    }
    uint8_t* opus_out = static_cast<uint8_t*>(
        heap_caps_malloc(kOpusOutBytes,
                         MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    if (opus_out == nullptr) {
        opus_out = static_cast<uint8_t*>(
            heap_caps_malloc(kOpusOutBytes,
                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    }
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
        web_console::Notify("[PCM] Khong du RAM cho buffer Opus.");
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
        /* Link SPI toi WROOM dang down: bo luon opus_encode (tiet kiem ~25%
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
                web_console::Notify("[PCM] MAT KET NOI WROOM - stream tam dung gui, cho noi lai...");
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
            /* Rate-limit: loi lap lai hang chuc lan/s se ngam bus SPI va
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
        /* Debug bisect: 'pcmtx drop' -> bo qua send SPI, chi encode. Dung
         * de tach thu pham heap corrupt giua duong SPI va encoder. */
        if (!s_drop_opus_data) {
            if (!BtLink::WroomTcpConnected()) {
                /* Link SPI dang down: van encode + pace, frame nay drop. */
                if (!link_was_down) {
                    link_was_down = true;
                    link_down_since_us = esp_timer_get_time();
                    web_console::Notify("[PCM] MAT KET NOI WROOM - stream tam dung gui, cho noi lai...");
                }
            } else {
                const uint32_t epoch = BtLink::ConnectionEpoch();
                if (epoch != link_epoch) {
                    /* Session link moi: decoder WROOM da reset -> OPUS_START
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
                                      "[PCM] WROOM link moi - da gui lai OPUS_START, stream tiep tuc (mat link %llds).",
                                      static_cast<long long>(down_s));
                        web_console::Notify(note);
                    } else {
                        /* Link rot dung luc nay: khong giet stream, danh dau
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
                        /* Link van up ma send loi -> loi that, huy stream
                         * nhu cu. Neu link vua rot thi frame sau di nhanh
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
         * neu tre qua (SPI/encode) thi bo qua phan bu de khong burst. */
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
            /* Cho FIFO hut bot (1 tick = 10 ms). Truoc day pdMS_TO_TICKS(2)
             * = 0 tick -> vong lap quay 100% CPU o prio 10. */
            vTaskDelay(kShortSleepTicks);
            continue;
        }
        MicStepTimed(mic_buf, fifo);

        /* Debug stall 5 s/lan: mic_* = so lan doc mic cham/tra rong,
         * send_* = SendPcmPacket cham. Phan biet stall do I2S hay SPI. */
        const int64_t now_us = esp_timer_get_time();
        if (now_us - s_dbg_last_us >= 5000000) {
            s_dbg_last_us = now_us;
            ESP_LOGI(TAG,
                     "dbg: mic %u lan (%u rong, %u cham>%ldms max %ldms), "
                     "send cham %u (max %ldms), FIFO %u B (~%ld ms audio)",
                     (unsigned)s_dbg_mic_calls, (unsigned)s_dbg_mic_zero,
                     (unsigned)s_dbg_mic_slow, (long)(s_dbg_mic_max_us / 1000),
                     (long)(s_dbg_mic_max_us / 1000),
                     (unsigned)s_dbg_send_slow, (long)(s_dbg_send_max_us / 1000),
                     (unsigned)fifo.len,
                     (long)(fifo.len / 48));   /* 48 B/ms @ 24k mono 16-bit */
            s_dbg_mic_calls = s_dbg_mic_zero = s_dbg_mic_slow = 0;
            s_dbg_send_slow = 0;
            s_dbg_mic_max_us = s_dbg_send_max_us = 0;
        }
    }

    if (failed || s_stop_requested) {
        BtLink::SendPcmPacket(BT_LINK_MSG_PCM_STOP, nullptr, 0);
        if (failed) {
            ESP_LOGE(TAG, "Opus stream failed sau %llu goi", packets);
            web_console::Notify("[PCM] Gui Opus that bai; xem log S3.");
        } else {
            web_console::Notify("[PCM] Da dung mic stream.");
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

/* --------------------- PCM (music/radio) -> WROOM --------------------- */
/* Nguong don gian hon mic: khong prefill, khong doc I2S, khong debug stall.
 * Nhip 20 ms/frame; tu gui OPUS_END khi khong con du lieu trong
 * kPcmIdleStopMs de WROOM suspend A2DP sach. */
void RunPcmStream() {
    OpusEncoder* opus_enc = CreateEncoder(OPUS_APPLICATION_AUDIO, kPcmBitrate,
                                          kPcmComplexity, OPUS_SIGNAL_MUSIC,
                                          /*prefer_psram=*/true);
    if (opus_enc == nullptr) {
        /* Khong co encoder = nhac/radio se im lang du player van chay:
         * bao ro tren web thay vi de nguoi dung doan. */
        web_console::Notify("[PCM] Khong tao duoc Opus encoder cho nhac/radio (thieu RAM?).");
        return;
    }

    /* Hai buffer nho nay truoc day chi lay INTERNAL: khi encoder (hoac
     * decoder) da an het internal thi chung fail -> ca duong nhac chet. 960 B
     * + 512 B o PSRAM la khong dang ke (FIFO 24 KB da o PSRAM). */
    int16_t* frame = static_cast<int16_t*>(
        heap_caps_malloc(kOpusFramePcmBytes,
                         MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    if (frame == nullptr) {
        frame = static_cast<int16_t*>(
            heap_caps_malloc(kOpusFramePcmBytes,
                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    }
    uint8_t* out = static_cast<uint8_t*>(
        heap_caps_malloc(kOpusOutBytes,
                         MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    if (out == nullptr) {
        out = static_cast<uint8_t*>(
            heap_caps_malloc(kOpusOutBytes,
                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    }
    if (frame == nullptr || out == nullptr) {
        ESP_LOGE(TAG, "Khong du RAM cho buffer Opus PCM (int %u/%u, psram %u/%u)",
                 static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                 static_cast<unsigned>(heap_caps_get_largest_free_block(
                     MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)),
                 static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_SPIRAM)),
                 static_cast<unsigned>(heap_caps_get_largest_free_block(
                     MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)));
        heap_caps_free(frame);
        heap_caps_free(out);
        web_console::Notify("[PCM] Khong du RAM cho buffer Opus nhac/radio.");
        opus_encoder_destroy(opus_enc);
        return;
    }

    const uint8_t opus_start[3] = {
        1,
        static_cast<uint8_t>(kOutRate & 0xFF),
        static_cast<uint8_t>((kOutRate >> 8) & 0xFF),
    };
    uint32_t link_epoch = BtLink::ConnectionEpoch();
    bool start_sent = false;
    auto send_start = [&]() -> bool {
        if (!BtLink::WroomTcpConnected()) {
            return false;
        }
        BtLink::ResetOpusA2dpReady();
        if (!BtLink::SendPcmPacket(BT_LINK_MSG_OPUS_START, opus_start,
                                   sizeof(opus_start))) {
            return false;
        }
        link_epoch = BtLink::ConnectionEpoch();
        s_pcm_restart = false;
        start_sent = true;
        return true;
    };
    send_start();
    /* Cho A2DP stream that su truoc khi bom DATA: neu bom som ring WROOM
     * day -> mat ~0.5-2 s dau. Nhung timeout 5 s cu lam radio "tre" ~5 s
     * moi lan bat (log that: cho FIFO max 4725 ms, user thay dung yen).
     * WROOM bao ready trong <500 ms khi khoe; qua 2.4 s thi cu bom - frame
     * toi som bi WROOM drop co seq/PLC dem, hon la im lang 5 s. */
    for (int i = 0; i < 120 && !BtLink::OpusA2dpReady() &&
                        BtLink::WroomTcpConnected() && !s_stop_requested; ++i) {
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    ESP_LOGI(TAG, "PCM -> WROOM: %d Hz mono, %d kbps, complexity %d",
             kOutRate, kPcmBitrate / 1000, kPcmComplexity);

    TickType_t next_wake = xTaskGetTickCount();
    uint64_t packets = 0;
    /* Chan doan giut tieng: tach thoi gian encode / gui / cho FIFO. Neu
     * encode > 20 ms thi task khong kin nhip -> ring WROOM can (underrun)
     * -> tieng ngat quang. In 5 s/lan de biet nguyen nhan that. */
    int64_t enc_max_us = 0;
    int64_t diag_last_us = esp_timer_get_time();
    uint64_t diag_packets = 0;
    int64_t send_max_us = 0;         /* SPI send cham nhat (chan doan) */
    while (!s_stop_requested) {
        if (s_paused) {
            vTaskDelay(pdMS_TO_TICKS(20));
            next_wake = xTaskGetTickCount();
            continue;
        }
        /* Voice AI dang chiem stream: im hoan toan, nhuong decoder WROOM. */
        if (VoiceStreamBlocking()) {
            vTaskDelay(pdMS_TO_TICKS(10));
            next_wake = xTaskGetTickCount();
            continue;
        }
        /* Link moi (WROOM reconnect) hoac bi yeu cau restart (voice vua
         * ket thuc): OPUS_START lai truoc khi bom DATA. */
        const uint32_t epoch = BtLink::ConnectionEpoch();
        if (epoch != link_epoch) {
            start_sent = false;
            link_epoch = epoch;
        }
        if (!start_sent || s_pcm_restart) {
            send_start();
        }

        bool have_frame = false;
        bool fifo_ok = false;
        int64_t last_push_us = 0;
        if (s_pcm_mutex != nullptr &&
            xSemaphoreTake(s_pcm_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
            last_push_us = s_pcm_last_push_us;
            fifo_ok = true;
            if (s_pcm_fifo.len >= kOpusFramePcmBytes) {
                s_pcm_fifo.Pop(reinterpret_cast<uint8_t*>(frame),
                               kOpusFramePcmBytes);
                have_frame = true;
            }
            xSemaphoreGive(s_pcm_mutex);
        }

        if (!have_frame) {
            /* Chi ket thuc khi DA doc duoc timestamp duoi mutex: truoc day
             * mutex timeout de last_push_us=0 -> "idle tu luc boot" ->
             * stream chet oan giua bai. Timeout thi coi nhu chua biet,
             * thu lai vong sau. */
            if (fifo_ok && last_push_us > 0 &&
                esp_timer_get_time() - last_push_us >
                    static_cast<int64_t>(
                        s_pcm_live ? kPcmIdleStopLiveMs : kPcmIdleStopMs) * 1000) {
                break;   /* het nhac / dai da dung han */
            }
            vTaskDelay(kShortSleepTicks);
            next_wake = xTaskGetTickCount();
            continue;
        }

        const int64_t enc_t0 = esp_timer_get_time();
        const int enc_len = opus_encode(opus_enc, frame, kOpusFrameSamples,
                                        out, kOpusOutBytes);
        const int64_t enc_dt = esp_timer_get_time() - enc_t0;
        if (enc_dt > enc_max_us) {
            enc_max_us = enc_dt;
        }
        if (enc_len > 0 && start_sent && BtLink::WroomTcpConnected()) {
            const int64_t send_t0 = esp_timer_get_time();
            if (BtLink::SendPcmPacket(BT_LINK_MSG_OPUS_DATA, out,
                                      static_cast<size_t>(enc_len))) {
                ++packets;
                ++diag_packets;
            }
            const int64_t send_dt = esp_timer_get_time() - send_t0;
            if (send_dt > send_max_us) {
                send_max_us = send_dt;
            }
        }
        vTaskDelayUntil(&next_wake, kFrameTicks);
        if (xTaskGetTickCount() - next_wake > kMaxPacingLagTicks) {
            /* Overdue lau = FIFO dang co backlog lon (task chay het toc do
             * trong khi van tre nhip). Task prio 10 nen IDLE1 (prio 0) bi
             * doi -> task_wdt ban "IDLE1 ... CPU 1: s3_mic_stream".
             * Nhuong 1 tick roi dat lai moc nhip. */
            vTaskDelay(1);
            next_wake = xTaskGetTickCount();
        }
        const int64_t now_us = esp_timer_get_time();
        if (now_us - diag_last_us >= 5000000) {
            /* spi drop: so frame OPUS_DATA S3 khong gui duoc (mutex/READY
             * timeout/SPI loi). So voi "mat" trong dong "[wroom] opus:" cua
             * WROOM: drop thap + mat cao = mat tren day SPI, khong phai S3. */
            ESP_LOGI(TAG,
                     "pcm 5s: %llu goi, enc max %lld ms, send max %lld ms, "
                     "cho FIFO max %lld ms, "
                     "FIFO %u/%u B, spi drop %u, stack HWM %u B, int free %u/%u",
                     (unsigned long long)diag_packets, (long long)(enc_max_us / 1000),
                     (long long)(send_max_us / 1000),
                     (long long)(s_pcm_wait_max_us / 1000),
                     (unsigned)s_pcm_fifo.len, (unsigned)s_pcm_fifo.cap,
                     (unsigned)BtLink::PcmUdpDropCount(),
                     (unsigned)uxTaskGetStackHighWaterMark(nullptr),
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                     (unsigned)heap_caps_get_largest_free_block(
                         MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
            diag_last_us = now_us;
            diag_packets = 0;
            enc_max_us = 0;
            send_max_us = 0;
            s_pcm_wait_max_us = 0;
        }
    }

    if (!s_voice_active) {
        BtLink::SendPcmPacket(BT_LINK_MSG_OPUS_END, nullptr, 0);
    }
    /* Bo du lieu con lai: lan stream sau khong phat lai doan cu. */
    if (s_pcm_mutex != nullptr &&
        xSemaphoreTake(s_pcm_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        s_pcm_fifo.head = 0;
        s_pcm_fifo.len = 0;
        xSemaphoreGive(s_pcm_mutex);
    }
    ESP_LOGI(TAG, "PCM -> WROOM xong: %llu goi (%s, voice=%d, cho FIFO max %lld ms, "
                  "stack HWM %u B, free int=%u/%u)",
             packets,
             s_stop_requested ? "lenh stop" : "het du lieu",
             (int)s_voice_active,
             (long long)(s_pcm_wait_max_us / 1000),
             (unsigned)uxTaskGetStackHighWaterMark(nullptr),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(
                 MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    s_pcm_wait_max_us = 0;
    heap_caps_free(out);
    heap_caps_free(frame);
    opus_encoder_destroy(opus_enc);
}

void MicStreamTask(void*) {
    if (s_pcm_source) {
        RunPcmStream();
    } else {
        RunMicStream();
    }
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
 * Thu tu: PSRAM 32 KB truoc (tiet kiem internal RAM, tranh chiet het DRAM
 * khi test mic) -> internal 24 KB -> xTaskCreate fallback. PSRAM co 8 MB,
 * bo 32 KB stack khong tac dong. */
bool EnsureStreamTaskMemory(int slot) {
    if (s_task_tcb[slot] == nullptr) {
        s_task_tcb[slot] = static_cast<StaticTask_t*>(
            heap_caps_malloc(sizeof(StaticTask_t), MALLOC_CAP_INTERNAL));
    }
    if (s_task_stack[slot] == nullptr) {
        /* Thu tien PSRAM stack tr bo 32 KB internal RAM. */
        s_task_stack[slot] = AllocAlignedStack(kPsramStackBytes,
                                               MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (s_task_stack[slot] != nullptr) {
            s_task_stack_bytes[slot] = kPsramStackBytes;
            s_task_stack_where[slot] = "PSRAM 32KB";
        }
    }
    if (s_task_stack[slot] == nullptr) {
        s_task_stack[slot] = AllocAlignedStack(kTaskStackBytes,
                                               MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (s_task_stack[slot] != nullptr) {
            s_task_stack_bytes[slot] = kTaskStackBytes;
            s_task_stack_where[slot] = "internal 24KB";
            ESP_LOGW(TAG, "Khong du PSRAM cho stack; dung internal %u byte",
                     static_cast<unsigned>(kTaskStackBytes));
        }
    }
    if (s_task_stack[slot] == nullptr) {
        /* Du phong cuoi: xTaskCreate (stack cap tu heap noi bo). */
        // handled below in LaunchStreamTask via xTaskCreate with kFallbackStackBytes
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
        s_pcm_launching = false;
        ESP_LOGE(TAG, "Khong tao duoc mic stream task (heap int=%u max=%u)",
                 static_cast<unsigned>(heap_caps_get_free_size(MALLOC_CAP_INTERNAL)),
                 static_cast<unsigned>(heap_caps_get_largest_free_block(
                     MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)));
        web_console::Notify("[PCM] Khong du RAM tao task stream.");
        return false;
    }
    s_pcm_launching = false;
    return true;
}

bool S3PcmStreamer::StartMic() {
    if (s_active) {
        return false;
    }
    AudioCodec* codec = Board::GetInstance().GetAudioCodec();
    if (codec == nullptr ||
        codec->GetAudioInputType() != AudioInputType::kInmp441) {
        web_console::Notify("[PCM] Mic test can input_type=mic (doi trong Cai dat > Duong audio tren web).");
        return false;
    }
    /* Mic uu tien: bo du lieu nhac con trong FIFO, task se doc I2S. */
    FlushPcm();
    s_pcm_source = false;
    return LaunchStreamTask();
}

bool S3PcmStreamer::PushPcm(const int16_t* data, int samples,
                            int sample_rate) {
    if (data == nullptr || samples <= 0 || s_drop_opus_data) {
        return false;
    }
    /* Voice AI dang forward Opus truc tiep: khong tron PCM vao. */
    if (VoiceStreamBlocking()) {
        /* Rate-limit: neu quyen doc quyen PCM ket qua lau (vd TTS khong
         * gui OPUS_END), nhac/radio im hang giay ma khong ro ly do. */
        static int64_t s_last_voice_log_us = 0;
        const int64_t now_us = esp_timer_get_time();
        if (now_us - s_last_voice_log_us > 3000000) {
            s_last_voice_log_us = now_us;
            ESP_LOGW(TAG, "PushPcm bo qua: voice AI dang giu PCM "
                          "(s_voice_active=%d)", (int)s_voice_active);
        }
        return false;
    }
    if (s_pcm_mutex == nullptr) {
        s_pcm_mutex = xSemaphoreCreateMutex();
        if (s_pcm_mutex == nullptr) {
            return false;
        }
    }
    if (xSemaphoreTake(s_pcm_mutex, pdMS_TO_TICKS(50)) != pdTRUE) {
        return false;
    }
    /* Mic test dang chay: khong tron hai nguon vao cung stream. */
    if (s_active && !s_pcm_source) {
        xSemaphoreGive(s_pcm_mutex);
        return false;
    }
    if (s_pcm_fifo.buf == nullptr && !s_pcm_fifo.Init(kPcmFifoBytes)) {
        xSemaphoreGive(s_pcm_mutex);
        ESP_LOGW(TAG, "Khong du RAM cho FIFO PCM nhac");
        return false;
    }

    /* Resample ve 24 kHz mono (Opus chi nhan 8/12/16/24/48 kHz). */
    const int16_t* src = data;
    int n = samples;
    if (sample_rate > 0 && sample_rate != kOutRate) {
        if (RsPrepare(s_rs, sample_rate, kOutRate,
                      static_cast<size_t>(samples))) {
            const int out_n = RsProcess(s_rs, data, samples);
            if (out_n > 0) {
                src = s_rs.buf_out;
                n   = out_n;
            }
        } else if (s_rs.fail_rate != sample_rate) {
            /* Chi bao 1 lan cho moi sample rate: truoc day log nay ban
             * ~130 lan/s khi phat radio HE-AAC 48 kHz. */
            s_rs.fail_rate = sample_rate;
            ESP_LOGW(TAG, "Khong du RAM cho resampler %d -> %d; "
                          "coi PCM la %d Hz", sample_rate, kOutRate, kOutRate);
        }
    }

    /* Backpressure THUC SU - day la "dong ghi I2S" cua duong WROOM.
     * Task stream hut dung 960 B moi 20 ms, nen "cho FIFO con cho" chinh
     * la pace thoi gian thuc cho audio player.
     * Truoc day chi cho toi da 250 ms roi DROP: player giai ma nhanh hon
     * thoi gian thuc (buffer HTTP 32-48 KB, decoder chay het toc luc) nen
     * FIFO luon day -> rot hang chuc giay audio: log "FIFO nhac day: drop
     * 1024 byte" lap lai (lan 1..1801 trong 1 lan phat radio) va tieng
     * nghe bi cat/nhieu. Ngoai ra task stream bi "overdue" lien tuc nen
     * IDLE1 khong duoc chay -> task_wdt ban (IDLE1, CPU 1: s3_mic_stream).
     * Bay gio: block toi khi co cho. Chi bo cuoc khi task stream da chet
     * (s_active=false), bi lenh stop, hoac voice AI lay quyen PCM; chan an
     * toan 5 s de khong bao gio treo player vinh vien. */
    const size_t bytes = static_cast<size_t>(n) * sizeof(int16_t);
    /* Giu FIFO o ~50 % (khong phai luon day 100 %): du de hap thu jitter
     * cua HTTP/decoder, nhung khong tich ~0.5 s tre vo ich. FIFO day 100 %
     * lam producer bi chan lau (log "cho FIFO max 141 ms") va moi khi
     * player doc duoc mot cum lon thi lai xa ra mot burst PCM ve encoder,
     * trong khi WROOM chi can dung 50 goi/s deu. */
    const size_t keep_free = bytes + kPcmFifoHighWaterFree;
    const int64_t wait_t0 = esp_timer_get_time();
    while (s_pcm_fifo.Free() < keep_free && s_active && !s_stop_requested) {
        if (esp_timer_get_time() - wait_t0 > kPcmPushWaitMaxUs) {
            break;
        }
        xSemaphoreGive(s_pcm_mutex);
        vTaskDelay(kShortSleepTicks);
        if (xSemaphoreTake(s_pcm_mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
            return false;
        }
        if (VoiceStreamBlocking()) {
            xSemaphoreGive(s_pcm_mutex);
            return false;
        }
    }
    const int64_t wait_us = esp_timer_get_time() - wait_t0;
    if (wait_us > s_pcm_wait_max_us) {
        s_pcm_wait_max_us = wait_us;
    }
    const size_t pushed = s_pcm_fifo.Push(
        reinterpret_cast<const uint8_t*>(src), bytes);
    s_pcm_last_push_us = esp_timer_get_time();
    if (pushed < bytes) {
        static int s_pcm_drops = 0;
        if ((++s_pcm_drops % 200) == 1) {
            ESP_LOGW(TAG, "FIFO nhac day: drop %u byte (lan %d)",
                     static_cast<unsigned>(bytes - pushed), s_pcm_drops);
        }
    }

    /* Chua co task va khong trong thoi gian backoff -> khoi dong. */
    bool launch = false;
    if (!s_active && s_task == nullptr && !s_pcm_launching &&
        esp_timer_get_time() >= s_pcm_launch_block_us) {
        s_pcm_launching = true;
        s_pcm_source = true;
        s_pcm_restart = true;
        launch = true;
    }
    xSemaphoreGive(s_pcm_mutex);
    if (launch && !LaunchStreamTask()) {
        s_pcm_launch_block_us = esp_timer_get_time() + kPcmLaunchRetryUs;
    }
    return pushed == bytes;
}

void S3PcmStreamer::RequestRestart() {
    s_pcm_restart = true;
}

void S3PcmStreamer::FlushPcm() {
    if (s_pcm_mutex == nullptr) {
        return;
    }
    if (xSemaphoreTake(s_pcm_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        if (s_pcm_fifo.buf != nullptr) {
            s_pcm_fifo.head = 0;
            s_pcm_fifo.len = 0;
        }
        s_pcm_restart = true;
        /* Dat lai moc idle: neu khong, task vua duoc re-arm sau voice/TTS
         * se thay timestamp cu (tu truoc khi flush) va tu ket thuc ngay. */
        s_pcm_last_push_us = esp_timer_get_time();
        xSemaphoreGive(s_pcm_mutex);
    }
}

void S3PcmStreamer::SetVoiceActive(bool active) {
    if (active) {
        /* Moi goi voice deu goi ham nay -> day la "heartbeat" cua quyen
         * doc quyen PCM (xem VoiceStreamBlocking). */
        s_voice_last_us = esp_timer_get_time();
    }
    s_voice_active = active;
}

void S3PcmStreamer::SetLiveSource(bool live) {
    s_pcm_live = live;
    /* Chuyen che do khi stream dang cho: reset moc idle de task khong
     * ket thuc ngay theo timeout cua che do cu (vd vua Stop radio). */
    s_pcm_last_push_us = esp_timer_get_time();
}

void S3PcmStreamer::Stop() {
    if (!s_active) {
        return;
    }
    s_stop_requested = true;
    s_paused = false;
    BtLink::SendPcmPacket(BT_LINK_MSG_PCM_STOP, nullptr, 0);
    /* Cho task stream thoat han truoc khi tra ve: Stop() duoc goi ngay
     * truoc lenh COMMAND (vd test-mp3) hoac lenh doi nguon; neu task con
     * song, no co the ban not OPUS_START/OPUS_DATA sau PCM_STOP -> WROOM
     * mo lai A2DP/decoder sai luc. */
    for (int i = 0; i < 200 && s_active; ++i) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (!s_active) {
        /* Gui lai PCM_STOP sau khi task da thoat (idempotent) de khong con
         * goi stream nao den WROOM sau lenh nay. */
        BtLink::SendPcmPacket(BT_LINK_MSG_PCM_STOP, nullptr, 0);
    } else {
        ESP_LOGW(TAG, "Stop: task stream chua thoat sau 2 s (van gui PCM_STOP)");
    }
}

void S3PcmStreamer::SetPaused(bool paused) {
    s_paused = paused;
}

bool S3PcmStreamer::IsVoiceActive() {
    return s_voice_active;
}

bool S3PcmStreamer::IsActive() {
    return s_active;
}

void S3PcmStreamer::SetDropOpusData(bool drop) {
    s_drop_opus_data = drop;
}
