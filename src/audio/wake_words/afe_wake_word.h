#ifndef AFE_WAKE_WORD_H
#define AFE_WAKE_WORD_H

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/event_groups.h>

#include <esp_afe_sr_models.h>
#include <esp_nsn_models.h>
#include <model_path.h>

#include <deque>
#include <string>
#include <vector>
#include <functional>
#include <mutex>
#include <condition_variable>

#include "audio_codec.h"
#include "wake_word.h"

class AfeWakeWord : public WakeWord {
public:
    AfeWakeWord();
    ~AfeWakeWord();

    bool Initialize(AudioCodec* codec, srmodel_list_t* models_list);
    void Feed(const std::vector<int16_t>& data);
    void OnWakeWordDetected(std::function<void(const std::string& wake_word)> callback);
    void Start();
    void Stop();
    size_t GetFeedSize();
    void EncodeWakeWordData();
    bool GetWakeWordOpus(std::vector<uint8_t>& opus);
    const std::string& GetLastDetectedWakeWord() const { return last_detected_wake_word_; }

private:
    srmodel_list_t *models_ = nullptr;
    const esp_afe_sr_iface_t* afe_iface_ = nullptr;
    esp_afe_sr_data_t* afe_data_ = nullptr;
    char* wakenet_model_ = NULL;
    std::vector<std::string> wake_words_;
    EventGroupHandle_t event_group_;
    std::function<void(const std::string& wake_word)> wake_word_detected_callback_;
    AudioCodec* codec_ = nullptr;
    std::string last_detected_wake_word_;

    TaskHandle_t wake_word_encode_task_ = nullptr;
    StaticTask_t* wake_word_encode_task_buffer_ = nullptr;
    StackType_t* wake_word_encode_task_stack_ = nullptr;
    std::deque<std::vector<int16_t>> wake_word_pcm_;
    std::deque<std::vector<uint8_t>> wake_word_opus_;
    std::mutex wake_word_mutex_;
    std::condition_variable wake_word_cv_;
    /* Lich su 2 s truoc khi detect (16 kHz) giu trong vong dem PSRAM: thay
     * deque<vector> (moi fetch 32 ms cap 1 khoi internal RAM, 62 khoi/2 s)
     * -> het churn heap va khong an internal SRAM. Chi snapshot sang deque
     * 1 lan luc DETECTED de EncodeWakeWordData() giu nguyen API cu. */
    int16_t* wake_history_ = nullptr;
    size_t wake_history_cap_ = 0;     /* so sample */
    size_t wake_history_head_ = 0;
    size_t wake_history_count_ = 0;
    /* Chan 2 lan encode chong nhau: moi lan detect lai tao task encode moi,
     * 2 task cung day vao wake_word_opus_ -> goi Opus cua lan truoc bi tron
     * vao lan sau, server nhan audio rac. */
    bool wake_encode_running_ = false;

    void StoreWakeWordData(const int16_t* data, size_t size);
    void PushWakeHistory(const int16_t* data, size_t samples);
    void SnapshotWakeHistory();
    void AudioDetectionTask();
};

#endif
