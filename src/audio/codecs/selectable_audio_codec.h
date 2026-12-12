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
    /* Speech detector + noise gate + AGC (chay tren tin hieu SAU band-pass).
     * Nen phong tu thich nghi (noise floor) do bang RMS tung block 5 ms;
     * chi coi la giong noi khi RMS vuot noise_floor_ theo ty le + hysteresis
     * + hangover. AGC chi khuech dai khi dang co giong (tran 30 dB), tra ve
     * 1.0x ngay khi het tieng de khong khuech dai nhieu phong. */
    void ResetMicProcessing();
    float ng_env_ = 0.0f;              /* envelope bien do (16-bit scale) */
    float ng_gain_ = 0.0f;             /* gain gate hien tai (muot) */
    bool ng_open_ = false;             /* trang thai cong */
    float mic_gain_linear_ = 1.0f;    /* gain tuyen tinh, cache theo dB */
    float mic_gain_db_ = -1.0f;       /* gia tri dB lan cache gan nhat */
    float agc_gain_ = 1.0f;           /* gain AGC dong */
    float agc_peak_ = 0.0f;           /* dinh bien do da lam muot (peak-hold) */
    float agc_target_ = 1.0f;         /* gain AGC muc tieu (cap nhat moi block) */
    float noise_floor_ = 0.0f;        /* RMS nen phong tu thich nghi */
    float mic_last_rms_ = 0.0f;       /* RMS block gan nhat (chan doan) */
    bool noise_floor_ready_ = false;
    int noise_init_blocks_left_ = 0;  /* 80 ms dau: do nen, chua mo gate */
    float noise_init_sum_rms_ = 0.0f;
    float speech_rms_ = 0.0f;         /* trung vi RMS 9 block (~45 ms) */
    float speech_hist_[11] = {};      /* ring buffer RMS block 5 ms (= kSpeechMedianBlocks) */
    int speech_hist_pos_ = 0;
    int speech_hist_count_ = 0;
    bool speech_active_ = false;
    int speech_onset_blocks_ = 0;
    int speech_hold_blocks_ = 0;
    /* Tich luy RMS/peak theo block 5 ms (120 mau @24 kHz) xuyen qua cac lan
     * Read (frame 480/512 mau khong chia het cho nhau). */
    int mic_blk_n_ = 0;
    float mic_blk_sq_ = 0.0f;
    float mic_blk_peak_ = 0.0f;
    /* Warmup sau khi bat RX / doi kenh: bo vai frame dau (nhieu khoi dong
     * I2S/mic lam AGC/gate bam nham) va xuat im. */
    bool mic_reset_pending_ = true;
    int mic_warmup_left_ = 0;
    int64_t mic_last_read_us_ = 0;
    /* Kenh INMP441 da chon (0=L, 1=R); -1 = chua khoa duoc tin hieu hop
     * le. Khoa co hysteresis de nhieu random o slot floating khong lam
     * dao kenh lien tuc (gay "xet"/nhieu trang). */
    int mic_chan_ = -1;
    int mic_chan_bad_frames_ = 0;
    int mic_chan_switch_frames_ = 0;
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
