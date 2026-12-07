#ifndef _SELECTABLE_AUDIO_CODEC_H
#define _SELECTABLE_AUDIO_CODEC_H

#include "audio_codec.h"
#include "bt_link.h"

#include <driver/gpio.h>
#include <esp_timer.h>
#include <array>
#include <mutex>
#include <vector>

/* Codec audio chon dong: mic INMP441 tren I2S0 (BCLK/WS/DIN rieng), loa
 * MAX98357 tren I2S1 (BCLK/WS/DOUT rieng); output WROOM di qua TCP/
 * Bluetooth; UART la text-only. input_type/output_type doi bang duoc
 * bang lenh UART, luu vao NVS "audio". */
class SelectableAudioCodec : public AudioCodec {
public:
    struct Pins {
        gpio_num_t bclk   = GPIO_NUM_NC;  /* mic I2S0 */
        gpio_num_t ws     = GPIO_NUM_NC;
        gpio_num_t din    = GPIO_NUM_NC;
        gpio_num_t dout   = GPIO_NUM_NC;  /* du phong cho spk_* = NC */
        gpio_num_t spk_bclk = GPIO_NUM_NC; /* loa I2S1 (MAX98357) */
        gpio_num_t spk_ws   = GPIO_NUM_NC;
        gpio_num_t spk_dout = GPIO_NUM_NC;
        gpio_num_t amp_sd   = GPIO_NUM_NC;
        gpio_num_t mic_vdd  = GPIO_NUM_NC;   /* INMP441 VDD qua load switch */
    };

    SelectableAudioCodec(int input_sample_rate, int output_sample_rate,
                         const Pins& pins);
    ~SelectableAudioCodec() override;

    void Start() override;
    void EnableInput(bool enable) override;
    void EnableOutput(bool enable) override;
    bool SetOutputSampleRate(int sample_rate) override;

    bool SetAudioInputType(AudioInputType type) override;
    bool SetAudioOutputType(AudioOutputType type) override;
    AudioInputType GetAudioInputType() const override;
    AudioOutputType GetAudioOutputType() const override;
    bool IsOutputReady() const override;
    size_t GetMicWaveform(int16_t* samples, size_t capacity) const override;

    bool ForwardCompressedPacket(const std::vector<uint8_t>& opus_packet,
                                 int sample_rate) override;
    void EndCompressedStream() override;

private:
    int Read(int16_t* dest, int samples) override;
    int Write(const int16_t* data, int samples) override;

    bool EnsureRxLocked();
    bool EnsureTxLocked();
    void ApplyInputLocked();
    void ApplyOutputLocked();
    bool WantTxLocked() const;
    void SyncTxLocked();
    float LinearInputGain() const;
    int WriteI2sLocked(const int16_t* data, int samples);
    void StoreMicWaveform(const int16_t* samples, size_t count);

    Pins pins_;
    mutable portMUX_TYPE mutex_ = portMUX_INITIALIZER_UNLOCKED;
    AudioInputType input_type_ = AudioInputType::kUnknown;
    AudioOutputType output_type_ = AudioOutputType::kUnknown;
    bool rx_ready_ = false;
    bool tx_ready_ = false;
    bool rx_on_ = false;
    bool tx_on_ = false;
    bool wroom_opus_started_ = false;
    int64_t wroom_last_opus_us_ = 0;
    uint32_t wroom_conn_epoch_ = 0;   /* epoch TCP luc OPUS_START gan nhat */
    /* Bo loc mic: HP ~200 Hz + LP ~4 kHz bac 4 (2 biquad Butterworth noi
     * tiep) o 24 kHz -> cat rumble/hum tan so thap va hiss trang tan so
     * cao cua INMP441, giu formant giong noi. Direct Form 1, he so tinh 1 lan. */
    struct MicBiquad {
        float b0 = 0.0f, b1 = 0.0f, b2 = 0.0f;
        float a1 = 0.0f, a2 = 0.0f;
        float x1 = 0.0f, x2 = 0.0f;
        float y1 = 0.0f, y2 = 0.0f;
    };
    MicBiquad mic_hp_;                 /* high-pass ~200 Hz */
    MicBiquad mic_lp_;                 /* low-pass bac 2 ~4 kHz */
    MicBiquad mic_lp2_;                /* low-pass bac 2 ~4 kHz (bac 4 tong) */
    bool mic_biquad_ready_ = false;
    /* Noise gate (downward expander) sau band-pass + gain: envelope
     * follower tren bien do, hysteresis open/close, gain muot de khong
     * chat tieng. Ap dung cho moi duong doc mic (AI server + WROOM). */
    float ng_env_ = 0.0f;              /* envelope bien do (16-bit scale) */
    float ng_gain_ = 0.0f;             /* gain gate hien tai (muot) */
    bool ng_open_ = false;             /* trang thai cong */
    /* San nhieu cua cong (bien do SAU AGC, TRUOC gate): nguong mo/dong =
     * max(hang so, san x 2.5 / 1.5). San bam xuong nhanh (~4 ms) va bam len
     * rat cham (~20 s) nen chi theo muc on NEN, khong theo tieng noi. */
    float ng_floor_ = 0.0f;
    /* AGC thay gain co dinh 15 dB: do RMS sau band-pass cua tung block roi
     * chinh gain (muot per-sample) ve ~kAgcTargetRms (-22 dBFS). Mic gan
     * nguon/quat co nen manh truoc day bi gain 15 dB day len -> clip + meo;
     * mic yeu/xa thi lai khong du to. */
    float agc_target_ = 0.0f;          /* 0 = chua khoi tao */
    float agc_cur_ = 0.0f;             /* gain dang ap dung (muot) */
    float mic_gain_linear_ = 1.0f;    /* gain tuyen tinh, cache theo dB */
    float mic_gain_db_ = -1.0f;       /* gia tri dB lan cache gan nhat */
    /* Scratch buffer doc I2S: cap 1 lan, dung lai moi Read. Tranh malloc/
     * free ~7.7 KB x 50 lan/s gay churn heap. Read chi chay tren 1
     * consumer tai 1 thoi diem. Cap trong INTERNAL RAM (khong phai PSRAM):
     * board co PSRAM marginal (S3 rev v0.2 + AP gen3, IDFGH-17930) -> moi
     * access PSRAM la co hoi corrupt flash/PSRAM bus; giam traffic nong. */
    int32_t* rx_scratch_ = nullptr;
    size_t rx_scratch_size_ = 0;   /* so phan tu int32 */
    static constexpr size_t kMicWaveformSize = 128;
    mutable std::mutex waveform_mutex_;
    std::array<int16_t, kMicWaveformSize> mic_waveform_{};
    size_t mic_waveform_head_ = 0;
    size_t mic_waveform_count_ = 0;
    uint8_t mic_waveform_decimator_ = 0;
};

#endif // _SELECTABLE_AUDIO_CODEC_H
