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
    original_output_sample_rate_ = output_sample_rate;  // Luu gia tri goc de reset sau khi phat nhac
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
            if (enable) {
                /* Bat lai RX: mic/I2S vua cap dien -> bo frame khoi dong. */
                mic_reset_pending_ = true;
                mic_warmup_left_ = 0;
            }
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
            mic_reset_pending_ = true;
            mic_warmup_left_ = 0;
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

/* Noise gate mic sau band-pass + AGC. Trang thai dong/mo do speech
 * detector dieu khien (khong con nguong tuyet doi co dinh). Gain gate muot
 * nhanh khi mo, cham khi dong de khong cat duoi tu. */
static constexpr float kNgFloor     = 0.03f;    /* gain khi dong (~-30 dB) */
/* Mo cong ~2 ms (0.02/sample @24 kHz) de khong tao click moi lan gate mo. */
static constexpr float kNgGainAtk   = 0.02f;    /* gain mo cong ~2 ms */
static constexpr float kNgGainRel   = 0.001f;   /* gain dong cong cham ~40 ms */

/* Speech detector + adaptive noise floor tren tin hieu SAU band-pass.
 * RMS tinh theo block 120 mau @24 kHz = 5 ms -> ben voi impulse don le
 * (RMS bi pha loang) nhung van bam kip am tiet giong noi.
 *  - noise_floor_ tu thich nghi voi phong yen: giam nhanh (~100 ms), tang
 *    rat cham (~2.5 s) va dong bang khi dang co giong -> khong bao gio
 *    "hoc" giong noi thanh nen.
 *  - Mo khoa: RMS >= floor * 1.7 lien 3 block (15 ms), dong khi RMS <
 *    floor * 1.15 (hysteresis) + hangover 150 ms giu duoi am.
 *  - AGC chi nang gain trong luc co giong, tran 30 dB (thay vi 15 dB cu
 *    lam giong xa chi dat gain ~x5.6 van nghe nho); het giong tra ve 1.0x
 *    trong ~14 ms de khong khuech dai nhieu phong. */
static constexpr int   kDetectBlockSamples = 120;   /* 5 ms @24 kHz */
static constexpr int   kSpeechOnsetBlocks  = 12;    /* 60 ms lien tiep */
static constexpr int   kSpeechHangoverBlocks = 50;  /* 250 ms */
static constexpr int64_t kMicReadGapUs     = 400LL * 1000; /* doi nguon doc */
static constexpr float kSpeechOpenRatio    = 3.2f;
static constexpr float kSpeechCloseRatio   = 2.4f;
static constexpr float kSpeechAbsOpen      = 55.0f; /* RMS toi thieu (16-bit) */
static constexpr float kSpeechAbsClose     = 32.0f;
/* Trung vi RMS 9 block 5 ms = 45 ms: nhieu phong/click ngan (1-2 block)
 * bi loai han, con giong noi lien tuc >45 ms di qua gan nhu nguyen ven.
 * Truoc day dung EWMA 20 ms nen mot xung nhieu 5 ms cung keo gia tri len
 * hang chuc ms -> hangover khong bao gio het -> gate mo + AGC khuech dai
 * nen phong. */
static constexpr int   kSpeechMedianBlocks = 11;
static constexpr int   kNoiseInitBlocks    = 30;    /* 150 ms do nen ban dau */
static constexpr float kNoiseFloorDrop     = 0.05f;  /* /block ~100 ms */
static constexpr float kNoiseFloorRise     = 0.005f; /* /block ~0.8 s */
static constexpr float kAgcTarget          = 14000.0f; /* ~ -7 dBFS dinh */
static constexpr float kAgcMaxGain         = 20.0f;    /* 26 dB */
static constexpr float kAgcMinGain         = 0.4f;
static constexpr float kAgcPeakFloor       = 20.0f;
static constexpr float kAgcPeakDecayBlock  = 0.988f;  /* ~0.4 s/block 5 ms */
static constexpr int   kMicWarmupReads     = 5;       /* ~100 ms */

void SelectableAudioCodec::ResetMicProcessing() {
    mic_hp_.x1 = mic_hp_.x2 = mic_hp_.y1 = mic_hp_.y2 = 0.0f;
    mic_lp_.x1 = mic_lp_.x2 = mic_lp_.y1 = mic_lp_.y2 = 0.0f;
    mic_lp2_.x1 = mic_lp2_.x2 = mic_lp2_.y1 = mic_lp2_.y2 = 0.0f;
    agc_peak_ = 0.0f;
    agc_gain_ = 1.0f;
    agc_target_ = 1.0f;
    ng_env_ = 0.0f;
    ng_gain_ = 0.0f;
    ng_open_ = false;
    noise_floor_ = 0.0f;
    noise_floor_ready_ = false;
    noise_init_blocks_left_ = kNoiseInitBlocks;
    noise_init_sum_rms_ = 0.0f;
    speech_rms_ = 0.0f;
    for (int i = 0; i < kSpeechMedianBlocks; ++i) speech_hist_[i] = 0.0f;
    speech_hist_pos_ = 0;
    speech_hist_count_ = 0;
    mic_last_rms_ = 0.0f;
    speech_active_ = false;
    speech_onset_blocks_ = 0;
    speech_hold_blocks_ = 0;
    mic_blk_n_ = 0;
    mic_blk_sq_ = 0.0f;
    mic_blk_peak_ = 0.0f;
}

/* Bo dem clip mic (static: doc/ghi trong Read, tranh member cho 1 counter). */
static uint32_t s_mic_clipped;
static uint32_t s_mic_clipped_reported;
/* Thong ke block 5 ms trong cua so chan doan 5 s (chi de tinh chinh). */
static uint32_t s_stat_blocks;
static uint32_t s_stat_open;
static uint32_t s_stat_close;
static float s_stat_sm_max;
static float s_stat_rms_max;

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
    int chan = (mic_chan_ >= 0) ? mic_chan_ : 0;
    bool mic_locked = (mic_chan_ >= 0);
    if (frames > 1) {
        /* FLOAT, khong double (ESP32-S3 khong co FPU double). Scale sample
         * ve +-128 truoc khi cong binh phuong de giu do chinh xac float khi
         * frames ~480-960. */
        constexpr float kInv256 = 1.0f / 256.0f;
        const float x0l = static_cast<float>(buffer[0] >> 16) * kInv256;
        const float x0r = static_cast<float>(buffer[1] >> 16) * kInv256;
        float sx_l = x0l, sxx_l = x0l * x0l, sxy_l = 0.0f;
        float sx_r = x0r, sxx_r = x0r * x0r, sxy_r = 0.0f;
        float pk_l = std::fabs(x0l), pk_r = std::fabs(x0r);
        float prev_l = x0l, prev_r = x0r;
        for (int i = 1; i < frames; ++i) {
            const float lf = static_cast<float>(buffer[i * 2] >> 16) * kInv256;
            const float rf = static_cast<float>(buffer[i * 2 + 1] >> 16) * kInv256;
            sx_l += lf;  sxx_l += lf * lf;  sxy_l += prev_l * lf;
            sx_r += rf;  sxx_r += rf * rf;  sxy_r += prev_r * rf;
            prev_l = lf; prev_r = rf;
            const float al = std::fabs(lf), ar = std::fabs(rf);
            if (al > pk_l) pk_l = al;
            if (ar > pk_r) pk_r = ar;
        }
        const float n = static_cast<float>(frames);
        /* Phan biet mic that / slot floating bang tuong quan lag-1 chuan hoa
         * (corr = cov/var, khong phu thuoc bien do):
         *  - slot floating random full-scale: corr ~ 0 -> loai (truoc day
         *    score = rms*corr van co the thang mic that yen tinh).
         *  - slot floating treo ~0 hoac DC: var/rms ~ 0 -> loai.
         *  - mic that band-limited: corr cao (>0.3), rms hop ly. */
        struct ChStat { float rms; float corr; bool valid; };
        auto calc = [&](float sx, float sxx, float sxy, float pk) {
            ChStat s;
            const float mean = sx / n;
            const float var = sxx / n - mean * mean;
            const float cov = sxy / (n - 1.0f) - mean * mean;
            /* Tra ve scale 16-bit de so sanh voi cac nguong cu. */
            s.rms = (var > 0.0f) ? std::sqrt(var) * 256.0f : 0.0f;
            s.corr = (var > 1e-6f) ? cov / var : 0.0f;
            s.valid = (s.rms >= 8.0f) && (s.rms <= 28000.0f) &&
                      (pk * 256.0f <= 32000.0f) && (s.corr >= 0.30f);
            return s;
        };
        const ChStat sl = calc(sx_l, sxx_l, sxy_l, pk_l);
        const ChStat sr = calc(sx_r, sxx_r, sxy_r, pk_r);

        if (mic_chan_ < 0) {
            /* Chua khoa: uu tien kenh hop le co rms lon hon; neu ca hai
             * chua hop le (phong yen) thi kenh co tin hieu (rms>=2) thang
             * kenh treo ~0. Khong co tin hieu nao -> chua khoa, xuat im. */
            int pick = -1;
            if (sl.valid || sr.valid) {
                pick = (sr.valid && (!sl.valid || sr.rms > sl.rms)) ? 1 : 0;
            } else if (sl.rms >= 2.0f && sr.rms < 2.0f) {
                pick = 0;
            } else if (sr.rms >= 2.0f && sl.rms < 2.0f) {
                pick = 1;
            }
            if (pick >= 0) {
                mic_chan_ = pick;
                mic_locked = true;
                chan = pick;
                ResetMicProcessing();
                mic_chan_bad_frames_ = 0;
                mic_chan_switch_frames_ = 0;
                ESP_LOGI(TAG, "INMP441 chot kenh %s (L rms %.0f corr %.2f, R rms %.0f corr %.2f)",
                         pick == 0 ? "LEFT" : "RIGHT",
                         static_cast<double>(sl.rms), static_cast<double>(sl.corr),
                         static_cast<double>(sr.rms), static_cast<double>(sr.corr));
            }
        } else {
            chan = mic_chan_;
            const ChStat& cur = (chan == 0) ? sl : sr;
            const ChStat& oth = (chan == 0) ? sr : sl;
            if (cur.valid) {
                mic_chan_bad_frames_ = 0;
                mic_chan_switch_frames_ = 0;
            } else {
                ++mic_chan_bad_frames_;
                const bool oth_ok = oth.valid ||
                    (cur.rms < 2.0f && oth.rms >= 2.0f);
                mic_chan_switch_frames_ = oth_ok
                    ? (mic_chan_switch_frames_ + 1) : 0;
                /* 3 Read lien tiep (~60 ms) kenh kia hop le hon moi doi
                 * (hysteresis chong dao kenh do nhieu). */
                if (mic_chan_switch_frames_ >= 3) {
                    mic_chan_ = 1 - mic_chan_;
                    chan = mic_chan_;
                    mic_chan_bad_frames_ = 0;
                    mic_chan_switch_frames_ = 0;
                    ResetMicProcessing();
                    ESP_LOGI(TAG,
                             "INMP441 doi kenh -> %s (L rms %.0f corr %.2f, R rms %.0f corr %.2f)",
                             chan == 0 ? "LEFT" : "RIGHT",
                             static_cast<double>(sl.rms), static_cast<double>(sl.corr),
                             static_cast<double>(sr.rms), static_cast<double>(sr.corr));
                }
            }
        }
        static int s_sel_log = 0;
        if ((++s_sel_log % 250) == 1) {
            ESP_LOGI(TAG,
                     "INMP441 ch: L rms %.0f corr %.2f | R rms %.0f corr %.2f -> %s",
                     static_cast<double>(sl.rms), static_cast<double>(sl.corr),
                     static_cast<double>(sr.rms), static_cast<double>(sr.corr),
                     !mic_locked ? "chua khoa"
                                 : (chan == 0 ? "LEFT" : "RIGHT"));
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
    if (!mic_locked) {
        /* Chua xac dinh duoc kenh mic that (ca 2 slot deu ~0/khong hop le):
         * xuat im thay vi chon bua slot floating -> tranh nhieu trang. */
        memset(dest, 0, static_cast<size_t>(frames) * sizeof(int16_t));
        return frames;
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
    /* Reset + warmup sau khi bat RX / doi kenh / doi nguon doc (AFE <->
     * mic test): bo vai frame dau (nhieu khoi dong I2S/mic) va xuat im de
     * AGC/gate khong bam vao xung khoi dong. */
    const int64_t now_us_pre = esp_timer_get_time();
    if (mic_reset_pending_ ||
        (mic_last_read_us_ != 0 &&
         now_us_pre - mic_last_read_us_ > kMicReadGapUs)) {
        mic_reset_pending_ = false;
        ResetMicProcessing();
        mic_warmup_left_ = kMicWarmupReads;
    }
    mic_last_read_us_ = now_us_pre;
    if (mic_warmup_left_ > 0) {
        --mic_warmup_left_;
        memset(dest, 0, static_cast<size_t>(frames) * sizeof(int16_t));
        return frames;
    }
    /* Chan doan muc tin hieu (chi doc, khong doi xu ly): in/out rms + peak
     * de biet mic co tin hieu that khong va gain/gate co lam mat tieng khong.
     * In 5 s/lan cung nhip voi bo dem clip. */
    float diag_in_sq = 0.0f, diag_out_sq = 0.0f;
    float diag_in_peak = 0.0f, diag_out_peak = 0.0f;
    for (int i = 0; i < frames; ++i) {
        /* Kenh da chon o tren (mic that, khong phai slot floating).
         * Scale: raw 32-bit >>8 = sample 24-bit (+-8.4 trieu) -> phai >>8
         * tiep ve 16-bit. Filter tren tin hieu goc, gain ap dung cuoi. */
        const int32_t pick24 = (chan == 0 ? buffer[i * 2]
                                        : buffer[i * 2 + 1]) >> 8;
        const float x = static_cast<float>(pick24 >> 8);
        {
            const float ax = std::fabs(x);
            if (ax > diag_in_peak) diag_in_peak = ax;
            diag_in_sq += x * x;
        }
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

        /* Tich luy block 5 ms -> cap nhat noise floor / speech / AGC target. */
        const float aa = std::fabs(lp2);
        mic_blk_sq_ += lp2 * lp2;
        if (aa > mic_blk_peak_) mic_blk_peak_ = aa;
        if (++mic_blk_n_ >= kDetectBlockSamples) {
            mic_blk_n_ = 0;
            const float rms =
                std::sqrt(mic_blk_sq_ / static_cast<float>(kDetectBlockSamples));
            mic_blk_sq_ = 0.0f;
            const float blk_peak = mic_blk_peak_;
            mic_blk_peak_ = 0.0f;
            mic_last_rms_ = rms;
            speech_hist_[speech_hist_pos_] = rms;
            speech_hist_pos_ = (speech_hist_pos_ + 1) % kSpeechMedianBlocks;
            if (speech_hist_count_ < kSpeechMedianBlocks) {
                ++speech_hist_count_;
            }
            {
                float tmp[kSpeechMedianBlocks];
                for (int i = 0; i < speech_hist_count_; ++i) {
                    tmp[i] = speech_hist_[i];
                }
                for (int i = 1; i < speech_hist_count_; ++i) {
                    const float v = tmp[i];
                    int j = i - 1;
                    while (j >= 0 && tmp[j] > v) {
                        tmp[j + 1] = tmp[j];
                        --j;
                    }
                    tmp[j + 1] = v;
                }
                speech_rms_ = tmp[speech_hist_count_ / 2];
            }

            /* Peak-hold decay ~0.4 s, cap nhat theo dinh block. */
            agc_peak_ *= kAgcPeakDecayBlock;
            if (blk_peak > agc_peak_) agc_peak_ = blk_peak;
            if (agc_peak_ < kAgcPeakFloor) agc_peak_ = kAgcPeakFloor;

            if (!noise_floor_ready_) {
                /* 150 ms dau: tinh trung binh nen, giu gate dong/AGC 1x.
                 * Khong lay RMS block dau lam nen vi neu luc reset dung
                 * giua tieng noi thi noise floor se bi "hoc" thanh giong
                 * -> nguong mo qua cao -> mic cam mai. */
                noise_init_sum_rms_ += rms;
                if (--noise_init_blocks_left_ <= 0) {
                    noise_floor_ = std::max(
                        noise_init_sum_rms_ / static_cast<float>(kNoiseInitBlocks),
                        3.0f);
                    noise_floor_ready_ = true;
                    ESP_LOGI(TAG, "Mic noise floor ban dau: %.0f",
                             static_cast<double>(noise_floor_));
                }
                speech_active_ = false;
                speech_onset_blocks_ = 0;
                speech_hold_blocks_ = 0;
                agc_target_ = 1.0f;
                ng_open_ = false;
            } else {
                const float open_thr = std::max(
                    noise_floor_ * kSpeechOpenRatio, kSpeechAbsOpen);
                const float close_thr = std::max(
                    noise_floor_ * kSpeechCloseRatio, kSpeechAbsClose);
                if (s_stat_blocks < 1000000ul) ++s_stat_blocks;
                if (speech_rms_ > s_stat_sm_max) s_stat_sm_max = speech_rms_;
                if (rms > s_stat_rms_max) s_stat_rms_max = rms;
                if (speech_rms_ >= open_thr) ++s_stat_open;
                if (speech_rms_ >= close_thr) ++s_stat_close;
                if (!speech_active_) {
                    if (speech_rms_ >= open_thr) {
                        if (++speech_onset_blocks_ >= kSpeechOnsetBlocks) {
                            speech_active_ = true;
                            speech_hold_blocks_ = kSpeechHangoverBlocks;
                            speech_onset_blocks_ = 0;
                        }
                    } else {
                        speech_onset_blocks_ = 0;
                    }
                } else {
                    if (speech_rms_ >= close_thr) {
                        /* Hangover kieu "ro ri": block tren nguong dong
                         * cong them 2 (toi da 30), block duoi nguong tru 1.
                         * Giong noi lien tuc giu hold ~30; nhung burst nhieu
                         * thua thot chi cong vai block, khong reset ve 30
                         * mai mai (truoc day nhieu nen 20-25% block vuot
                         * nguong lam hangover khong bao gio het -> gate mo
                         * lien tuc va noise floor dong bang). */
                        speech_hold_blocks_ = std::min(
                            kSpeechHangoverBlocks,
                            speech_hold_blocks_ + 2);
                    } else if (--speech_hold_blocks_ <= 0) {
                        speech_active_ = false;
                    }
                }
                if (!speech_active_) {
                    noise_floor_ += (speech_rms_ - noise_floor_) *
                                    ((speech_rms_ < noise_floor_)
                                         ? kNoiseFloorDrop
                                         : kNoiseFloorRise);
                    if (noise_floor_ < 2.0f) noise_floor_ = 2.0f;
                }
                /* AGC: khi co tieng ro (sm >= nguong mo) cap nhat gain theo
                 * peak-hold; cac khe ngan duoi nguong (ke ca trong hangover)
                 * chi giam target tu tu (x0.9/block ~50 ms), khong tut ve 1x
                 * ngay (truoc day gay pumping x14 -> x1) va cung khong
                 * khuech dai tap am duoi am tiet len full-scale. Het speech
                 * thi tra ve 1x de khong khuech dai nhieu phong. */
                if (speech_active_) {
                    if (speech_rms_ >= open_thr) {
                        /* San peak theo nen phong: peak chi vua tren nguong
                         * mo (vd nen 15 peak 380) khong duoc coi la giong
                         * to -> gain bi chan lai, tranh khuech dai nen
                         * thanh 'tieng' roi vo/giat. */
                        const float floor_ref =
                            std::max(noise_floor_ * 22.0f, 900.0f);
                        const float target = kAgcTarget /
                            std::max(agc_peak_, floor_ref);
                        agc_target_ = std::clamp(target, kAgcMinGain,
                                                 kAgcMaxGain);
                    } else if (agc_target_ > 1.0f) {
                        agc_target_ = std::max(1.0f, agc_target_ * 0.97f);
                    }
                } else {
                    /* Het giong: nha gain cham de khong 'nhap' tieng cuoi. */
                    agc_target_ = std::max(1.0f, agc_target_ * 0.9f);
                }
                ng_open_ = speech_active_;
            }
        }
        /* AGC muot per-sample: ha gain ~0.8 ms, nang ~14 ms. */
        agc_gain_ += (agc_target_ - agc_gain_) *
                     ((agc_target_ < agc_gain_) ? 0.05f : 0.003f);
        const float y = lp2 * agc_gain_;
        /* Noise gate dieu khien boi speech detector (co hangover). */
        const float ng_target = ng_open_ ? 1.0f : kNgFloor;
        ng_gain_ += (ng_target - ng_gain_) *
                    (ng_target > ng_gain_ ? kNgGainAtk : kNgGainRel);
        /* Soft limiter muot (knee 22000, tiem can 32760, doc tuyen tai
         * knee): duoi knee giu nguyen nen tieng nho khong bi anh huong. */
        float v = y * ng_gain_;
        constexpr float kSoftKnee = 22000.0f;
        constexpr float kSoftLimit = 32760.0f;
        constexpr float kRange = kSoftLimit - kSoftKnee;
        if (v > kSoftKnee) {
            const float over = v - kSoftKnee;
            v = kSoftKnee + kRange * (over / (over + kRange));
        } else if (v < -kSoftKnee) {
            const float over = -v - kSoftKnee;
            v = -kSoftKnee - kRange * (over / (over + kRange));
        }
        const int16_t out = static_cast<int16_t>(v);
        {
            const float ao = std::fabs(v);
            if (ao > diag_out_peak) diag_out_peak = ao;
            diag_out_sq += v * v;
        }
        if (out == 32767 || out == -32768) {
            ++s_mic_clipped;
        }
        dest[i] = out;
    }
    StoreMicWaveform(dest, static_cast<size_t>(frames));
    /* Rate-limit ~5 s: in muc tin hieu de chot gain/gate/noise-floor. */
    static int64_t s_clip_log_us = 0;
    const int64_t now = esp_timer_get_time();
    if (now - s_clip_log_us >= 5LL * 1000 * 1000) {
        s_clip_log_us = now;
        const float inv = frames > 0 ? 1.0f / static_cast<float>(frames) : 0.0f;
        ESP_LOGI(TAG,
                 "Mic level: agc %.1f dB (x%.2f, dinh %0.f), "
                 "rms %.0f/sm %.0f/nen %.0f speech %d, in rms %.0f peak %.0f | "
                 "out rms %.0f peak %.0f | gate %s %.2f | clip %lu/5s | "
                 "blk %lu open %lu close %lu maxsm %.0f maxrms %.0f",
                 static_cast<double>(20.0f * std::log10(agc_gain_ > 0.001f
                                                         ? agc_gain_ : 0.001f)),
                 static_cast<double>(agc_gain_),
                 static_cast<double>(agc_peak_),
                 static_cast<double>(mic_last_rms_),
                 static_cast<double>(speech_rms_),
                 static_cast<double>(noise_floor_),
                 speech_active_ ? 1 : 0,
                 static_cast<double>(std::sqrt(diag_in_sq * inv)),
                 static_cast<double>(diag_in_peak),
                 static_cast<double>(std::sqrt(diag_out_sq * inv)),
                 static_cast<double>(diag_out_peak),
                 ng_open_ ? "mo" : "dong",
                 static_cast<double>(ng_gain_),
                 (unsigned long)(s_mic_clipped - s_mic_clipped_reported),
                 (unsigned long)s_stat_blocks,
                 (unsigned long)s_stat_open,
                 (unsigned long)s_stat_close,
                 static_cast<double>(s_stat_sm_max),
                 static_cast<double>(s_stat_rms_max));
        s_mic_clipped_reported = s_mic_clipped;
        s_stat_blocks = 0;
        s_stat_open = 0;
        s_stat_close = 0;
        s_stat_sm_max = 0.0f;
        s_stat_rms_max = 0.0f;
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
    /* Khong giu critical section quanh SendPcmPacket: SPI co the block. */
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
