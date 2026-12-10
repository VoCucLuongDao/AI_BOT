#include "afe_wake_word.h"
#include "audio_service.h"

#include <esp_log.h>
#include <esp_timer.h>
#include <esp_heap_caps.h>
#include <algorithm>
#include <cmath>
#include <sstream>

#define DETECTION_RUNNING_EVENT 1

#define TAG "AfeWakeWord"

/* Nguong detect cua wakenet (0.4 .. 0.9999). Model wn9_sophia_tts tu khai
 * bao 0.647 (90%) / 0.649 (95%) trong _MODEL_INFO_. Ha xuong 0.55 de tang
 * recall khi noi khong that giong TTS; dat 0 = giu nguong goc cua model.
 * AFE chi ho tro override cho wakenet index 1..2 (chi dung 1 model o day). */
#ifndef WAKE_WORD_DETECT_THRESHOLD
#define WAKE_WORD_DETECT_THRESHOLD 0.55f
#endif

/* Chu ky log chan doan mic -> AFE (us). 0 = tat. Bat lai de debug wake word. */
#ifndef WAKE_WORD_DIAG_INTERVAL_US
#define WAKE_WORD_DIAG_INTERVAL_US (5LL * 1000 * 1000)
#endif

/* AFE luon xuat 16 kHz mono; giu 2 s lich su de gui kem khi detect. */
static constexpr int kWakeHistoryRate = 16000;
static constexpr int kWakeHistorySeconds = 2;

AfeWakeWord::AfeWakeWord()
    : afe_data_(nullptr),
      wake_word_pcm_(),
      wake_word_opus_() {

    event_group_ = xEventGroupCreate();
}

AfeWakeWord::~AfeWakeWord() {
    if (afe_data_ != nullptr) {
        afe_iface_->destroy(afe_data_);
    }

    if (wake_word_encode_task_stack_ != nullptr) {
        heap_caps_free(wake_word_encode_task_stack_);
    }

    if (wake_word_encode_task_buffer_ != nullptr) {
        heap_caps_free(wake_word_encode_task_buffer_);
    }

    if (wake_history_ != nullptr) {
        heap_caps_free(wake_history_);
    }

    if (models_ != nullptr) {
        esp_srmodel_deinit(models_);
    }

    vEventGroupDelete(event_group_);
}

bool AfeWakeWord::Initialize(AudioCodec* codec, srmodel_list_t* models_list) {
    codec_ = codec;
    int ref_num = codec_->input_reference() ? 1 : 0;

    if (models_list == nullptr) {
        models_ = esp_srmodel_init("model");
    } else {
        models_ = models_list;
    }

    if (models_ == nullptr || models_->num == -1) {
        ESP_LOGE(TAG, "Failed to initialize wakenet model");
        return false;
    }
    for (int i = 0; i < models_->num; i++) {
        ESP_LOGI(TAG, "Model %d: %s", i, models_->model_name[i]);
        if (strstr(models_->model_name[i], ESP_WN_PREFIX) != NULL) {
            wakenet_model_ = models_->model_name[i];
            auto words = esp_srmodel_get_wake_words(models_, wakenet_model_);
            // split by ";" to get all wake words
            std::stringstream ss(words);
            std::string word;
            while (std::getline(ss, word, ';')) {
                wake_words_.push_back(word);
                ESP_LOGI(TAG, "Wake word can noi: '%s'", word.c_str());
            }
        }
    }

    std::string input_format;
    for (int i = 0; i < codec_->input_channels() - ref_num; i++) {
        input_format.push_back('M');
    }
    for (int i = 0; i < ref_num; i++) {
        input_format.push_back('R');
    }
    afe_config_t* afe_config = afe_config_init(input_format.c_str(), models_, AFE_TYPE_SR, AFE_MODE_HIGH_PERF);
    /* Chan doan: in cau hinh AFE thuc te de biet vi sao wake word khong an
     * (model sai, NS/VAD/AGC tat, hay linear gain qua nho). */
    ESP_LOGI(TAG,
             "AFE: input='%s' model='%s' wakenet=%d ns=%d vad=%d agc=%d(mode %d, +%d dB, target -%d dBFS) linear_gain=%.2f",
             input_format.c_str(),
             afe_config->wakenet_model_name != nullptr ? afe_config->wakenet_model_name : "(null)",
             (int)afe_config->wakenet_init, (int)afe_config->ns_init,
             (int)afe_config->vad_init, (int)afe_config->agc_init,
             (int)afe_config->agc_mode, afe_config->agc_compression_gain_db,
             afe_config->agc_target_level_dbfs, (double)afe_config->afe_linear_gain);
    afe_config->aec_init = codec_->input_reference();
    afe_config->aec_mode = AEC_MODE_SR_HIGH_PERF;
    afe_config->afe_perferred_core = 1;
    afe_config->afe_perferred_priority = 1;
    afe_config->memory_alloc_mode = AFE_MEMORY_ALLOC_MORE_PSRAM;
    
    afe_iface_ = esp_afe_handle_from_config(afe_config);
    afe_data_ = afe_iface_->create_from_config(afe_config);

    /* Neu het RAM (internal + PSRAM) create_from_config tra NULL; moi lan
     * feed/fetch sau do se dereference NULL -> reboot kho hieu. Bao ro va tat
     * wake word thay vi chet ca thiet bi. */
    if (afe_data_ == nullptr) {
        ESP_LOGE(TAG, "AFE create_from_config tra NULL (het RAM?) - tat wake word: "
                      "int free=%u largest=%u, psram free=%u",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
        return false;
    }

    /* Ghi de nguong detect de biet wakenet co bao gio DETECTED khong.
     * set_wakenet_threshold tra 1 = OK, -1 = model khong ho tro. */
    if (WAKE_WORD_DETECT_THRESHOLD > 0.0f && afe_iface_->set_wakenet_threshold != nullptr) {
        int rc = afe_iface_->set_wakenet_threshold(afe_data_, 1, WAKE_WORD_DETECT_THRESHOLD);
        ESP_LOGI(TAG, "Wakenet threshold -> %.3f (rc=%d, 1=OK/-1=unsupported)",
                 (double)WAKE_WORD_DETECT_THRESHOLD, rc);
    } else {
        ESP_LOGI(TAG, "Wakenet threshold: giu mac dinh cua model");
    }

    xTaskCreate([](void* arg) {
        auto this_ = (AfeWakeWord*)arg;
        this_->AudioDetectionTask();
        vTaskDelete(NULL);
    }, "audio_detection", 1024 * 3, this, 3, nullptr);

    return true;
}

void AfeWakeWord::OnWakeWordDetected(std::function<void(const std::string& wake_word)> callback) {
    wake_word_detected_callback_ = callback;
}

void AfeWakeWord::Start() {
    xEventGroupSetBits(event_group_, DETECTION_RUNNING_EVENT);
}

void AfeWakeWord::Stop() {
    /* Chi reset buffer khi THUC SU dang chay: sau moi lan detect, Stop() duoc
     * goi 2 lan (1 trong AudioDetectionTask, 1 tu EnableWakeWordDetection)
     * -> reset_buffer lan 2 chay chen vao luc task detect dang block trong
     * fetch_with_delay. Giu 1 lan reset cho an toan. */
    EventBits_t was = xEventGroupClearBits(event_group_, DETECTION_RUNNING_EVENT);
    if ((was & DETECTION_RUNNING_EVENT) && afe_data_ != nullptr) {
        afe_iface_->reset_buffer(afe_data_);
    }
}

void AfeWakeWord::Feed(const std::vector<int16_t>& data) {
    if (afe_data_ == nullptr) {
        return;
    }

    /* Gate: chi feed khi detection THUC SU dang chay. Sau khi detect,
     * AudioDetectionTask goi Stop() (xoa co) nhung AudioInputTask van goi
     * Feed() (audio_service.cc chi kiem tra AS_EVENT_WAKE_WORD_RUNNING cua
     * no, duoc xoa tre hon ~1 vong lap) -> vai feed 32 ms bi day vao AFE da
     * reset_buffer -> buffer lech khung, feed/fetch mat nhip. */
    if ((xEventGroupGetBits(event_group_) & DETECTION_RUNNING_EVENT) == 0) {
        return;
    }

    /* Chan doan 1: so sample moi lan feed PHAI bang get_feed_chunksize().
     * ReadAudioData() resample 24 kHz -> 16 kHz nen neu resampler tra ve
     * 511/513 thay vi 512 thi AFE doc le khung -> khong bao gio detect.
     * Chi log khi sai (rate-limit 5 s) de khong spam. */
    if (WAKE_WORD_DIAG_INTERVAL_US > 0) {
        static int64_t s_size_log_us = 0;
        const int expect = afe_iface_->get_feed_chunksize(afe_data_);
        if (expect > 0 && (int)data.size() != expect) {
            const int64_t now = esp_timer_get_time();
            if (now - s_size_log_us >= WAKE_WORD_DIAG_INTERVAL_US) {
                s_size_log_us = now;
                ESP_LOGW(TAG, "AFE feed size mismatch: got %u, expect %d",
                         (unsigned)data.size(), expect);
            }
        }

        /* Chan doan 2: muc am luong mic thuc te di vao AFE.
         * rms ~ 0  -> khong co tin hieu (I2S/mic/kenh sai).
         * rms > 300 -> co tieng noi; neu van khong detect thi loi o
         * model/nguong chu khong phai gain. */
        static int64_t s_log_us = 0;
        static uint32_t s_calls = 0;
        static uint64_t s_samples = 0;
        static double s_sum_sq = 0.0;
        static int32_t s_peak = 0;
        int32_t peak = 0;
        double sum_sq = 0.0;
        for (int16_t v : data) {
            const int32_t a = (v < 0) ? -(int32_t)v : (int32_t)v;
            if (a > peak) peak = a;
            sum_sq += (double)v * (double)v;
        }
        if (peak > s_peak) s_peak = peak;
        s_sum_sq += sum_sq;
        s_samples += data.size();
        s_calls++;
        const int64_t now = esp_timer_get_time();
        if (s_log_us == 0) s_log_us = now;
        if (now - s_log_us >= WAKE_WORD_DIAG_INTERVAL_US) {
            const double rms = s_samples ? std::sqrt(s_sum_sq / (double)s_samples) : 0.0;
            const double secs = (double)(now - s_log_us) / 1000000.0;
            /* feeds/s la chi so quyet dinh: 48 kHz stereo I2S phai cho
             * ~31 feed/s (512 mau @16 kHz). Tut ~24 = mat mau (Read I2S
             * block sai do dai) -> wakenet gan nhu khong khop. */
            ESP_LOGI(TAG, "AFE in: %lu frames / %.2f s (%.1f feeds/s) size=%u rms=%.0f peak=%ld",
                     (unsigned long)s_calls, secs,
                     secs > 0.0 ? (double)s_calls / secs : 0.0,
                     (unsigned)data.size(), rms, (long)s_peak);
            s_log_us = now;
            s_calls = 0;
            s_samples = 0;
            s_sum_sq = 0.0;
            s_peak = 0;
        }
    }

    afe_iface_->feed(afe_data_, data.data());
}

size_t AfeWakeWord::GetFeedSize() {
    if (afe_data_ == nullptr) {
        return 0;
    }
    return afe_iface_->get_feed_chunksize(afe_data_);
}

void AfeWakeWord::AudioDetectionTask() {
    auto fetch_size = afe_iface_->get_fetch_chunksize(afe_data_);
    auto feed_size = afe_iface_->get_feed_chunksize(afe_data_);
    ESP_LOGI(TAG, "Audio detection task started, feed size: %d fetch size: %d",
        feed_size, fetch_size);

    /* Vong dem lich su am thanh cho server (2 s @16 kHz = 64 KB): dat o
     * PSRAM vi internal RAM chi con ~80 KB free, khong the giu 64 KB khoi
     * lien tuc. Cap o day (khong phai Initialize) de chac chan AFE da san
     * sang va log nam sau "Audio detection task started". */
    if (wake_history_ == nullptr) {
        const size_t want = static_cast<size_t>(kWakeHistoryRate) * kWakeHistorySeconds;
        wake_history_ = static_cast<int16_t*>(
            heap_caps_malloc(want * sizeof(int16_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
        if (wake_history_ != nullptr) {
            wake_history_cap_ = want;
            wake_history_head_ = 0;
            wake_history_count_ = 0;
            ESP_LOGI(TAG, "Wake word history ring: %u sample (%.1f s) o PSRAM",
                     (unsigned)wake_history_cap_,
                     (double)wake_history_cap_ / kWakeHistoryRate);
        } else {
            ESP_LOGW(TAG, "Khong cap duoc PSRAM cho wake word history; dung deque (~2 s internal RAM)");
        }
    }

    int64_t diag_log_us = 0;
    int diag_fetches = 0;
    float diag_volume = -120.0f;
    int diag_vad = 0;

    while (true) {
        xEventGroupWaitBits(event_group_, DETECTION_RUNNING_EVENT, pdFALSE, pdTRUE, portMAX_DELAY);

        auto res = afe_iface_->fetch_with_delay(afe_data_, portMAX_DELAY);
        if (res == nullptr || res->ret_value == ESP_FAIL) {
            continue;
        }

        /* Chan doan 3: data_volume = muc am luong (dB) TRUOC AGC tren cua so
         * receptive field cua wakenet (~1.5 s). Day la tin hieu quyet dinh:
         * noi "Sophia" ma volume chi -60 dB thi wakenet khong the detect. */
        if (WAKE_WORD_DIAG_INTERVAL_US > 0) {
            diag_fetches++;
            diag_volume = res->data_volume;
            diag_vad = (int)res->vad_state;
            const int64_t now = esp_timer_get_time();
            if (diag_log_us == 0) diag_log_us = now;
            if (now - diag_log_us >= WAKE_WORD_DIAG_INTERVAL_US) {
                ESP_LOGI(TAG,
                         "AFE fetch: %d frames/%llus volume=%.1f dB vad=%d wake=%d ringfree=%.2f",
                         diag_fetches, (unsigned long long)((now - diag_log_us) / 1000),
                         (double)diag_volume, diag_vad, (int)res->wakeup_state,
                         (double)res->ringbuff_free_pct);
                diag_log_us = now;
                diag_fetches = 0;
            }
        }

        /* Log moi trang thai khac NO_DETECT (ke ca CHANNEL_VERIFIED = -1):
         * wakenet "suyt trung" cung la thong tin quy de biet model co nghe
         * thay tu khoa hay khong. */
        if (res->wakeup_state != WAKENET_NO_DETECT) {
            ESP_LOGI(TAG, "AFE wake state=%d model_index=%d volume=%.1f dB vad=%d",
                     (int)res->wakeup_state, res->wakenet_model_index,
                     (double)res->data_volume, (int)res->vad_state);
        }

        // Store the wake word data for voice recognition, like who is speaking
        StoreWakeWordData(res->data, res->data_size / sizeof(int16_t));

        if (res->wakeup_state == WAKENET_DETECTED) {
            Stop();
            last_detected_wake_word_ = wake_words_[res->wakenet_model_index - 1];
            /* Lich su vong dem -> deque cho EncodeWakeWordData(). Lam truoc
             * callback vi callback trigger encode ngay. */
            SnapshotWakeHistory();

            if (wake_word_detected_callback_) {
                wake_word_detected_callback_(last_detected_wake_word_);
            }
        }
    }
}

void AfeWakeWord::PushWakeHistory(const int16_t* data, size_t samples) {
    if (wake_history_ == nullptr || data == nullptr || samples == 0 ||
        wake_history_cap_ == 0) {
        return;
    }
    for (size_t i = 0; i < samples; ++i) {
        wake_history_[wake_history_head_] = data[i];
        wake_history_head_ = (wake_history_head_ + 1) % wake_history_cap_;
        if (wake_history_count_ < wake_history_cap_) {
            ++wake_history_count_;
        }
    }
}

void AfeWakeWord::SnapshotWakeHistory() {
    if (wake_history_ == nullptr || wake_history_count_ == 0) {
        return;   /* fallback deque da duoc StoreWakeWordData() do san */
    }
    if (wake_encode_running_) {
        /* Task encode cua lan detect TRUOC dang doc wake_word_pcm_:
         * khong duoc clear/ghi de (va lan detect nay cung bi
         * EncodeWakeWordData() bo qua). */
        return;
    }
    wake_word_pcm_.clear();
    const size_t chunk = 512;   /* cung kich thuoc fetch de Opus framing deu */
    const size_t start = (wake_history_head_ + wake_history_cap_ - wake_history_count_) %
                         wake_history_cap_;
    for (size_t off = 0; off < wake_history_count_; off += chunk) {
        const size_t n = std::min(chunk, wake_history_count_ - off);
        std::vector<int16_t> frame(n);
        for (size_t i = 0; i < n; ++i) {
            frame[i] = wake_history_[(start + off + i) % wake_history_cap_];
        }
        wake_word_pcm_.emplace_back(std::move(frame));
    }
}

void AfeWakeWord::StoreWakeWordData(const int16_t* data, size_t samples) {
    if (data == nullptr || samples == 0) {
        return;
    }
    if (wake_history_ != nullptr) {
        /* Duong chinh: chi ghi vao vong PSRAM, khong cap phat gi. */
        PushWakeHistory(data, samples);
        return;
    }
    /* Fallback khi khong co PSRAM: giu nguyen cach cu (deque ~2 s). */
    wake_word_pcm_.emplace_back(std::vector<int16_t>(data, data + samples));
    // keep about 2 seconds of data, detect duration is 30ms (sample_rate == 16000, chunksize == 512)
    while (wake_word_pcm_.size() > 2000 / 30) {
        wake_word_pcm_.pop_front();
    }
}

void AfeWakeWord::EncodeWakeWordData() {
    if (wake_encode_running_) {
        /* Lan detect truoc chua encode xong: bo qua nhung VAN phai day
         * sentinel rong, neu khong PopWakeWordPacket() (vong while o
         * Application::OnWakeWordDetected) se block vo han. */
        ESP_LOGW(TAG, "Encode wake word dang chay; bo qua lan detect nay");
        std::lock_guard<std::mutex> lock(wake_word_mutex_);
        wake_word_opus_.push_back(std::vector<uint8_t>());
        wake_word_cv_.notify_all();
        return;
    }
    wake_encode_running_ = true;

    const size_t stack_size = 4096 * 7;
    wake_word_opus_.clear();
    if (wake_word_encode_task_stack_ == nullptr) {
        wake_word_encode_task_stack_ = (StackType_t*)heap_caps_malloc(stack_size, MALLOC_CAP_SPIRAM);
        assert(wake_word_encode_task_stack_ != nullptr);
    }
    if (wake_word_encode_task_buffer_ == nullptr) {
        wake_word_encode_task_buffer_ = (StaticTask_t*)heap_caps_malloc(sizeof(StaticTask_t), MALLOC_CAP_INTERNAL);
        assert(wake_word_encode_task_buffer_ != nullptr);
    }

    wake_word_encode_task_ = xTaskCreateStatic([](void* arg) {
        auto this_ = (AfeWakeWord*)arg;
        {
            auto start_time = esp_timer_get_time();
            auto encoder = std::make_unique<OpusEncoderWrapper>(16000, 1, OPUS_FRAME_DURATION_MS);
            encoder->SetComplexity(0); // 0 is the fastest

            int packets = 0;
            for (auto& pcm: this_->wake_word_pcm_) {
                encoder->Encode(std::move(pcm), [this_](std::vector<uint8_t>&& opus) {
                    std::lock_guard<std::mutex> lock(this_->wake_word_mutex_);
                    this_->wake_word_opus_.emplace_back(std::move(opus));
                    this_->wake_word_cv_.notify_all();
                });
                packets++;
            }
            this_->wake_word_pcm_.clear();

            auto end_time = esp_timer_get_time();
            ESP_LOGI(TAG, "Encode wake word opus %d packets in %ld ms", packets, (long)((end_time - start_time) / 1000));

            this_->wake_encode_running_ = false;
            std::lock_guard<std::mutex> lock(this_->wake_word_mutex_);
            this_->wake_word_opus_.push_back(std::vector<uint8_t>());
            this_->wake_word_cv_.notify_all();
        }
        vTaskDelete(NULL);
    }, "encode_wake_word", stack_size, this, 2, wake_word_encode_task_stack_, wake_word_encode_task_buffer_);

    if (wake_word_encode_task_ == nullptr) {
        /* Khong tao duoc task: mo khoa + tra sentinel de khong treo caller. */
        ESP_LOGE(TAG, "Khong tao duoc task encode wake word");
        wake_encode_running_ = false;
        std::lock_guard<std::mutex> lock(wake_word_mutex_);
        wake_word_opus_.push_back(std::vector<uint8_t>());
        wake_word_cv_.notify_all();
    }
}

bool AfeWakeWord::GetWakeWordOpus(std::vector<uint8_t>& opus) {
    std::unique_lock<std::mutex> lock(wake_word_mutex_);
    wake_word_cv_.wait(lock, [this]() {
        return !wake_word_opus_.empty();
    });
    opus.swap(wake_word_opus_.front());
    wake_word_opus_.pop_front();
    return !opus.empty();
}
