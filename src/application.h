#ifndef _APPLICATION_H_
#define _APPLICATION_H_

#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <freertos/task.h>
#include <esp_timer.h>

#include <string>
#include <mutex>
#include <deque>
#include <memory>

#include "protocol.h"
#include "ota.h"
#include "audio_service.h"
#include "device_state_event.h"
#include "esp32_music.h"
#include "esp32_radio.h"
class AudioStreamPlayer;

#include "display.h"

#define MAIN_EVENT_SCHEDULE (1 << 0)
#define MAIN_EVENT_SEND_AUDIO (1 << 1)
#define MAIN_EVENT_WAKE_WORD_DETECTED (1 << 2)
#define MAIN_EVENT_VAD_CHANGE (1 << 3)
#define MAIN_EVENT_ERROR (1 << 4)
#define MAIN_EVENT_CHECK_NEW_VERSION_DONE (1 << 5)
#define MAIN_EVENT_CLOCK_TICK (1 << 6)


enum AecMode {
    kAecOff,
    kAecOnDeviceSide,
    kAecOnServerSide,
};

class Application {
public:
    static Application& GetInstance() {
        static Application instance;
        return instance;
    }
    // 删除拷贝构造函数和赋值运算符
    Application(const Application&) = delete;
    Application& operator=(const Application&) = delete;

    void Start();
    void MainEventLoop();
    DeviceState GetDeviceState() const { return device_state_; }
    const char* GetDeviceStateString() const;
    bool IsVoiceDetected() const { return audio_service_.IsVoiceDetected(); }
    void Schedule(std::function<void()> callback);
    void SetDeviceState(DeviceState state);
    void Alert(const char* status, const char* message, const char* emotion = "", const std::string_view& sound = "");
    void DismissAlert();
    void AbortSpeaking(AbortReason reason);
    void ToggleChatState();
    void StartListening();
    void StopListening();
    void Reboot();
    void WakeWordInvoke(const std::string& wake_word);
    // Send a text turn independently of whether microphone input is enabled.
    bool SendTextQuery(const std::string& text);
    // Activation code currently waiting for the user (empty when not activating).
    std::string GetActivationCode() const { return activation_code_; }

    void SetMicEnabled(bool enable);
    void ToggleMicEnabled() { SetMicEnabled(!mic_enabled_); }
    bool IsMicEnabled() const { return mic_enabled_; }
    bool SetMicTestEnabled(bool enable);
    bool IsMicTestEnabled() const { return mic_test_enabled_; }
    bool IsAiServerReady() const { return ai_server_ready_; }
    bool UpgradeFirmware(Ota& ota, const std::string& url = "");
    bool CanEnterSleepMode();
    void SendMcpMessage(const std::string& payload);
    void SetAecMode(AecMode mode);
    AecMode GetAecMode() const { return aec_mode_; }
    // 新增：接收外部音频数据（如音乐播放）
    void AddAudioData(AudioStreamPacket&& packet);
    void PlaySound(const std::string_view& sound);
    AudioService& GetAudioService() { return audio_service_; }
	Esp32Music* GetMusic() { return music_; }
	Esp32Radio* GetRadio() { return radio_; }

    /* ================================================================== */
    /*  Media Player APIs                                                 */
    /* ================================================================== */

    /**
     * @brief Play online music by song name.
     * @param song_name   Song name to search for
     * @param artist_name Optional artist name filter
     * @return true if playback started
     */
    bool PlayMusic(const std::string& song_name, const std::string& artist_name = "");

    /**
     * @brief Play a radio station by name.
     * @param station_name Station name or key (e.g. "VOV1")
     * @return true if playback started
     */
    bool PlayRadio(const std::string& station_name);

    /**
     * @brief Play radio from custom URL.
     * @param url          Stream URL
     * @param station_name Optional display name
     * @return true if playback started
     */
    bool PlayRadioUrl(const std::string& url, const std::string& station_name = "");

    /**
     * @brief Stop all media playback (music, radio).
     */
    void StopAllMedia();

    /**
     * @brief Check if any media is currently playing.
     */
    bool IsMediaPlaying() const;

    /**
     * @brief Ensure device is in idle state before media playback.
     *
     * If the device is in Listening or Speaking state, toggles the chat
     * to transition back to Idle.  Blocks until the transition completes
     * (up to a configurable timeout).
     *
     * Must be called from outside the audio player — keeps media
     * components decoupled from Application state management.
     *
     * @return true if device is now in idle (or was already idle)
     */
    bool EnsureIdleForMedia();

    /**
     * @brief Setup callbacks for a given audio player.
     */
    void SetupAudioPlayerCallback(AudioStreamPlayer* player);

    /* ================================================================== */
    /*  Component Initializers                                            */
    /* ================================================================== */

    /** Initialize online music player and register MCP tools. */
    bool InitMusic();

    /** Initialize internet radio player and register MCP tools. */
    bool InitRadio();

private:
    Application();
    ~Application();

    std::mutex mutex_;
    std::deque<std::function<void()>> main_tasks_;
    std::unique_ptr<Protocol> protocol_;
    EventGroupHandle_t event_group_ = nullptr;
    esp_timer_handle_t clock_timer_handle_ = nullptr;
    volatile DeviceState device_state_ = kDeviceStateUnknown;
    ListeningMode listening_mode_ = kListeningModeAutoStop;
    AecMode aec_mode_ = kAecOff;
    bool text_query_pending_ = false;
    bool text_query_active_ = false;
    volatile bool mic_enabled_ = false;
    volatile bool mic_test_enabled_ = false;
    ListeningMode SelectListeningMode() const;
    std::string last_error_message_;
    AudioService audio_service_;
    Esp32Music* music_ = nullptr;
    Esp32Radio* radio_ = nullptr;

    bool has_server_time_ = false;
    bool aborted_ = false;
    /* AI server bootstrap (OTA + protocol) da chay thanh cong 1 lan.
     * false = WiFi tung roi truoc khi xong -> se chay lai o phien online
     * tiep theo. */
    volatile bool ai_server_ready_ = false;
    int clock_ticks_ = 0;
    /* Activation code currently shown on screen; printed on the UART console
     * too so the device can be bound without looking at the LCD. */
    std::string activation_code_;
    TaskHandle_t check_new_version_task_handle_ = nullptr;
    TaskHandle_t main_event_loop_task_handle_ = nullptr;

    /* ------------------------------------------------------------------
     * Tag dieu khien phat noi dung do AI server gui kem text TTS.
     *
     * Server (api.tenclass.net) khong goi MCP tool cho nhac/tin tuc ma
     * chen tag vao chinh text cua cau tra loi, vd:
     *     "... [STREAM:NEWS:VOV1]"
     *     "... [STREAM:MUSIC:Nhac Viet Nam bat ky]"
     * Firmware V0.2 khong hieu tag nay nen AI van bao "dang ket noi may
     * chu Viet Nam..." ma khong co tieng nao.
     *
     * stream_tag_pending_ : phan tag con dang do (server co the tach tag
     *                       qua 2 cau TTS: "[STREAM:NEWS:" roi "VOV1]").
     * pending_stream_command_ : lenh da du, cho TTS doc xong moi phat
     *                       (phat ngay se cat ngang cau noi).
     * ------------------------------------------------------------------ */
    std::string stream_tag_pending_;
    std::string pending_stream_command_;

    /** Cat tag [STREAM:...] khoi text hien thi, gom tag bi tach qua nhieu
     *  cau va day lenh vao pending_stream_command_. Tra ve text de hien. */
    std::string HandleStreamTags(const std::string& text);
    /** Xep lenh "NEWS:<id>" / "MUSIC:<ten bai>" / "STOP" de phat sau TTS. */
    void QueueStreamCommand(const std::string& command);
    /** Thuc thi lenh (goi tren main task, chi khi TTS da doc xong). */
    void DispatchStreamCommand(const std::string& command);

    /**
     * @brief Identifies which media component to exclude from stopping.
     * Used by StopOtherMedia() to skip the component about to play.
     */
    enum class MediaComponent : uint8_t {
        kNone     = 0,   ///< Stop all media (no exclusion)
        kMusic    = 1,   ///< Keep music, stop everything else
        kRadio    = 2,   ///< Keep radio, stop everything else
    };

    /**
     * @brief Stop all active media playback except the specified component.
     *
     * Centralized media teardown: conditionally stops music and radio.
     * Each component is stopped only when currently
     * active. Call with kNone (default) to stop everything.
     *
     * @param except  Component to skip (default: kNone = stop all)
     */
    void StopOtherMedia(MediaComponent except = MediaComponent::kNone);

    /* Music (finite/seekable) duoc PAUSE khi bat dau mot luot thoai va
     * RESUME khi ve idle, thay vi bi huy giua bai. Radio truc tiep van
     * dung StopOtherMedia(): resume mot stream live sau hang chuc giay se
     * phat lai audio cu, khong phai "truc tiep" nua. */
    void PauseMusicForVoice();
    void ResumeMusicAfterVoice();
    void StopMicTest();
    bool music_paused_for_voice_ = false;

    void OnWakeWordDetected();
    void CheckNewVersion(Ota& ota);
    void CheckAssetsVersion();
    /* Task rieng: cho STA co IP roi moi bootstrap AI server (assets/OTA/
     * protocol). Chua co WiFi -> device van idle, dung phan local. */
    void AiServerConnectTask();
    void StartAiServer();
    void ShowActivationCode(const std::string& code, const std::string& message);
    void SetListeningMode(ListeningMode mode);
};


class TaskPriorityReset {
public:
    TaskPriorityReset(BaseType_t priority) {
        original_priority_ = uxTaskPriorityGet(NULL);
        vTaskPrioritySet(NULL, priority);
    }
    ~TaskPriorityReset() {
        vTaskPrioritySet(NULL, original_priority_);
    }

private:
    BaseType_t original_priority_;
};

#endif // _APPLICATION_H_
