#include "selectable_audio_codec.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <driver/gpio.h>
#include <driver/i2s_common.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "settings.h"
#include "s3_pcm_streamer.h"

#define TAG "SelectableAudioCodec"

namespace {

const char* InputTypeName(AudioInputType type) {
    switch (type) {
        case AudioInputType::kUart:   return "uart";
        case AudioInputType::kInmp441: return "mic";
        default:                      return "none";
    }
}

const char* OutputTypeName(AudioOutputType type) {
    switch (type) {
        case AudioOutputType::kUart:     return "uart";
        case AudioOutputType::kWroom:    return "wroom";
        case AudioOutputType::kMax98357: return "spk";
        case AudioOutputType::kNone:     return "none";
        default:                         return "none";
    }
}

bool InputTypeSupported(AudioInputType type) {
    /* Board ES3N28P: mic INMP441 I2S hoac UART text; khong co ES8311. */
    return type == AudioInputType::kUart || type == AudioInputType::kInmp441;
}

bool OutputTypeSupported(AudioOutputType type) {
    /* Board ES3N28P: UART text, WROOM->Bluetooth, MAX98357 I2S; khong ES8311. */
    return type == AudioOutputType::kUart || type == AudioOutputType::kWroom ||
           type == AudioOutputType::kMax98357 || type == AudioOutputType::kNone;
}

AudioInputType DefaultInputType() {
#ifdef CONFIG_AUDIO_INPUT_INMP441_I2S
    return AudioInputType::kInmp441;
#else
    return AudioInputType::kUart;
#endif
}

AudioOutputType DefaultOutputType() {
#ifdef CONFIG_AUDIO_OUTPUT_ESP32_WROOM_BT
    return AudioOutputType::kWroom;
#elif defined(CONFIG_AUDIO_OUTPUT_MAX98357_I2S)
    return AudioOutputType::kMax98357;
#else
    return AudioOutputType::kUart;
#endif
}

} // namespace

SelectableAudioCodec::SelectableAudioCodec(int input_sample_rate,
                                           int output_sample_rate,
                                           const Pins& pins) {
    duplex_ = true;
    input_sample_rate_ = input_sample_rate;
    output_sample_rate_ = output_sample_rate;
    pins_ = pins;
    /* INMP441 nho, lai bi band-pass + noise gate nen tieng noi xa rat yeu.
     * 15 dB (~x5.6) de bat duoc giong o xa hon; noise gate ben duoi duoc
     * ha nguong tuong ung de khong ne mat tieng nho. Clip counter trong
     * Read() se canh bao neu gain qua nong (xem log "Mic clip"). */
    input_gain_ = 15.0f;   /* ~+15 dB (~x5.6) - tang kha nang bat am xa */
    output_volume_ = 100;  /* loa I2S noi bo: toi da (WROOM co gain rieng) */

    Settings settings("audio", false);
    input_type_ = static_cast<AudioInputType>(
        settings.GetInt("input_type", static_cast<int>(DefaultInputType())));
    output_type_ = static_cast<AudioOutputType>(
        settings.GetInt("output_type", static_cast<int>(DefaultOutputType())));
    if (!InputTypeSupported(input_type_)) {
        input_type_ = DefaultInputType();
    }
    if (!OutputTypeSupported(output_type_)) {
        output_type_ = DefaultOutputType();
    }
}

SelectableAudioCodec::~SelectableAudioCodec() {
    heap_caps_free(rx_scratch_);
    if (rx_handle_ != nullptr) {
        i2s_channel_disable(rx_handle_);
    }
    if (tx_handle_ != nullptr) {
        i2s_channel_disable(tx_handle_);
    }
    if (pins_.mic_vdd != GPIO_NUM_NC) {
        gpio_set_level(pins_.mic_vdd, 0);
    }
}

void SelectableAudioCodec::Start() {
    ESP_LOGI(TAG, "Audio Codec: chon runtime (input_type/output_type)");

    /* Ap dung ngay cau hinh tu NVS/default: bat co input/output roi apply
     * (Set*Type co the early-return "da la" nen goi Apply truc tiep). */
    input_enabled_ = true;
    output_enabled_ = true;
    ApplyInputLocked();
    ApplyOutputLocked();
    ESP_LOGI(TAG, "Audio san sang: input=%s, output=%s",
             InputTypeName(input_type_), OutputTypeName(output_type_));
}

void SelectableAudioCodec::EnableInput(bool enable) {
    bool act = false;
    portENTER_CRITICAL(&mutex_);
    input_enabled_ = enable;
    act = (rx_ready_ && rx_handle_ != nullptr &&
           (enable != rx_on_));
    portEXIT_CRITICAL(&mutex_);
    if (act) {
        esp_err_t err = enable ? i2s_channel_enable(rx_handle_)
                               : i2s_channel_disable(rx_handle_);
        if (err == ESP_OK) {
            portENTER_CRITICAL(&mutex_);
            rx_on_ = enable;
            portEXIT_CRITICAL(&mutex_);
        } else {
            ESP_LOGW(TAG, "i2s rx %s loi: %s", enable ? "enable" : "disable",
                     esp_err_to_name(err));
        }
    }
    ESP_LOGW(TAG, "Set input enable to %s", enable ? "true" : "false");
}

void SelectableAudioCodec::EnableOutput(bool enable) {
    portENTER_CRITICAL(&mutex_);
    output_enabled_ = enable;
    if (output_type_ == AudioOutputType::kMax98357 &&
        pins_.amp_sd != GPIO_NUM_NC) {
        gpio_set_level(pins_.amp_sd, enable ? 1 : 0);
    }
    portEXIT_CRITICAL(&mutex_);
    SyncTxLocked();
    ESP_LOGW(TAG, "Set output enable to %s", enable ? "true" : "false");
}

bool SelectableAudioCodec::SetOutputSampleRate(int sample_rate) {
    if (sample_rate <= 0 || sample_rate > 192000) {
        ESP_LOGE(TAG, "Invalid sample rate: %d", sample_rate);
        return false;
    }
    output_sample_rate_ = sample_rate;
    /* Kenh TX I2S1 co clock rieng: doi rate o day KHONG anh huong mic RX. */
    portENTER_CRITICAL(&mutex_);
    if (tx_ready_ && tx_handle_ != nullptr) {
        i2s_std_clk_config_t clk_cfg = {
            .sample_rate_hz = static_cast<uint32_t>(sample_rate),
            .clk_src = I2S_CLK_SRC_DEFAULT,
            .mclk_multiple = I2S_MCLK_MULTIPLE_256,
#ifdef I2S_HW_VERSION_2
            .ext_clk_freq_hz = 0,
#endif
        };
        esp_err_t ret = i2s_channel_reconfig_std_clock(tx_handle_, &clk_cfg);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "i2s reconfig clock loi: %s", esp_err_to_name(ret));
        }
    }
    portEXIT_CRITICAL(&mutex_);
    return true;
}

bool SelectableAudioCodec::SetAudioInputType(AudioInputType type) {
    if (!InputTypeSupported(type)) {
        ESP_LOGW(TAG, "input_type '%d' khong duoc ho tro tren board nay",
                 static_cast<int>(type));
        return false;
    }
    portENTER_CRITICAL(&mutex_);
    if (input_type_ == type) {
        portEXIT_CRITICAL(&mutex_);
        ESP_LOGI(TAG, "input_type da la %s", InputTypeName(type));
        return true;
    }
    input_type_ = type;
    portEXIT_CRITICAL(&mutex_);

    ApplyInputLocked();

    Settings settings("audio", true);
    settings.SetInt("input_type", static_cast<int>(type));
    ESP_LOGW(TAG, "input_type -> %s (luu vao NVS)", InputTypeName(type));
    return true;
}

bool SelectableAudioCodec::SetAudioOutputType(AudioOutputType type) {
    if (!OutputTypeSupported(type)) {
        ESP_LOGW(TAG, "output_type '%d' khong duoc ho tro tren board nay",
                 static_cast<int>(type));
        return false;
    }
    const bool stop_wroom_stream =
        GetAudioOutputType() == AudioOutputType::kWroom &&
        type != AudioOutputType::kWroom;
    if (stop_wroom_stream) {
        EndCompressedStream();
    }
    portENTER_CRITICAL(&mutex_);
    if (output_type_ == type) {
        portEXIT_CRITICAL(&mutex_);
        ESP_LOGI(TAG, "output_type da la %s", OutputTypeName(type));
        return true;
    }
    output_type_ = type;
    portEXIT_CRITICAL(&mutex_);

    ApplyOutputLocked();

    Settings settings("audio", true);
    settings.SetInt("output_type", static_cast<int>(type));
    ESP_LOGW(TAG, "output_type -> %s (luu vao NVS)", OutputTypeName(type));
    return true;
}

AudioInputType SelectableAudioCodec::GetAudioInputType() const {
    portENTER_CRITICAL(&mutex_);
    const AudioInputType t = input_type_;
    portEXIT_CRITICAL(&mutex_);
    return t;
}

AudioOutputType SelectableAudioCodec::GetAudioOutputType() const {
    portENTER_CRITICAL(&mutex_);
    const AudioOutputType t = output_type_;
    portEXIT_CRITICAL(&mutex_);
    return t;
}

bool SelectableAudioCodec::IsOutputReady() const {
    const AudioOutputType type = GetAudioOutputType();
    if (type == AudioOutputType::kWroom) {
        return BtLink::A2dpConnected() && BtLink::WroomTcpConnected();
    }
    if (type == AudioOutputType::kMax98357) {
        portENTER_CRITICAL(&mutex_);
        const bool ready = tx_ready_;
        portEXIT_CRITICAL(&mutex_);
        return ready;
    }
    return false;
}

size_t SelectableAudioCodec::GetMicWaveform(int16_t* samples,
                                            size_t capacity) const {
    if (samples == nullptr || capacity == 0) {
        return 0;
    }
    std::lock_guard<std::mutex> lock(waveform_mutex_);
    const size_t count = std::min(capacity, mic_waveform_count_);
    const size_t start =
        (mic_waveform_head_ + kMicWaveformSize - count) % kMicWaveformSize;
    for (size_t i = 0; i < count; ++i) {
        samples[i] = mic_waveform_[(start + i) % kMicWaveformSize];
    }
    return count;
}

void SelectableAudioCodec::StoreMicWaveform(const int16_t* samples,
                                            size_t count) {
    if (samples == nullptr) {
        return;
    }
    std::lock_guard<std::mutex> lock(waveform_mutex_);
    for (size_t i = 0; i < count; ++i) {
        if ((mic_waveform_decimator_++ & 0x03U) != 0) {
            continue;
        }
        mic_waveform_[mic_waveform_head_] = samples[i];
        mic_waveform_head_ = (mic_waveform_head_ + 1) % kMicWaveformSize;
        mic_waveform_count_ =
            std::min(mic_waveform_count_ + 1, kMicWaveformSize);
    }
}

/* --------------------- I2S: mic I2S0 / loa I2S1 --------------------- */

namespace {

/* Slot 32-bit stereo cho ca 2 chieu: INMP441 can slot 32-bit (24-bit
 * data), MAX98357 nhan 16-bit nam trong cung dinh dang. */
i2s_std_config_t MakeStdConfig(uint32_t rate_hz,
                               gpio_num_t bclk, gpio_num_t ws,
                               gpio_num_t din, gpio_num_t dout) {
    i2s_std_config_t std_cfg = {};
    std_cfg.clk_cfg.sample_rate_hz = rate_hz;
    std_cfg.clk_cfg.clk_src = I2S_CLK_SRC_DEFAULT;
    std_cfg.clk_cfg.mclk_multiple = I2S_MCLK_MULTIPLE_256;
#ifdef I2S_HW_VERSION_2
    std_cfg.clk_cfg.ext_clk_freq_hz = 0;
#endif
    std_cfg.slot_cfg.data_bit_width = I2S_DATA_BIT_WIDTH_32BIT;
    std_cfg.slot_cfg.slot_bit_width = I2S_SLOT_BIT_WIDTH_AUTO;
    std_cfg.slot_cfg.slot_mode = I2S_SLOT_MODE_STEREO;
    std_cfg.slot_cfg.slot_mask = I2S_STD_SLOT_BOTH;
    std_cfg.slot_cfg.ws_width = I2S_DATA_BIT_WIDTH_32BIT;
    std_cfg.slot_cfg.ws_pol = false;
    std_cfg.slot_cfg.bit_shift = true;
#ifdef I2S_HW_VERSION_2
    std_cfg.slot_cfg.left_align = true;
    std_cfg.slot_cfg.big_endian = false;
    std_cfg.slot_cfg.bit_order_lsb = false;
#endif
    std_cfg.gpio_cfg.mclk = I2S_GPIO_UNUSED;
    std_cfg.gpio_cfg.bclk = bclk;
    std_cfg.gpio_cfg.ws   = ws;
    std_cfg.gpio_cfg.din  = din;
    std_cfg.gpio_cfg.dout = dout;
    std_cfg.gpio_cfg.invert_flags.mclk_inv = false;
    std_cfg.gpio_cfg.invert_flags.bclk_inv = false;
    std_cfg.gpio_cfg.invert_flags.ws_inv   = false;
    return std_cfg;
}

} // namespace

/* Kenh RX rieng cho mic INMP441 tren I2S0: BCLK/WS do chinh no sinh ra,
 * khong con phu thuoc TX "clock keeper" nhu duplex cu. */
bool SelectableAudioCodec::EnsureRxLocked() {
    if (rx_ready_) {
        return true;
    }
    if (pins_.bclk == GPIO_NUM_NC || pins_.ws == GPIO_NUM_NC ||
        pins_.din == GPIO_NUM_NC) {
        ESP_LOGE(TAG, "Thieu pin BCLK/WS/DIN cho mic I2S");
        return false;
    }

    i2s_chan_config_t chan_cfg = {
        .id = I2S_NUM_0,
        .role = I2S_ROLE_MASTER,
        .dma_desc_num = AUDIO_CODEC_DMA_DESC_NUM,
        .dma_frame_num = AUDIO_CODEC_DMA_FRAME_NUM,
        .auto_clear_after_cb = true,
        .auto_clear_before_cb = false,
        .intr_priority = 0,
    };
    esp_err_t err = i2s_new_channel(&chan_cfg, nullptr, &rx_handle_);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2s_new_channel RX loi: %s", esp_err_to_name(err));
        return false;
    }

    const i2s_std_config_t std_cfg = MakeStdConfig(
        static_cast<uint32_t>(input_sample_rate_),
        pins_.bclk, pins_.ws, pins_.din, I2S_GPIO_UNUSED);
    err = i2s_channel_init_std_mode(rx_handle_, &std_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2s init RX loi: %s", esp_err_to_name(err));
        return false;
    }
    rx_ready_ = true;
    ESP_LOGI(TAG, "I2S mic san sang (I2S0 RX): BCLK=%d WS=%d DIN=%d @ %d Hz",
             pins_.bclk, pins_.ws, pins_.din, input_sample_rate_);
    return true;
}

/* Kenh TX rieng cho MAX98357 tren I2S1: pin spk_* doc lap hoan toan voi
 * mic. Neu spk_* = NC thi fallback ve bus pins_.bclk/ws/dout (chia se
 * voi mic -> khong dung dong thoi duoc). */
bool SelectableAudioCodec::EnsureTxLocked() {
    if (tx_ready_) {
        return true;
    }
    const gpio_num_t tbclk = (pins_.spk_bclk != GPIO_NUM_NC)
                                 ? pins_.spk_bclk : pins_.bclk;
    const gpio_num_t tws   = (pins_.spk_ws != GPIO_NUM_NC)
                                 ? pins_.spk_ws   : pins_.ws;
    const gpio_num_t tdout = (pins_.spk_dout != GPIO_NUM_NC)
                                 ? pins_.spk_dout : pins_.dout;
    if (tbclk == GPIO_NUM_NC || tws == GPIO_NUM_NC ||
        tdout == GPIO_NUM_NC) {
        ESP_LOGE(TAG, "Thieu pin BCLK/WS/DOUT cho loa I2S");
        return false;
    }

    i2s_chan_config_t chan_cfg = {
        .id = I2S_NUM_1,
        .role = I2S_ROLE_MASTER,
        .dma_desc_num = AUDIO_CODEC_DMA_DESC_NUM,
        .dma_frame_num = AUDIO_CODEC_DMA_FRAME_NUM,
        .auto_clear_after_cb = true,
        .auto_clear_before_cb = false,
        .intr_priority = 0,
    };
    esp_err_t err = i2s_new_channel(&chan_cfg, &tx_handle_, nullptr);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2s_new_channel TX loi: %s", esp_err_to_name(err));
        return false;
    }

    const i2s_std_config_t std_cfg = MakeStdConfig(
        static_cast<uint32_t>(output_sample_rate_),
        tbclk, tws, I2S_GPIO_UNUSED, tdout);
    err = i2s_channel_init_std_mode(tx_handle_, &std_cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2s init TX loi: %s", esp_err_to_name(err));
        return false;
    }
    tx_ready_ = true;
    ESP_LOGI(TAG, "I2S loa san sang (I2S1 TX): BCLK=%d WS=%d DOUT=%d @ %d Hz",
             tbclk, tws, tdout, output_sample_rate_);
    return true;
}

void SelectableAudioCodec::ApplyInputLocked() {
    const bool need_i2s = (input_type_ == AudioInputType::kInmp441);
    /* Cap nguon mic qua load switch (GPIO48): khong co VDD thi SD line
     * floating = toan 1 (0xFFFFFFFF) - da gap: stream chay nhung mic im. */
    if (pins_.mic_vdd != GPIO_NUM_NC) {
        static bool s_vdd_configured = false;
        if (!s_vdd_configured) {
            const gpio_config_t vdd_cfg = {
                .pin_bit_mask = (1ULL << pins_.mic_vdd),
                .mode = GPIO_MODE_OUTPUT,
                .pull_up_en = GPIO_PULLUP_DISABLE,
                .pull_down_en = GPIO_PULLDOWN_DISABLE,
                .intr_type = GPIO_INTR_DISABLE,
            };
            gpio_config(&vdd_cfg);
            s_vdd_configured = true;
        }
        gpio_set_level(pins_.mic_vdd, need_i2s ? 1 : 0);
        if (need_i2s) {
            vTaskDelay(pdMS_TO_TICKS(10));   /* cho mic on dinh truoc khi doc */
        }
    }
    if (need_i2s && !EnsureRxLocked()) {
        ESP_LOGE(TAG, "Khong tao duoc I2S cho INMP441");
        return;
    }
    if (rx_handle_ != nullptr) {
        const bool want = need_i2s && input_enabled_;
        if (want && !rx_on_) {
            i2s_channel_enable(rx_handle_);
            rx_on_ = true;
        } else if (!want && rx_on_) {
            i2s_channel_disable(rx_handle_);
            rx_on_ = false;
        }
    }
    SyncTxLocked();
    ESP_LOGI(TAG, "input %s (%s)", InputTypeName(input_type_),
             need_i2s ? "INMP441 I2S" : "UART text");
}

void SelectableAudioCodec::ApplyOutputLocked() {
    const bool need_i2s = (output_type_ == AudioOutputType::kMax98357);
    if (need_i2s && !EnsureTxLocked()) {
        ESP_LOGE(TAG, "Khong tao duoc I2S cho MAX98357");
        return;
    }
    if (pins_.amp_sd != GPIO_NUM_NC) {
        const int lvl = (need_i2s && output_enabled_) ? 1 : 0;
        gpio_set_level(pins_.amp_sd, lvl);
    }
    SyncTxLocked();
    ESP_LOGI(TAG, "output %s (%s)", OutputTypeName(output_type_),
             need_i2s ? "MAX98357 I2S" : (output_type_ == AudioOutputType::kWroom ? "WROOM BT" : "UART text"));
}

/* TX (I2S1) chi can bat khi output la MAX98357. RX (I2S0) co clock rieng
 * nen khong con can "clock keeper" — 2 chieu doc lap hoan toan. */
bool SelectableAudioCodec::WantTxLocked() const {
    return (output_type_ == AudioOutputType::kMax98357 && output_enabled_);
}

void SelectableAudioCodec::SyncTxLocked() {
    bool act = false;
    bool want = false;
    portENTER_CRITICAL(&mutex_);
    want = WantTxLocked();
    act = (tx_ready_ && tx_handle_ != nullptr && (want != tx_on_));
    portEXIT_CRITICAL(&mutex_);
    if (!act) {
        return;
    }
    esp_err_t err = want ? i2s_channel_enable(tx_handle_)
                         : i2s_channel_disable(tx_handle_);
    if (err == ESP_OK) {
        portENTER_CRITICAL(&mutex_);
        tx_on_ = want;
        portEXIT_CRITICAL(&mutex_);
    } else {
        ESP_LOGW(TAG, "i2s tx %s loi: %s", want ? "enable" : "disable",
                 esp_err_to_name(err));
    }
}

/* input_gain_ tinh theo dB -> he so tuyen tinh (mac dinh 15 dB ~ 5.6x). */
float SelectableAudioCodec::LinearInputGain() const {
    return std::pow(10.0f, input_gain_ / 20.0f);
}

/* ------------------------------ Read / Write ------------------------------ */

/* Noise gate mic (fs=24 kHz, bien do 16-bit SAU band-pass + gain):
 * envelope follower co hysteresis - tieng dong duoi nguong bi ne xuong
 * san, tieng noi di qua nguyen ven. Nguong de tune: NG_OPEN cao
 * = chat hon (co the an dau am nho), NG_FLOOR thap = mut gan nhu tuyet
 * doi. He so per-sample: attack ~2 ms, release ~80 ms; gain muot nhanh
 * khi mo, cham khi dong de khong cat duoi tu.
 *
 * Luu y: envelope tinh SAU gain, nen nguong tuyet doi nay tuong ung bien do
 * raw nho hon truoc ~2.8x -> bat duoc giong xa hon.
 * VAN DE da gap: khi mic co nhieu NEN manh (mic gan quat/nguon, raw rms
 * ~11-16k = -9 dBFS) thi nguong co dinh 300 luon bi vuot -> cong MO SUOT,
 * AI server va mic test chi nhan nhieu. Vi vay nguong thuc te =
 * max(hang so duoi day, san nhieu dong x 2.5/1.5): san chi bam len rat
 * cham (~20 s) nen tieng noi khong keo nguong len theo kip. */
static constexpr float kNgOpen      = 300.0f;   /* nguong mo toi thieu */
static constexpr float kNgClose     = 120.0f;   /* nguong dong toi thieu */
static constexpr float kNgFloor     = 0.03f;    /* gain khi dong (~-30 dB) */
static constexpr float kNgEnvAtk    = 0.05f;    /* envelope bam len */
static constexpr float kNgEnvRel    = 0.0008f;  /* envelope tut cham */
static constexpr float kNgGainAtk   = 0.4f;     /* gain mo cong nhanh */
static constexpr float kNgGainRel   = 0.001f;   /* gain dong cong cham */
static constexpr float kNgFloorDown = 0.01f;    /* san bam xuong (~4 ms) */
static constexpr float kNgFloorUp   = 0.000002f;/* san bam len (~20 s) */

/* AGC mic (thay gain co dinh 15 dB):
 *  - do RMS SAU band-pass cua block vua doc (truoc gain) -> sai so 1 block
 *    (~32 ms) khong dang ke;
 *  - gain giam nhanh (0.5/block) khi qua to, tang cham (0.05/block) va chi
 *    khi co tin hieu that -> im lang khong lam gain tu tang (khong keo
 *    nhieu nen len);
 *  - gioi han -30 dB .. +12 dB quanh gain goc (input_gain_ = 15 dB). */
static constexpr float kAgcTargetRms = 2500.0f;  /* ~-22 dBFS */
static constexpr float kAgcFloorRaw  = 150.0f;   /* duoi muc nay = im lang */
static constexpr float kAgcMinRel    = 0.0316f;  /* -30 dB so voi gain goc */
static constexpr float kAgcMaxRel    = 3.9811f;  /* +12 dB so voi gain goc */
static constexpr float kAgcDown      = 0.5f;     /* bam xuong nhanh */
static constexpr float kAgcUp        = 0.05f;    /* bam len cham */
static constexpr float kAgcSmooth    = 0.0015f;  /* muot gain per-sample */

/* Bo dem clip mic (static: doc/ghi trong Read, tranh member cho 1 counter). */
static uint32_t s_mic_clipped;
static uint32_t s_mic_clipped_reported;

int SelectableAudioCodec::Read(int16_t* dest, int samples) {
    portENTER_CRITICAL(&mutex_);
    const AudioInputType type = input_type_;
    portEXIT_CRITICAL(&mutex_);

    if (type != AudioInputType::kInmp441) {
        return 0;   /* UART input khong qua codec */
    }

    /* INMP441: 24-bit data trong slot 32-bit, stereo slot (mono o kenh trai).
     * Voi slot 32-bit doc nguyen int32 roi >>8 nhu codec INMP441 chuyen biet.
     * Buffer scratch dung lai (khong malloc/free moi lan doc), uu tien
     * INTERNAL RAM, giam PSRAM traffic tren duong audio nong.
     *
     * QUAN TRONG: rx_scratch_size_ la DUNG LUONG (capacity, chi tang), con so
     * byte doc tu I2S phai la `need` cua LAN GOI NAY. Truoc day doc theo
     * rx_scratch_size_ nen sau khi "Test mic" (1440 mau @24 kHz = 11520 B)
     * lam scratch to ra, moi lan doc sau do (wake word/ASR can 768 mau =
     * 6144 B) van block 60 ms va lay 1440 frame roi vut di 672 frame:
     * mic chi con ~54% mau, audio bi khoet lo 28 ms moi 60 ms -> wakenet
     * gan nhu khong bao gio khop va ASR cung bi cat vun. */
    const size_t need = static_cast<size_t>(samples) * 2;
    if (rx_scratch_size_ < need) {
        heap_caps_free(rx_scratch_);
        rx_scratch_ = nullptr;
        rx_scratch_ = static_cast<int32_t*>(
            heap_caps_malloc(need * sizeof(int32_t),
                             MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
        if (rx_scratch_ == nullptr) {
            rx_scratch_ = static_cast<int32_t*>(
                heap_caps_malloc(need * sizeof(int32_t),
                                 MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        }
        if (rx_scratch_ == nullptr) {
            rx_scratch_size_ = 0;
            return 0;
        }
        rx_scratch_size_ = need;
    }
    int32_t* buffer = rx_scratch_;
    size_t bytes_read = 0;
    /* Timeout 500ms thay portMAX_DELAY: neu RX channel enable nhung khong
     * co data (I2S loi/wiring), read block vo han -> MicStep/stream task
     * treo lang le, 0 goi Opus ma khong co log loi nao. */
    esp_err_t err = i2s_channel_read(rx_handle_, buffer,
                                     need * sizeof(int32_t),
                                     &bytes_read, pdMS_TO_TICKS(500));
    static int s_empty_reads = 0;
    if (err == ESP_ERR_TIMEOUT || (err == ESP_OK && bytes_read == 0)) {
        /* RX enable nhung khong co data (I2S loi/wiring): read se retry
         * mai mai. Log rate-limited de chan doan thay vi im lang. */
        if ((++s_empty_reads % 40) == 1) {   /* ~20s o nhip goi 500ms */
            ESP_LOGW(TAG, "i2s_channel_read timeout: RX khong co data");
        }
        return 0;
    }
    if (err != ESP_OK) {
        /* INVALID_STATE = RX channel dang tat; loi khac hiem. Rate-limit
         * vi caller (MicStep) co the goi lai moi 1 ms. */
        static int s_read_errors = 0;
        if ((++s_read_errors % 500) == 1) {
            ESP_LOGW(TAG, "i2s_channel_read loi: %s", esp_err_to_name(err));
        }
        return 0;
    }
    s_empty_reads = 0;
    /* Dump raw int32 vai frame dau tien sau khi doc OK: phan biet
     * "SD toan 0" (mic/phan cung) vs "co data nhung convert sai"
     * (firmware shift/slot). */
    static bool s_raw_dumped = false;
    if (!s_raw_dumped && bytes_read >= 8 * sizeof(int32_t)) {
        s_raw_dumped = true;
        ESP_LOGI(TAG, "RX raw: f0=%08lx f1=%08lx f2=%08lx f3=%08lx (bytes_read=%u)",
                 static_cast<unsigned long>(buffer[0]),
                 static_cast<unsigned long>(buffer[1]),
                 static_cast<unsigned long>(buffer[2]),
                 static_cast<unsigned long>(buffer[3]),
                 static_cast<unsigned>(bytes_read));
    }
    const int got = static_cast<int>(bytes_read / sizeof(int32_t));
    /* Cache gain tuyen tinh: LinearInputGain() dung std::pow (double,
     * software-emulate) moi lan Read - lang phi ~100us x 50 lan/s. */
    if (input_gain_ != mic_gain_db_) {
        mic_gain_linear_ = std::pow(10.0f, input_gain_ / 20.0f);
        mic_gain_db_ = input_gain_;
    }
    const float gain = mic_gain_linear_;
    /* AGC: khoi tao bang gain goc, gioi han theo gain goc hien tai (UART co
     * the doi input_gain_ luc dang chay). */
    if (agc_target_ <= 0.0f) {
        agc_target_ = gain;
        agc_cur_ = gain;
    }
    const float agc_min = gain * kAgcMinRel;
    const float agc_max = gain * kAgcMaxRel;
    agc_target_ = std::clamp(agc_target_, agc_min, agc_max);
    const int frames = std::min(samples, got / 2);

    /* INMP441 chi xuat data tren 1 slot (L/R=GND -> trai, =VDD -> phai);
     * slot con lai SD floating -> nhieu ngau nhien full-scale HOAC treo
     * gan 0. Ca 2 luat bien-do don gian deu tung chon sai:
     *  - "kenh to hon"  -> chon nham kenh nhieu random (PCM dinh 32767).
     *  - "kenh nho hon" -> chon nham kenh float treo ~0 (PCM dinh ~14,
     *    im lặng hoan toan - da gap).
     * Cach dung: tin hieu mic that la audio band-limited -> cac sample
     * lien ke co tuong quan (co the duong hoac am tuy tan so). Nhieu random
     * co corr ~ 0, kenh constant corr vo nghia. So sanh |score| = |corr| *
     * RMS de khong loai tin hieu chi vi autocorrelation am. Danh gia LAI moi Read:
     * re-eval moi buffer re hon la khoa vinh vien 1 lan (neu lan dau
     * tien room im tuyet doi thi ca 2 kenh ~0 -> chon bua -> mic chet
     * mai). Chi phi ~4 phep nhan/frame, nho so voi i2s read. */
    /* SCORE tren thanh phan AC (da tru mean): kenh float "treo" co the la
     * DC constant LON (da gap: raw slot = hang so -> autocorr=1 -> score
     * khung khiep -> chon nham -> PCM kep +-32767 = tieng ree). Tru mean
     * truoc: constant -> var~0 -> score~0 -> luon thua kenh mic that.
     * Nhieu random -> cov~0 -> score~0. Chi con tin hieu AC tuong quan. */
    int chan = 0;
    if (frames > 1) {
        /* FLOAT, khong double: ESP32-S3 khong co FPU double -> moi phep
         * double la software-emulate ~50x cham hon. Vong lap nay chay moi
         * Read (~50 lan/s x 480 frame) nen double tung an mat vai ms/frame
         * -> tong nhip <50 goi/s -> underrun. */
        float sx_l = 0.0f, sxx_l = 0.0f, sxy_l = 0.0f;
        float sx_r = 0.0f, sxx_r = 0.0f, sxy_r = 0.0f;
        int32_t pl = buffer[0] >> 8, pr = buffer[1] >> 8;
        for (int i = 0; i < frames; ++i) {
            const int32_t l = buffer[i * 2] >> 8;
            const int32_t r = buffer[i * 2 + 1] >> 8;
            const float lf = static_cast<float>(l);
            const float rf = static_cast<float>(r);
            sx_l += lf;  sxx_l += lf * lf;
            sx_r += rf;  sxx_r += rf * rf;
            sxy_l += static_cast<float>(pl) * lf;  pl = l;
            sxy_r += static_cast<float>(pr) * rf;  pr = r;
        }
        const float n = static_cast<float>(frames);
        /* mean/var/cov tren AC; score = cov/sqrt(var) ~ bien do * corr.
         * var <= 0 (kenh constant/DC thuan) -> score 0 -> khong bao gio
         * thang kenh co tin hieu that. */
        auto ac_score = [&](float sx, float sxx, float sxy) {
            const float mean = sx / n;
            const float var = sxx / n - mean * mean;
            const float cov = sxy / (n - 1.0f) - mean * mean;
            return (var > 1.0f) ? cov / std::sqrt(var) : 0.0f;
        };
        const float score_l = ac_score(sx_l, sxx_l, sxy_l);
        const float score_r = ac_score(sx_r, sxx_r, sxy_r);
        chan = (std::fabs(score_r) > std::fabs(score_l)) ? 1 : 0;
        static int s_sel_log = 0;
        if ((++s_sel_log % 250) == 1) {
            ESP_LOGI(TAG,
                     "INMP441 channel AC: score L=%.1f R=%.1f -> %s",
                     score_l, score_r, chan == 0 ? "LEFT" : "RIGHT");
        }
    }

    if (frames == 0) {
        /* bytes_read>0 nhung < 8 byte (chua du 1 frame stereo 32-bit):
         * read "thanh cong" ma khong co frame nao -> caller retry im
         * lang. Day chinh la khe ho trong log chuan doan. */
        static int s_partial_reads = 0;
        if ((++s_partial_reads % 500) == 1) {
            ESP_LOGW(TAG, "i2s_channel_read partial: %u byte (frames=0)",
                     static_cast<unsigned>(bytes_read));
        }
        return 0;
    }
    /* Band-pass mic tai fs=24 kHz: HP ~200 Hz bac 2 + LP ~4 kHz bac 4
     * (2 biquad Butterworth Q=0.541/1.306 noi tiep) -> cat DC/hum/rumble
     * tan so thap va hiss trang tan so cao dien hinh cua INMP441, giu
     * formant giong noi. He so tinh 1 lan (RBJ cookbook), Direct Form 1. */
    if (!mic_biquad_ready_) {
        mic_biquad_ready_ = true;
        const float fs = static_cast<float>(input_sample_rate_);
        auto biquad = [&](MicBiquad& bq, bool highpass, float fc, float q) {
            const float w0 = 2.0f * 3.14159265f * fc / fs;
            const float cw = std::cos(w0), sw = std::sin(w0);
            const float alpha = sw / (2.0f * q);
            if (highpass) {
                const float b0 = (1.0f + cw) * 0.5f;
                bq.b0 = b0; bq.b1 = -2.0f * b0; bq.b2 = b0;
            } else {
                const float b0 = (1.0f - cw) * 0.5f;
                bq.b0 = b0; bq.b1 = 1.0f - cw; bq.b2 = b0;
            }
            const float a0 = 1.0f + alpha;
            bq.a1 = -2.0f * cw / a0;
            bq.a2 = (1.0f - alpha) / a0;
            const float inv = 1.0f / a0;
            bq.b0 *= inv; bq.b1 *= inv; bq.b2 *= inv;
        };
        biquad(mic_hp_,  true,  200.0f, 0.70710678f);
        biquad(mic_lp_,  false, 4000.0f, 0.54119610f);
        biquad(mic_lp2_, false, 4000.0f, 1.30656296f);
    }
    float sum_sq = 0.0f;     /* nang luong SAU band-pass (AGC) */
    float in_sq = 0.0f;      /* nang luong TRUOC band-pass (chan doan hum) */
    float raw_peak = 0.0f;
    float prev_lp2 = 0.0f;
    int zc = 0;
    for (int i = 0; i < frames; ++i) {
        /* Kenh da chon o tren (mic that, khong phai slot floating).
         * Scale: raw 32-bit >>8 = sample 24-bit (+-8.4 trieu) -> phai >>8
         * tiep ve 16-bit. Filter tren tin hieu goc, gain ap dung cuoi. */
        const int32_t pick24 = (chan == 0 ? buffer[i * 2]
                                        : buffer[i * 2 + 1]) >> 8;
        const float x = static_cast<float>(pick24 >> 8);
        /* HP -> LP (Direct Form 1). */
        const float hp = mic_hp_.b0 * x + mic_hp_.b1 * mic_hp_.x1 +
                         mic_hp_.b2 * mic_hp_.x2 - mic_hp_.a1 * mic_hp_.y1 -
                         mic_hp_.a2 * mic_hp_.y2;
        mic_hp_.x2 = mic_hp_.x1; mic_hp_.x1 = x;
        mic_hp_.y2 = mic_hp_.y1; mic_hp_.y1 = hp;
        const float lp = mic_lp_.b0 * hp + mic_lp_.b1 * mic_lp_.x1 +
                         mic_lp_.b2 * mic_lp_.x2 - mic_lp_.a1 * mic_lp_.y1 -
                         mic_lp_.a2 * mic_lp_.y2;
        mic_lp_.x2 = mic_lp_.x1; mic_lp_.x1 = hp;
        mic_lp_.y2 = mic_lp_.y1; mic_lp_.y1 = lp;
        /* Bac 2 tiep theo -> tong bac 4, rolloff 24 dB/oct cat hiss manh hon. */
        const float lp2 = mic_lp2_.b0 * lp + mic_lp2_.b1 * mic_lp2_.x1 +
                          mic_lp2_.b2 * mic_lp2_.x2 - mic_lp2_.a1 * mic_lp2_.y1 -
                          mic_lp2_.a2 * mic_lp2_.y2;
        mic_lp2_.x2 = mic_lp2_.x1; mic_lp2_.x1 = lp;
        mic_lp2_.y2 = mic_lp2_.y1; mic_lp2_.y1 = lp2;
        /* Do muc tin hieu goc (truoc gain) cho AGC + chan doan nhieu:
         * sum_sq = sau band-pass, in_sq = truoc band-pass (chenh nhieu =
         * hum tan thap), zc = so lan doi dau (>0.25 = nhieu trang/dien,
         * ~0.02-0.1 = giong noi). */
        sum_sq += lp2 * lp2;
        in_sq += x * x;
        if ((lp2 >= 0.0f) != (prev_lp2 >= 0.0f)) {
            ++zc;
        }
        prev_lp2 = lp2;
        const float abs_lp2 = std::fabs(lp2);
        if (abs_lp2 > raw_peak) raw_peak = abs_lp2;
        /* Gain AGC muot per-sample (~28 ms) de khong nghe "bac thang". */
        agc_cur_ += (agc_target_ - agc_cur_) * kAgcSmooth;
        const float y = lp2 * agc_cur_;
        /* Noise gate: envelope tren |y|, hysteresis open/close, gain
         * muot 2 chieu. Tieng phong/quat bi nen -30 dB -> AI server va
         * WROOM khong nhan nhieu san. */
        const float a = std::fabs(y);
        if (ng_floor_ <= 0.0f) {
            ng_floor_ = a;      /* sample dau tien: lay luon lam san */
        }
        ng_floor_ += (a - ng_floor_) *
                     (a < ng_floor_ ? kNgFloorDown : kNgFloorUp);
        ng_env_ += (a - ng_env_) * (a > ng_env_ ? kNgEnvAtk : kNgEnvRel);
        if (ng_env_ >= std::max(kNgOpen, ng_floor_ * 2.5f)) {
            ng_open_ = true;
        } else if (ng_env_ <= std::max(kNgClose, ng_floor_ * 1.5f)) {
            ng_open_ = false;
        }
        const float ng_target = ng_open_ ? 1.0f : kNgFloor;
        ng_gain_ += (ng_target - ng_gain_) *
                    (ng_target > ng_gain_ ? kNgGainAtk : kNgGainRel);
        /* Soft limiter thay cho hard clamp: gain lam giong noi GAN rat manh,
         * hard clamp gay meo cung (hai bac) -> ASR kem. Tren nguong 26000
         * nen he so 1/4 (toi 32767 khi input ~53000), duoi nguong giu
         * nguyen nen tieng xa khong bi anh huong. */
        float v = y * ng_gain_;
        constexpr float kSoftKnee = 26000.0f;
        if (v > kSoftKnee) {
            v = kSoftKnee + (v - kSoftKnee) * 0.25f;
            if (v > 32767.0f) v = 32767.0f;
        } else if (v < -kSoftKnee) {
            v = -kSoftKnee + (v + kSoftKnee) * 0.25f;
            if (v < -32768.0f) v = -32768.0f;
        }
        const int16_t out = static_cast<int16_t>(v);
        /* Dem sample cham rail: gain qua nong hoac tin hieu qua manh ->
         * clip truoc khi toi Opus encoder = meo ngay tu nguon. */
        if (out == 32767 || out == -32768) {
            ++s_mic_clipped;
        }
        dest[i] = out;
    }
    StoreMicWaveform(dest, static_cast<size_t>(frames));
    /* Cap nhat AGC cho block KE TIEP: RMS sau band-pass cua block vua doc
     * (truoc gain) -> gain = target/rms, giam nhanh / tang cham. */
    if (frames > 0) {
        const float band_rms = std::sqrt(sum_sq / static_cast<float>(frames));
        if (band_rms > kAgcFloorRaw) {
            float desired = kAgcTargetRms / band_rms;
            desired = std::clamp(desired, agc_min, agc_max);
            if (desired < agc_target_) {
                agc_target_ += (desired - agc_target_) * kAgcDown;
            } else if (ng_open_ || band_rms > kAgcFloorRaw * 2.5f) {
                /* Chi tang khi co tin hieu that: im lang ma tang gain thi
                 * chi keo nhieu nen len (ro rang nhat khi mic -9 dBFS). */
                agc_target_ += (desired - agc_target_) * kAgcUp;
            }
        }
    }
    /* Rate-limit ~5 s: bao muc tin hieu + gain de chan doan tu log.
     * avg = trung binh ca cua so (phai la muc nen khi im lang), peak = dinh,
     * zcr = ty le doi dau (>0.25 = nhieu trang/dien, ~0.02-0.1 = giong noi),
     * in/band = RMS truoc/sau band-pass (chenh nhieu = hum tan thap). */
    static int64_t s_clip_log_us = 0;
    static double s_sq_win = 0.0, s_in_sq_win = 0.0;
    static uint64_t s_n_win = 0, s_zc_win = 0;
    static float s_peak_win = 0.0f;
    s_sq_win += sum_sq;
    s_in_sq_win += in_sq;
    s_n_win += static_cast<uint64_t>(frames);
    s_zc_win += static_cast<uint64_t>(zc);
    if (raw_peak > s_peak_win) s_peak_win = raw_peak;
    const int64_t now = esp_timer_get_time();
    if (now - s_clip_log_us >= 5LL * 1000 * 1000) {
        s_clip_log_us = now;
        const unsigned long clipped =
            static_cast<unsigned long>(s_mic_clipped - s_mic_clipped_reported);
        s_mic_clipped_reported = s_mic_clipped;
        const float gain_db = 20.0f * std::log10f(
            agc_target_ > 0.0f ? agc_target_ : 1.0f);
        const float n = (s_n_win > 0) ? static_cast<float>(s_n_win) : 1.0f;
        const float band_rms = static_cast<float>(std::sqrt(s_sq_win / n));
        const float in_rms = static_cast<float>(std::sqrt(s_in_sq_win / n));
        const float zcr = static_cast<float>(s_zc_win) / n;
        const float crest = (band_rms > 1.0f) ? s_peak_win / band_rms : 0.0f;
        const float gate = ng_open_ ? 1.0f : kNgFloor;
        if (clipped > 0) {
            ESP_LOGW(TAG,
                     "Mic clip: %lu/5s | gain %.1f dB in rms %.0f band rms "
                     "%.0f peak %.0f zcr %.2f crest %.1f",
                     clipped, (double)gain_db, (double)in_rms,
                     (double)band_rms, (double)s_peak_win, (double)zcr,
                     (double)crest);
        } else {
            ESP_LOGI(TAG,
                     "Mic level: gain %.1f dB (base %.1f) in rms %.0f band "
                     "rms %.0f peak %.0f zcr %.2f crest %.1f gate %.2f "
                     "floor %.0f",
                     (double)gain_db, (double)input_gain_, (double)in_rms,
                     (double)band_rms, (double)s_peak_win, (double)zcr,
                     (double)crest, (double)gate, (double)ng_floor_);
        }
        s_peak_win = 0.0f;
        s_sq_win = 0.0;
        s_in_sq_win = 0.0;
        s_n_win = 0;
        s_zc_win = 0;
    }
    return frames;
}

/* WROOM chi nhan stream Opus (OPUS_START/DATA/END): voice AI di qua
 * ForwardCompressedPacket, mic test di qua S3PcmStreamer. PCM tho (am bao
 * noi bo kieu welcome.ogg) khong con duong sang WROOM -> bo qua. */
int SelectableAudioCodec::WriteI2sLocked(const int16_t* data, int samples) {
    if (tx_handle_ == nullptr) {
        return 0;
    }
    /* PCM vao la mono 16-bit; MAX98357 can stereo -> nhan doi kenh.
     * Slot 32-bit: ghi int32 = sample << 16 (MSB-aligned). */
    const float vol = std::clamp(static_cast<float>(output_volume_) / 100.0f,
                                 0.0f, 1.0f);
    constexpr int kChunk = 256;   /* frame stereo -> 256*2*4 = 2 KB stack */
    int32_t buf[kChunk * 2];
    int done = 0;
    while (done < samples) {
        const int n = std::min(kChunk, samples - done);
        for (int i = 0; i < n; ++i) {
            const float v = static_cast<float>(data[done + i]) * vol;
            const int32_t s = static_cast<int32_t>(std::clamp(v, -32768.0f, 32767.0f)) << 16;
            buf[i * 2]     = s;
            buf[i * 2 + 1] = s;
        }
        size_t written = 0;
        esp_err_t err = i2s_channel_write(tx_handle_, buf,
                                          static_cast<size_t>(n) * 2 * sizeof(int32_t),
                                          &written, pdMS_TO_TICKS(200));
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "i2s_channel_write loi: %s", esp_err_to_name(err));
            return done;
        }
        done += static_cast<int>(written / (2 * sizeof(int32_t)));
        if (written == 0) {
            break;
        }
    }
    return done;
}

int SelectableAudioCodec::Write(const int16_t* data, int samples) {
    if (samples <= 0) {
        return 0;
    }
    portENTER_CRITICAL(&mutex_);
    const AudioOutputType type = output_type_;
    const bool enabled = output_enabled_;
    portEXIT_CRITICAL(&mutex_);

    if (!enabled) {
        return samples;   /* bo qua am thanh khi output tat */
    }

    switch (type) {
        case AudioOutputType::kWroom:
            /* WROOM khong nhan PCM tho: encode Opus 24 kHz mono roi gui
             * qua cung duong OPUS_START/DATA/END voi voice. PushPcm block
             * theo nhip encoder khi FIFO day -> audio player (nhac/radio)
             * duoc pace theo thoi gian thuc thay vi bi drop. */
            S3PcmStreamer::PushPcm(data, samples, output_sample_rate_);
            return samples;
        case AudioOutputType::kMax98357:
            return WriteI2sLocked(data, samples);
        case AudioOutputType::kNone:
            return samples;
        case AudioOutputType::kUart:
        default:
            return samples;   /* UART text: khong co duong PCM */
    }
}

/* Forward Opus voice sang WROOM (~2-4 KB/s) thay vi decode -> PCM.
 * Giong Inmp441WroomAudioCodec::ForwardCompressedPacket. */
bool SelectableAudioCodec::ForwardCompressedPacket(
    const std::vector<uint8_t>& opus_packet, int sample_rate) {
    portENTER_CRITICAL(&mutex_);
    const bool is_wroom = (output_type_ == AudioOutputType::kWroom);
    portEXIT_CRITICAL(&mutex_);
    if (!is_wroom || opus_packet.empty() ||
        opus_packet.size() > BT_LINK_PCM_CHUNK_LEN) {
        return false;
    }
    /* Khong giu critical section quanh SendPcmPacket: TCP send co the block. */
    const uint32_t epoch = BtLink::ConnectionEpoch();
    portENTER_CRITICAL(&mutex_);
    const bool need_start =
        !wroom_opus_started_ ||
        epoch != wroom_conn_epoch_ ||
        (esp_timer_get_time() - wroom_last_opus_us_ > 500LL * 1000);
    portEXIT_CRITICAL(&mutex_);

    if (need_start) {
        /* Voice AI uu tien stream: xa FIFO nhac dang cho va bao sink PCM
         * nhuong decoder (sink se gui lai OPUS_START khi TTS ket thuc). */
        S3PcmStreamer::FlushPcm();
        S3PcmStreamer::SetVoiceActive(true);
        uint8_t start[3] = {
            1,
            static_cast<uint8_t>(sample_rate & 0xFF),
            static_cast<uint8_t>((sample_rate >> 8) & 0xFF),
        };
        if (!BtLink::SendPcmPacket(BT_LINK_MSG_OPUS_START, start, sizeof(start))) {
            return false;
        }
        portENTER_CRITICAL(&mutex_);
        wroom_opus_started_ = true;
        wroom_conn_epoch_ = epoch;
        portEXIT_CRITICAL(&mutex_);
    }
    if (!BtLink::SendPcmPacket(BT_LINK_MSG_OPUS_DATA,
                               opus_packet.data(), opus_packet.size())) {
        return false;
    }
    /* Voice dang chiem stream: sink PCM (nhac/radio) phai im cho toi khi
     * EndCompressedStream() duoc goi. */
    S3PcmStreamer::SetVoiceActive(true);
    /* Diagnostic: xac nhan voice AI co duoc forward sang WROOM khong. */
    static uint32_t s_fwd_count = 0;
    if ((++s_fwd_count % 100) == 1) {
        ESP_LOGI(TAG, "Forward Opus -> WROOM: goi %lu, %u byte, rate %d",
                 (unsigned long)s_fwd_count, (unsigned)opus_packet.size(),
                 sample_rate);
    }
    portENTER_CRITICAL(&mutex_);
    wroom_last_opus_us_ = esp_timer_get_time();
    portEXIT_CRITICAL(&mutex_);
    return true;
}

/* Het stream voice (server ngung gui / TTS stop): bao WROOM dong decoder
 * de A2DP suspend sach, tranh session sau bi "media ctrl THAT BAI" do
 * stream cu chua dong. */
void SelectableAudioCodec::EndCompressedStream() {
    portENTER_CRITICAL(&mutex_);
    const bool was_started = wroom_opus_started_;
    const bool is_wroom = (output_type_ == AudioOutputType::kWroom);
    wroom_opus_started_ = false;
    portEXIT_CRITICAL(&mutex_);
    if (is_wroom) {
        if (was_started) {
            BtLink::SendPcmPacket(BT_LINK_MSG_OPUS_END, nullptr, 0);
            ESP_LOGI(TAG, "Da gui OPUS_END sang WROOM");
            /* Nhac/radio (neu dang cho) gui lai OPUS_START o frame ke tiep. */
            S3PcmStreamer::FlushPcm();
        }
        S3PcmStreamer::SetVoiceActive(false);
    }
}
