#include "application.h"
#include "board.h"
#include "display.h"
#include "system_info.h"
#include "audio_codec.h"
#include "audio/s3_pcm_streamer.h"
#include "mqtt_protocol.h"
#include "websocket_protocol.h"
#include "assets/lang_config.h"
#include "mcp_server.h"
#include "assets.h"
#include "settings.h"
#include "ota_server.h"
#include "wifi_station.h"
#include "wifi_utils.h"
#include "features/mcp_server_features.h"
#include "features/music/audio_stream_player.h"
#include "features/music/free_music.h"
#include "web/web_console.h"
#include "web/web_server.h"
#include <cmath>
#include <cstring>
#include <esp_log.h>
#include <cJSON.h>
#include <driver/gpio.h>
#include <arpa/inet.h>
#define TAG "Application"


static const char* const STATE_STRINGS[] = {
    "unknown",
    "starting",
    "configuring",
    "idle",
    "connecting",
    "listening",
    "speaking",
    "upgrading",
    "activating",
    "audio_testing",
    "fatal_error",
    "invalid_state"
};

Application::Application() {
    event_group_ = xEventGroupCreate();

#if CONFIG_USE_DEVICE_AEC && CONFIG_USE_SERVER_AEC
#error "CONFIG_USE_DEVICE_AEC and CONFIG_USE_SERVER_AEC cannot be enabled at the same time"
#elif CONFIG_USE_DEVICE_AEC
    aec_mode_ = kAecOnDeviceSide;
#elif CONFIG_USE_SERVER_AEC
    aec_mode_ = kAecOnServerSide;
#else
    aec_mode_ = kAecOff;
#endif

    esp_timer_create_args_t clock_timer_args = {
        .callback = [](void* arg) {
            Application* app = (Application*)arg;
            xEventGroupSetBits(app->event_group_, MAIN_EVENT_CLOCK_TICK);
        },
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "clock_timer",
        .skip_unhandled_events = true
    };
    esp_timer_create(&clock_timer_args, &clock_timer_handle_);
}

Application::~Application() {
    if (clock_timer_handle_ != nullptr) {
        esp_timer_stop(clock_timer_handle_);
        esp_timer_delete(clock_timer_handle_);
    }
    vEventGroupDelete(event_group_);
}

void Application::CheckAssetsVersion() {
    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();
    auto& assets = Assets::GetInstance();

    if (!assets.partition_valid()) {
        ESP_LOGW(TAG, "Assets partition is disabled for board %s", BOARD_NAME);
        return;
    }
    
    Settings settings("assets", true);
    // Check if there is a new assets need to be downloaded
    std::string download_url = settings.GetString("download_url");

    if (!download_url.empty()) {
        settings.EraseKey("download_url");

        char message[256];
        snprintf(message, sizeof(message), Lang::Strings::FOUND_NEW_ASSETS, download_url.c_str());
        Alert(Lang::Strings::LOADING_ASSETS, message, "cloud_arrow_down", Lang::Sounds::OGG_UPGRADE);
        
        // Wait for the audio service to be idle for 3 seconds
        vTaskDelay(pdMS_TO_TICKS(3000));
        SetDeviceState(kDeviceStateUpgrading);
        board.SetPowerSaveMode(false);
        display->SetChatMessage("system", Lang::Strings::PLEASE_WAIT);

        bool success = assets.Download(download_url, [display](int progress, size_t speed) -> void {
            std::thread([display, progress, speed]() {
                char buffer[32];
                snprintf(buffer, sizeof(buffer), "%d%% %uKB/s", progress, speed / 1024);
                display->SetChatMessage("system", buffer);
            }).detach();
        });

        board.SetPowerSaveMode(true);
        vTaskDelay(pdMS_TO_TICKS(1000));

        if (!success) {
            Alert(Lang::Strings::ERROR, Lang::Strings::DOWNLOAD_ASSETS_FAILED, "circle_xmark", Lang::Sounds::OGG_EXCLAMATION);
            vTaskDelay(pdMS_TO_TICKS(2000));
            return;
        }
    }

    // Apply assets
    assets.Apply();
    display->SetChatMessage("system", "");
    display->SetEmotion("microchip_ai");
}

void Application::CheckNewVersion(Ota& ota) {
    const int MAX_RETRY = 10;
    int retry_count = 0;
    int retry_delay = 10; // Initial retry delay is 10 seconds

    auto& board = Board::GetInstance();
    auto& wifi_station = WifiStation::GetInstance();

    /* Chi check version khi STA da co IP. Khong co WiFi thi DNS fail lien
     * tuc va spam log; cho toi da ~2 phut (du cho user cau hinh WiFi qua
     * console cm01), qua han thi bo qua - device van vao idle va dung
     * binh thuong phan local (BT/WROOM, UART). */
    for (int i = 0; i < 120 && !wifi_station.IsConnected(); ++i) {
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
    if (!wifi_station.IsConnected()) {
        ESP_LOGW(TAG, "WiFi STA not connected, skip version check");
        xEventGroupSetBits(event_group_, MAIN_EVENT_CHECK_NEW_VERSION_DONE);
        return;
    }

    while (true) {
        /* Rot ket noi giua chung: doi reconnect (toi da ~60s) thay vi
         * dem retry DNS fail. */
        if (!wifi_station.IsConnected()) {
            ESP_LOGW(TAG, "WiFi disconnected during version check, waiting for reconnect...");
            bool back = false;
            for (int i = 0; i < 60 && !back; ++i) {
                vTaskDelay(pdMS_TO_TICKS(1000));
                back = wifi_station.IsConnected();
            }
            if (!back) {
                ESP_LOGW(TAG, "WiFi still down, skip version check");
                xEventGroupSetBits(event_group_, MAIN_EVENT_CHECK_NEW_VERSION_DONE);
                return;
            }
            continue;
        }

        SetDeviceState(kDeviceStateActivating);
        auto display = board.GetDisplay();
        display->SetStatus(Lang::Strings::CHECKING_NEW_VERSION);

        std::string url = CONFIG_OTA_URL;
        if (!ota.CheckVersion(url)) {
            retry_count++;
            if (retry_count >= MAX_RETRY) {
                ESP_LOGE(TAG, "Too many retries, exit version check");
                return;
            }

            char buffer[256];
            snprintf(buffer, sizeof(buffer), Lang::Strings::CHECK_NEW_VERSION_FAILED, retry_delay, ota.GetCheckVersionUrl().c_str());
            Alert(Lang::Strings::ERROR, buffer, "cloud_slash", Lang::Sounds::OGG_EXCLAMATION);

            ESP_LOGW(TAG, "Check new version failed, retry in %d seconds (%d/%d)", retry_delay, retry_count, MAX_RETRY);
            for (int i = 0; i < retry_delay; i++) {
                vTaskDelay(pdMS_TO_TICKS(1000));
                if (device_state_ == kDeviceStateIdle) {
                    break;
                }
            }
            retry_delay *= 2; // The delay time doubles after each retry.
            continue;
        }
        
        ota.CheckVersion(std::string() = "");

        retry_count = 0;
        retry_delay = 10; // Reset retry delay time

        if (ota.HasNewVersion()) {
            if (UpgradeFirmware(ota)) {
                return; // This line will never be reached after reboot
            }
            // If upgrade failed, continue to normal operation (don't break, just fall through)
        }

        // No new version, mark the current version as valid
        ota.MarkCurrentVersionValid();
        if (!ota.HasActivationCode() && !ota.HasActivationChallenge()) {
            xEventGroupSetBits(event_group_, MAIN_EVENT_CHECK_NEW_VERSION_DONE);
            // Exit the loop if done checking new version
            break;
        }

        display->SetStatus(Lang::Strings::ACTIVATION);
        // Activation code is shown to the user and waiting for the user to input
        if (ota.HasActivationCode()) {
            ShowActivationCode(ota.GetActivationCode(), ota.GetActivationMessage());
        }

        // This will block the loop until the activation is done or timeout
        for (int i = 0; i < 10; ++i) {
            ESP_LOGI(TAG, "Activating... %d/%d", i + 1, 10);
            esp_err_t err = ota.Activate();
            if (err == ESP_OK) {
                xEventGroupSetBits(event_group_, MAIN_EVENT_CHECK_NEW_VERSION_DONE);
                break;
            } else if (err == ESP_ERR_TIMEOUT) {
                vTaskDelay(pdMS_TO_TICKS(3000));
            } else {
                vTaskDelay(pdMS_TO_TICKS(10000));
            }
            if (device_state_ == kDeviceStateIdle) {
                break;
            }
        }
    }
}

void Application::ShowActivationCode(const std::string& code, const std::string& message) {
    struct digit_sound {
        char digit;
        const std::string_view& sound;
    };
    static const std::array<digit_sound, 10> digit_sounds{{
        digit_sound{'0', Lang::Sounds::OGG_0},
        digit_sound{'1', Lang::Sounds::OGG_1}, 
        digit_sound{'2', Lang::Sounds::OGG_2},
        digit_sound{'3', Lang::Sounds::OGG_3},
        digit_sound{'4', Lang::Sounds::OGG_4},
        digit_sound{'5', Lang::Sounds::OGG_5},
        digit_sound{'6', Lang::Sounds::OGG_6},
        digit_sound{'7', Lang::Sounds::OGG_7},
        digit_sound{'8', Lang::Sounds::OGG_8},
        digit_sound{'9', Lang::Sounds::OGG_9}
    }};

    // This sentence uses 9KB of SRAM, so we need to wait for it to finish
    Alert(Lang::Strings::ACTIVATION, message.c_str(), "link", Lang::Sounds::OGG_ACTIVATION);

    activation_code_ = code;
    web_console::Notify("================================");
    web_console::Notify("Ma kich hoat: " + code);
    if (!message.empty()) {
        web_console::Notify(message);
    }
    web_console::Notify("Nhap ma nay trong muc them thiet bi tren xiaozhi.me (hoac console cua server).");
    web_console::Notify("o day cho den khi kich hoat xong, khi do text chat moi chay duoc.");
    web_console::Notify("================================");

    for (const auto& digit : code) {
        auto it = std::find_if(digit_sounds.begin(), digit_sounds.end(),
            [digit](const digit_sound& ds) { return ds.digit == digit; });
        if (it != digit_sounds.end()) {
            audio_service_.PlaySound(it->sound);
        }
    }
}

void Application::Alert(const char* status, const char* message, const char* emotion, const std::string_view& sound) {
    ESP_LOGW(TAG, "Alert [%s] %s: %s", emotion, status, message);
    auto display = Board::GetInstance().GetDisplay();
    display->SetStatus(status);
    display->SetEmotion(emotion);
    display->SetChatMessage("system", message);
    web_console::Notify(message);
    if (!sound.empty()) {
        audio_service_.PlaySound(sound);
    }
}

void Application::DismissAlert() {
    if (device_state_ == kDeviceStateIdle) {
        auto display = Board::GetInstance().GetDisplay();
        display->SetStatus(Lang::Strings::STANDBY);
        display->SetEmotion("neutral");
        display->SetChatMessage("system", "");
    }
}

void Application::ToggleChatState() {
    if (device_state_ == kDeviceStateActivating) {
        SetDeviceState(kDeviceStateIdle);
        return;
    } else if (device_state_ == kDeviceStateWifiConfiguring) {
        audio_service_.EnableAudioTesting(true);
        SetDeviceState(kDeviceStateAudioTesting);
        return;
    } else if (device_state_ == kDeviceStateAudioTesting) {
        audio_service_.EnableAudioTesting(false);
        SetDeviceState(kDeviceStateWifiConfiguring);
        return;
    }

    if (!mic_enabled_) {
        ESP_LOGW(TAG, "Microphone disabled; button voice chat ignored");
        Schedule([this]() {
            Board::GetInstance().GetDisplay()->ShowNotification("Mic dang tat", 3000);
        });
        return;
    }

    if (!protocol_) {
        ESP_LOGE(TAG, "Protocol not initialized");
        return;
    }

    if (device_state_ == kDeviceStateIdle) {
        Schedule([this]() {
            if (!protocol_->IsAudioChannelOpened()) {
                SetDeviceState(kDeviceStateConnecting);
                if (!protocol_->OpenAudioChannel()) {
                    return;
                }
            }

            SetListeningMode(SelectListeningMode());
        });
    } else if (device_state_ == kDeviceStateSpeaking) {
        Schedule([this]() {
            AbortSpeaking(kAbortReasonNone);
            ESP_LOGI(TAG, "Stopped speaking by user");
        });
    } else if (device_state_ == kDeviceStateListening) {
        Schedule([this]() {
            protocol_->CloseAudioChannel();
            ESP_LOGI(TAG, "Stopped listening by user");
        });
    }
}

void Application::StartListening() {
    if (device_state_ == kDeviceStateActivating) {
        SetDeviceState(kDeviceStateIdle);
        return;
    } else if (device_state_ == kDeviceStateWifiConfiguring) {
        audio_service_.EnableAudioTesting(true);
        SetDeviceState(kDeviceStateAudioTesting);
        return;
    }

    if (!mic_enabled_) {
        ESP_LOGW(TAG, "Microphone disabled; StartListening ignored");
        Schedule([this]() {
            Board::GetInstance().GetDisplay()->ShowNotification("Mic dang tat", 3000);
        });
        return;
    }

    if (!protocol_) {
        ESP_LOGE(TAG, "Protocol not initialized");
        return;
    }
    
    if (device_state_ == kDeviceStateIdle) {
        Schedule([this]() {
            if (!protocol_->IsAudioChannelOpened()) {
                SetDeviceState(kDeviceStateConnecting);
                if (!protocol_->OpenAudioChannel()) {
                    return;
                }
            }

            SetListeningMode(kListeningModeManualStop);
        });
    } else if (device_state_ == kDeviceStateSpeaking) {
        Schedule([this]() {
            AbortSpeaking(kAbortReasonNone);
            SetListeningMode(kListeningModeManualStop);
        });
    }
}

void Application::StopListening() {
    if (device_state_ == kDeviceStateAudioTesting) {
        audio_service_.EnableAudioTesting(false);
        SetDeviceState(kDeviceStateWifiConfiguring);
        return;
    }

    const std::array<int, 3> valid_states = {
        kDeviceStateListening,
        kDeviceStateSpeaking,
        kDeviceStateIdle,
    };
    // If not valid, do nothing
    if (std::find(valid_states.begin(), valid_states.end(), device_state_) == valid_states.end()) {
        return;
    }

    Schedule([this]() {
        if (device_state_ == kDeviceStateListening) {
            protocol_->SendStopListening();
            SetDeviceState(kDeviceStateIdle);
        }
    });
}

void Application::Start() {
    auto& board = Board::GetInstance();
    SetDeviceState(kDeviceStateStarting);

    /* Setup the display */
    auto display = board.GetDisplay();

    // Print board name/version info
    display->SetChatMessage("system", SystemInfo::GetUserAgent().c_str());

    /* Preserve legacy microphone preference while migrating to its own setting. */
    {
        Settings mic_settings("mic", false);
        Settings legacy_settings("media", false);
        mic_enabled_ = mic_settings.GetBool(
            "enabled", legacy_settings.GetBool("enabled", false));
    }
    ESP_LOGI(TAG, "Microphone: %s", mic_enabled_ ? "enabled" : "disabled");

    /* Setup the audio service */
    auto codec = board.GetAudioCodec();
    audio_service_.Initialize(codec);
#ifdef CONFIG_MIC_HIGH_PASS_FILTER_ENABLE
    // Enable high pass filter to reduce low frequency noise
    {
        float gain = CONFIG_MIC_HIGH_PASS_FILTER_GAIN / 100.0f;
        audio_service_.SetHighPassFilter(new HighPassFilter(gain));
    }
#endif
    audio_service_.Start();
    audio_service_.SetMicEnabled(mic_enabled_);
    // codec->SetOutputVolume(10);

    AudioServiceCallbacks callbacks;
    callbacks.on_send_queue_available = [this]() {
        xEventGroupSetBits(event_group_, MAIN_EVENT_SEND_AUDIO);
    };
    callbacks.on_wake_word_detected = [this](const std::string& wake_word) {
        xEventGroupSetBits(event_group_, MAIN_EVENT_WAKE_WORD_DETECTED);
    };
    callbacks.on_vad_change = [this](bool speaking) {
        xEventGroupSetBits(event_group_, MAIN_EVENT_VAD_CHANGE);
    };
    audio_service_.SetCallbacks(callbacks);

    // Start the main event loop task with priority 3
    xTaskCreate([](void* arg) {
        ((Application*)arg)->MainEventLoop();
        vTaskDelete(NULL);
    }, "main_event_loop", 1024 * 5, this, 3, &main_event_loop_task_handle_);

    /* Start the clock timer to update the status bar */
    esp_timer_start_periodic(clock_timer_handle_, 1000000);

    /* Wait for the network to be ready - can httpd/lwip truoc web_server */
    board.StartNetwork();

    /* Web console + HTTP server: thay UART console cu. web_server::Start()
     * cung khoi dong BtLink (SoftAP AI_BOT + TCP :3333 cho WROOM) va heap
     * watchdog nam trong web_console::Init(). Chay sau StartNetwork de
     * lwip san sang, tranh crash httpd_start. */
    web_console::Init();
    if (!mic_enabled_) {
        /* Hien tren web console de nguoi dung thay ngay, khong phai mo log
         * UART: mic tat la nguyen nhan so 1 cua "Sofia khong thuc". */
        web_console::Notify("CANH BAO: Mic dang TAT (da luu trong NVS) -> "
                            "wake word 'Sofia' va mic test khong chay. "
                            "Bam Mic ON tren web UI.");
    }
    if (web_server::Start() != ESP_OK) {
        ESP_LOGE(TAG, "web_server::Start failed - khong co web UI");
    }

    // Initialize media components and register their MCP tools
    InitMusic();
    InitRadio();

    // Update the status bar immediately to show the network state
    display->UpdateStatusBar(true);

    /* Bootstrap mang (assets/OTA/protocol) chay tren task rieng
     * "ai_server": no cho STA co IP roi moi connect AI server. Nho vay
     * device van idle ngay ca khi chua co WiFi - dung duoc phan local
     * (BT/WROOM, UART console, cm01) va tu connect AI khi user them
     * WiFi qua cm01 (TryConnect OK -> IsConnected() sang). */
    xTaskCreate([](void* arg) {
        ((Application*)arg)->AiServerConnectTask();
        vTaskDelete(NULL);
    }, "ai_server", 8192, this, 3, nullptr);

    SetDeviceState(kDeviceStateIdle);
}

void Application::AiServerConnectTask() {
    auto& wifi_station = WifiStation::GetInstance();
    bool was_connected = false;

    while (true) {
        const bool connected = wifi_station.IsConnected();
        /* Chi bao 1 lan moi khi STA co IP - offline thi im lang, khong
         * in gi (WifiStation van am tham thu cac mang da luu). */
        if (connected && !was_connected) {
            web_console::Notify("STA connected '" + wifi_station.GetSsid() +
                                "' IP " + wifi_station.GetIpAddress() +
                                " - dang ket noi AI server...");
            web_console::Notify("Text chat is available from the web UI.");
        }
        was_connected = connected;

        if (!connected) {
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }

        /* Da tung bootstrap thanh cong thi protocol tu lo reconnect
         * (MQTT timer / WS on-demand) - khong can chay lai OTA. Chi chay
         * lai khi lan truoc chua xong (vd WiFi rot giua chung). */
        if (!ai_server_ready_) {
            StartAiServer();
        }

        /* Monitor: cho WiFi roi thi quay lai vong cho o tren. */
        while (wifi_station.IsConnected()) {
            vTaskDelay(pdMS_TO_TICKS(5000));
        }
    }
}

void Application::StartAiServer() {
    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();
    auto codec = board.GetAudioCodec();
    auto& wifi_station = WifiStation::GetInstance();

    // Check for new assets version
    CheckAssetsVersion();

    // Check for new firmware version or get the MQTT broker address
    Ota ota;
    CheckNewVersion(ota);

    // OTA routes da duoc attach vao web_server::Start() (share httpd :80).
    // Khong start OTA server rieng de tranh port conflict.
    ESP_LOGI(TAG, "OTA routes attached to web server");

    // Initialize the protocol
    display->SetStatus(Lang::Strings::LOADING_PROTOCOL);

    std::string ssid = "SSID: " + wifi_station.GetSsid();
    std::string ip_address = "IP: " + wifi_station.GetIpAddress();
    display->SetChatMessage("assistant", ssid.c_str());
    display->SetChatMessage("assistant", ip_address.c_str());
    vTaskDelay(pdMS_TO_TICKS(2000));

    // Add MCP common tools before initializing the protocol
    auto& mcp_server = McpServer::GetInstance();
    mcp_server.AddCommonTools();
    mcp_server.AddUserOnlyTools();

    if (ota.HasMqttConfig()) {
        protocol_ = std::make_unique<MqttProtocol>();
    } else if (ota.HasWebsocketConfig()) {
        protocol_ = std::make_unique<WebsocketProtocol>();
    } else {
        ESP_LOGW(TAG, "No protocol specified in the OTA config, using MQTT");
        protocol_ = std::make_unique<MqttProtocol>();
    }

    protocol_->OnConnected([this]() {
        DismissAlert();
    });

    protocol_->OnNetworkError([this](const std::string& message) {
        last_error_message_ = message;
        xEventGroupSetBits(event_group_, MAIN_EVENT_ERROR);
    });
    protocol_->OnIncomingAudio([this, codec](std::unique_ptr<AudioStreamPacket> packet) {
        if (codec->IsOutputReady() &&
            device_state_ == kDeviceStateSpeaking) {
            audio_service_.PushPacketToDecodeQueue(std::move(packet));
        }
    });
    protocol_->OnAudioChannelOpened([this, codec, &board]() {
        board.SetPowerSaveMode(false);
        if (protocol_->server_sample_rate() != codec->output_sample_rate()) {
            ESP_LOGW(TAG, "Server sample rate %d does not match device output sample rate %d, resampling may cause distortion",
                protocol_->server_sample_rate(), codec->output_sample_rate());
        }
    });
    protocol_->OnAudioChannelClosed([this, &board]() {
        board.SetPowerSaveMode(true);
        Schedule([this]() {
            text_query_pending_ = false;
            text_query_active_ = false;
            auto display = Board::GetInstance().GetDisplay();
            display->SetChatMessage("system", "");
            SetDeviceState(kDeviceStateIdle);
        });
    });
    protocol_->OnIncomingJson([this, display](const cJSON* root) {
        // Parse JSON data
        auto type = cJSON_GetObjectItem(root, "type");
        if (strcmp(type->valuestring, "tts") == 0) {
            auto state = cJSON_GetObjectItem(root, "state");
            if (strcmp(state->valuestring, "start") == 0) {
                Schedule([this]() {
                    aborted_ = false;
                    text_query_pending_ = false;
                    if (device_state_ == kDeviceStateIdle || device_state_ == kDeviceStateListening) {
                        SetDeviceState(kDeviceStateSpeaking);
                    }
                });
            } else if (strcmp(state->valuestring, "stop") == 0) {
                Schedule([this]() {
                    text_query_pending_ = false;
                    /* AI vua gui tag [STREAM:...] trong cau tra loi: phat
                     * noi dung do ngay khi TTS doc xong (phat som hon se
                     * cat ngang cau noi) va dong phien thoai lai. */
                    if (!pending_stream_command_.empty()) {
                        std::string command;
                        command.swap(pending_stream_command_);
                        text_query_active_ = false;
                        /* Luot bi ngat (nguoi dung noi xen / bam nut) thi
                         * khong phat nua — tranh tu mo radio sau khi bi cat. */
                        if (aborted_) {
                            ESP_LOGW(TAG, "STREAM tag '%s' bo qua (luot bi ngat)", command.c_str());
                        } else {
                            if (device_state_ == kDeviceStateSpeaking) {
                                if (protocol_ && protocol_->IsAudioChannelOpened()) {
                                    protocol_->SendStopListening();
                                }
                                SetDeviceState(kDeviceStateIdle);
                            }
                            DispatchStreamCommand(command);
                            return;
                        }
                    }
                    if (text_query_active_) {
                        text_query_active_ = false;
                        if (device_state_ == kDeviceStateSpeaking) {
                            SetDeviceState(kDeviceStateIdle);
                        }
                        return;
                    }
                    if (device_state_ == kDeviceStateSpeaking) {
                        if (listening_mode_ == kListeningModeManualStop) {
                            if (protocol_ && protocol_->IsAudioChannelOpened()) {
                                protocol_->SendStopListening();
                            }
                            SetDeviceState(kDeviceStateIdle);
                        } else {
                            SetDeviceState(kDeviceStateListening);
                        }
                    }
                });
            } else if (strcmp(state->valuestring, "sentence_start") == 0) {
                auto text = cJSON_GetObjectItem(root, "text");
                if (cJSON_IsString(text)) {
                    Schedule([this, display, message = std::string(text->valuestring)]() {
                        /* Cat tag [STREAM:...] khoi text hien thi va gom tag
                         * bi tach qua nhieu cau TTS (HandleStreamTags). */
                        std::string shown = HandleStreamTags(message);
                        ESP_LOGI(TAG, "<< %s", shown.c_str());
                        if (shown.empty()) {
                            return;
                        }
                        display->SetChatMessage("assistant", shown.c_str());
                        // Keep AI captions visible in the web chat as well.
                        web_console::AiReply(shown);
                    });
                }
            }
        } else if (strcmp(type->valuestring, "stt") == 0) {
            auto text = cJSON_GetObjectItem(root, "text");
            if (cJSON_IsString(text)) {
                ESP_LOGI(TAG, ">> %s", text->valuestring);
                Schedule([this, display, message = std::string(text->valuestring)]() {
                    display->SetChatMessage("user", message.c_str());
                    web_console::UserText(message);
                });
            }
        } else if (strcmp(type->valuestring, "llm") == 0) {
            auto emotion = cJSON_GetObjectItem(root, "emotion");
            if (cJSON_IsString(emotion)) {
                Schedule([this, display, emotion_str = std::string(emotion->valuestring)]() {
                    display->SetEmotion(emotion_str.c_str());
                });
            }
        } else if (strcmp(type->valuestring, "mcp") == 0) {
            auto payload = cJSON_GetObjectItem(root, "payload");
            if (cJSON_IsObject(payload)) {
                McpServer::GetInstance().ParseMessage(payload);
            }
        } else if (strcmp(type->valuestring, "system") == 0) {
            auto command = cJSON_GetObjectItem(root, "command");
            if (cJSON_IsString(command)) {
                ESP_LOGI(TAG, "System command: %s", command->valuestring);
                if (strcmp(command->valuestring, "reboot") == 0) {
                    // Do a reboot if user requests a OTA update
                    Schedule([this]() {
                        Reboot();
                    });
                } else {
                    ESP_LOGW(TAG, "Unknown system command: %s", command->valuestring);
                }
            }
        } else if (strcmp(type->valuestring, "alert") == 0) {
            auto status = cJSON_GetObjectItem(root, "status");
            auto message = cJSON_GetObjectItem(root, "message");
            auto emotion = cJSON_GetObjectItem(root, "emotion");
            if (cJSON_IsString(status) && cJSON_IsString(message) && cJSON_IsString(emotion)) {
                const std::string status_text(status->valuestring);
                const std::string message_text(message->valuestring);
                const std::string emotion_text(emotion->valuestring);
                Schedule([this, status_text, message_text, emotion_text]() {
                    if (text_query_pending_) {
                        text_query_pending_ = false;
                        text_query_active_ = false;
                        if (device_state_ != kDeviceStateIdle) {
                            SetDeviceState(kDeviceStateIdle);
                        }
                    }
                    Alert(status_text.c_str(), message_text.c_str(),
                          emotion_text.c_str(), Lang::Sounds::OGG_VIBRATION);
                });
            } else {
                ESP_LOGW(TAG, "Alert command requires status, message and emotion");
            }
#if CONFIG_RECEIVE_CUSTOM_MESSAGE
        } else if (strcmp(type->valuestring, "custom") == 0) {
            auto payload = cJSON_GetObjectItem(root, "payload");
            ESP_LOGI(TAG, "Received custom message: %s", cJSON_PrintUnformatted(root));
            if (cJSON_IsObject(payload)) {
                Schedule([this, display, payload_str = std::string(cJSON_PrintUnformatted(payload))]() {
                    display->SetChatMessage("system", payload_str.c_str());
                });
            } else {
                ESP_LOGW(TAG, "Invalid custom message format: missing payload");
            }
#endif
        } else if (strcmp(type->valuestring, "error") == 0) {
            /* Server tu choi phien (vd. xac thuc wake word that bai) roi gui
             * goodbye ngay sau do. Truoc day nhanh nay roi vao "Unknown
             * message type" -> mat luon ly do. In nguyen JSON de biet
             * chinh xac server bao gi. */
            char* raw = cJSON_PrintUnformatted(root);
            ESP_LOGE(TAG, "Server error: %s", raw != nullptr ? raw : "(null)");
            if (raw != nullptr) {
                const std::string text(raw);
                cJSON_free(raw);
                web_console::Notify("Server error: " + text);
            }
        } else {
            ESP_LOGW(TAG, "Unknown message type: %s", type->valuestring);
        }
    });
    bool protocol_started = protocol_->Start();
    ai_server_ready_ = protocol_started;

    /* true = do ca PSRAM mot lan luc boot (truoc khi task audio cap phat);
     * vong lap 10 s o MainEventLoop chi do internal (xem system_info.cc). */
    SystemInfo::PrintHeapStats(true);
    SetDeviceState(kDeviceStateIdle);

    has_server_time_ = ota.HasServerTime();
    if (protocol_started) {
        std::string message = std::string(Lang::Strings::VERSION) + ota.GetCurrentVersion();
        display->ShowNotification(message.c_str());
        display->SetChatMessage("system", "");
        // Play the success sound to indicate the device is ready
        audio_service_.PlaySound(Lang::Sounds::OGG_SUCCESS);
    }
}

// Add a async task to MainLoop
void Application::Schedule(std::function<void()> callback) {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        main_tasks_.push_back(std::move(callback));
    }
    xEventGroupSetBits(event_group_, MAIN_EVENT_SCHEDULE);
}

/* ==================================================================
 *  [STREAM:...] — tag phat noi dung do AI server gui kem text
 *
 * Server khong goi MCP tool cho nhac/tin tuc ma chen tag vao chinh text
 * cua cau tra loi, vd:
 *     "Moi ban lang nghe nhe. [STREAM:NEWS:VOV1]"
 *     "Moi ban thuong thuc. [STREAM:MUSIC:Nhac Viet Nam bat ky]"
 * Firmware V0.2 khong hieu tag nay -> AI van noi "minh dang ket noi may
 * chu Viet Nam" nhung khong co tieng nao (log 12/2026).
 *
 * Tag co the bi tach qua 2 cau TTS ("[STREAM:NEWS:" roi "DIEMTINNHANH]")
 * nen phai gom lai o stream_tag_pending_; tag chi duoc phat khi TTS da
 * doc xong cau cuoi (xem xu ly "tts"/"stop").
 * ================================================================== */

namespace {

constexpr size_t kMaxPendingTagBytes = 96;

std::string ToUpperAscii(std::string s) {
    for (auto& c : s) {
        if (c >= 'a' && c <= 'z') {
            c = static_cast<char>(c - 'a' + 'A');
        }
    }
    return s;
}

/* tail = phan text bat dau tu '[' va CHUA co ']' dong lai.
 * true neu day co the la dau cua mot tag "[STREAM:...". */
bool IsStreamTagPrefix(const std::string& tail) {
    if (tail.size() < 2 || tail[0] != '[') {
        return false;
    }
    static const char kMagic[] = "STREAM:";   // khong tinh '[' va ']'
    const std::string upper = ToUpperAscii(tail.substr(1));
    const size_t n = upper.size() < sizeof(kMagic) - 1 ? upper.size() : sizeof(kMagic) - 1;
    return upper.compare(0, n, kMagic, n) == 0;
}

std::string TrimAscii(const std::string& s) {
    size_t begin = 0;
    size_t end = s.size();
    while (begin < end && (s[begin] == ' ' || s[begin] == '\t' || s[begin] == '\r' || s[begin] == '\n')) {
        ++begin;
    }
    while (end > begin && (s[end - 1] == ' ' || s[end - 1] == '\t' || s[end - 1] == '\r' || s[end - 1] == '\n')) {
        --end;
    }
    return s.substr(begin, end - begin);
}

}  // namespace

std::string Application::HandleStreamTags(const std::string& text) {
    std::string work = stream_tag_pending_;
    stream_tag_pending_.clear();
    work += text;

    std::string shown;
    size_t pos = 0;
    while (pos < work.size()) {
        const size_t open = work.find('[', pos);
        if (open == std::string::npos) {
            shown.append(work, pos, std::string::npos);
            break;
        }
        shown.append(work, pos, open - pos);

        const size_t close = work.find(']', open + 1);
        if (close == std::string::npos) {
            const std::string tail = work.substr(open);
            if (IsStreamTagPrefix(tail) && tail.size() <= kMaxPendingTagBytes) {
                /* Tag con dang do -> giu lai cho cau sau, khong hien thi. */
                stream_tag_pending_ = tail;
            } else {
                /* Khong phai tag (hoac tag hong/qua dai) -> text thuong. */
                shown += tail;
            }
            break;
        }

        const std::string tag = work.substr(open, close - open + 1);
        if (ToUpperAscii(tag).rfind("[STREAM:", 0) == 0) {
            /* Bo "[STREAM:" o dau va "]" o cuoi. */
            QueueStreamCommand(tag.substr(8, tag.size() - 9));
        } else {
            shown += tag;
        }
        pos = close + 1;
    }
    return shown;
}

void Application::QueueStreamCommand(const std::string& command) {
    const std::string trimmed = TrimAscii(command);
    if (trimmed.empty()) {
        return;
    }
    pending_stream_command_ = trimmed;
    ESP_LOGI(TAG, "STREAM tag: '%s' (phat sau khi TTS doc xong)", trimmed.c_str());
    web_console::Notify("STREAM: " + trimmed);
}

void Application::DispatchStreamCommand(const std::string& command) {
    const size_t sep = command.find(':');
    const std::string kind = ToUpperAscii(
        TrimAscii(sep == std::string::npos ? command : command.substr(0, sep)));
    const std::string value = TrimAscii(
        sep == std::string::npos ? std::string() : command.substr(sep + 1));

    ESP_LOGI(TAG, "DispatchStream: kind='%s' value='%s'", kind.c_str(), value.c_str());

    if (kind == "NEWS" || kind == "RADIO" || kind == "LIVE") {
        /* Chi VOV1 (8001), VOV2 (8003), VOV Mekong (8059) va Ha Noi FM
         * 90/96 con phat duoc; VOV3/VOV5/VOV GT/VOV4 chi con HLS nen
         * khong phat duoc -> map ve kenh song gan nhat (xem docs/RADIO.md). */
        const std::string upper = ToUpperAscii(value);
        const char* station = "VOV1";     // mac dinh: thoi su / tin tuc
        if (upper.find("VOV2") != std::string::npos) {
            station = "VOV2";
        } else if (upper.find("MEKONG") != std::string::npos) {
            station = "VOV_MEKONG";
        } else if (upper.find("HANOI90") != std::string::npos) {
            station = "HANOI90";
        } else if (upper.find("HANOI96") != std::string::npos) {
            station = "HANOI96";
        } else if (upper.find("VOV3") != std::string::npos) {
            /* VOV3 = nhac & giai tri (chi con HLS) -> KALI SAIGON (nhac Viet,
             * AAC+ 32 kbps). KHONG dung HANOI90: 320 kbps = 40 KB/s, S3 chi
             * nhan duoc ~26 KB/s khi vua keo HTTP vua day Opus len WROOM ->
             * mat goi/PLC (tieng re) roi server cat ket noi (im han). */
            station = "KALI_SAIGON";
        } else if (upper.find("KALI") != std::string::npos) {
            station = "KALI_SAIGON";
        } else if (upper.find("REPLAY") != std::string::npos ||
                   upper.find("TINNHANH") != std::string::npos) {
            station = "REPLAY_NEWS";
        } else if (upper.find("RFI") != std::string::npos) {
            station = "RFI_VN";
        }
        if (upper != station) {
            ESP_LOGW(TAG, "STREAM:NEWS '%s' -> phat dai '%s' (kenh goc khong phat duoc)",
                     value.c_str(), station);
        }
        PlayRadio(station);
        return;
    }

    if (kind == "MUSIC" || kind == "SONG") {
        /* Khong bao gio chuyen sang dai FM khi nguoi dung xin mot BAI NHAC.
         * PlayMusic() tu chon nguon: server nhac rieng (/stream_pcm) neu da
         * cau hinh, khong thi tim tren nguon nhac mien phi (Deezer). */
        if (!PlayMusic(value)) {
            ESP_LOGW(TAG, "STREAM:MUSIC '%s' that bai", value.c_str());
            web_console::Notify("Khong phat duoc nhac: kiem tra ket noi WiFi roi thu lai");
        }
        return;
    }

    if (kind == "STOP" || kind == "PAUSE") {
        StopAllMedia();
        return;
    }

    ESP_LOGW(TAG, "STREAM tag khong ho tro: '%s'", command.c_str());
}

// The Main Event Loop controls the chat state and websocket connection
// If other tasks need to access the websocket or chat state,
// they should use Schedule to call this function
void Application::MainEventLoop() {
    while (true) {
        auto bits = xEventGroupWaitBits(event_group_, MAIN_EVENT_SCHEDULE |
            MAIN_EVENT_SEND_AUDIO |
            MAIN_EVENT_WAKE_WORD_DETECTED |
            MAIN_EVENT_VAD_CHANGE |
            MAIN_EVENT_CLOCK_TICK |
            MAIN_EVENT_ERROR, pdTRUE, pdFALSE, portMAX_DELAY);

        if (bits & MAIN_EVENT_ERROR) {
            SetDeviceState(kDeviceStateIdle);
            Alert(Lang::Strings::ERROR, last_error_message_.c_str(), "circle_xmark", Lang::Sounds::OGG_EXCLAMATION);
        }

        if (bits & MAIN_EVENT_SEND_AUDIO) {
            while (auto packet = audio_service_.PopPacketFromSendQueue()) {
                if (protocol_ && !protocol_->SendAudio(std::move(packet))) {
                    break;
                }
            }
        }

        if (bits & MAIN_EVENT_WAKE_WORD_DETECTED) {
            OnWakeWordDetected();
        }

        if (bits & MAIN_EVENT_VAD_CHANGE) {
            if (device_state_ == kDeviceStateListening) {
                auto led = Board::GetInstance().GetLed();
                led->OnStateChanged();
            }
        }

        if (bits & MAIN_EVENT_SCHEDULE) {
            std::unique_lock<std::mutex> lock(mutex_);
            auto tasks = std::move(main_tasks_);
            lock.unlock();
            for (auto& task : tasks) {
                task();
            }
        }

        if (bits & MAIN_EVENT_CLOCK_TICK) {
            clock_ticks_++;
            auto display = Board::GetInstance().GetDisplay();
            display->UpdateStatusBar();
        
            // Print the debug info every 10 seconds
            if (clock_ticks_ % 10 == 0) {
                // SystemInfo::PrintTaskCpuUsage(pdMS_TO_TICKS(1000));
                // SystemInfo::PrintTaskList();
                SystemInfo::PrintHeapStats();
            }

        }
    }
}

void Application::OnWakeWordDetected() {
    if (!mic_enabled_ || mic_test_enabled_ || !protocol_) {
        return;
    }

    if (device_state_ == kDeviceStateIdle) {
        audio_service_.EncodeWakeWord();

        if (!protocol_->IsAudioChannelOpened()) {
            SetDeviceState(kDeviceStateConnecting);
            if (!protocol_->OpenAudioChannel()) {
                audio_service_.EnableWakeWordDetection(mic_enabled_ && !mic_test_enabled_);
                return;
            }
        }

        auto wake_word = audio_service_.GetLastWakeWord();
        ESP_LOGI(TAG, "Wake word detected: %s", wake_word.c_str());
#if CONFIG_SEND_WAKE_WORD_DATA
        // Encode and send the wake word data to the server
        int sent = 0;
        while (auto packet = audio_service_.PopWakeWordPacket()) {
            protocol_->SendAudio(std::move(packet));
            /* 62 goi ~1.2 KB (2 s @16 kHz, complexity 0) ban ra lien tuc lam
             * nghen UDP/lwIP + chiem CPU task chinh ngay truoc khi mo kenh
             * -> mat goi dau va chu ky "xac nhan" cua server. Nghi 2 ms moi
             * 8 goi (~15 KB/s) la du de khong con mat goi. */
            if ((++sent % 8) == 0) {
                /* 1 tick = 10 ms (pdMS_TO_TICKS(2) = 0 o HZ=100 -> khong ngu). */
                vTaskDelay(1);
            }
        }
        // Set the chat state to wake word detected
        if (!protocol_->IsAudioChannelOpened()) {
            /* Server da gui error/goodbye ngay sau hello (thuong roi vao luc
             * task encode wake word chay ~400 ms lam main task block). Khong
             * co guard nay thi ta gui 66 goi audio + detect vao mot phien da
             * dong roi ve idle ngay -> trong nhu "Sofia khong thuc". */
            ESP_LOGE(TAG, "Phien audio da bi dong truoc khi gui wake word (%s) - "
                          "xem dong 'Server error:' phia tren de biet ly do",
                     wake_word.c_str());
            SetDeviceState(kDeviceStateIdle);
            return;
        }
        protocol_->SendWakeWordDetected(wake_word);
        SetListeningMode(SelectListeningMode());
#else
        SetListeningMode(SelectListeningMode());
        // Play the pop up sound to indicate the wake word is detected
        audio_service_.PlaySound(Lang::Sounds::OGG_POPUP);
#endif
    } else if (device_state_ == kDeviceStateSpeaking) {
        AbortSpeaking(kAbortReasonWakeWordDetected);
    } else if (device_state_ == kDeviceStateActivating) {
        SetDeviceState(kDeviceStateIdle);
    }
}

void Application::AbortSpeaking(AbortReason reason) {
    ESP_LOGI(TAG, "Abort speaking");
    aborted_ = true;
    if (protocol_) {
        protocol_->SendAbortSpeaking(reason);
    }
}

void Application::SetListeningMode(ListeningMode mode) {
    listening_mode_ = mode;
    SetDeviceState(kDeviceStateListening);
}

ListeningMode Application::SelectListeningMode() const {
    if (!mic_enabled_) {
        return kListeningModeManualStop;
    }
    return aec_mode_ == kAecOff ? kListeningModeAutoStop : kListeningModeRealtime;
}

void Application::SetMicEnabled(bool enable) {
    if (enable && mic_test_enabled_) {
        mic_test_enabled_ = false;
        Schedule([this]() { StopMicTest(); });
    }
    if (mic_enabled_ == enable) {
        ESP_LOGI(TAG, "Microphone already %s", enable ? "enabled" : "disabled");
        return;
    }
    mic_enabled_ = enable;

    {
        Settings mic_settings("mic", true);
        mic_settings.SetBool("enabled", enable);
    }

    Schedule([this, enable]() {
        audio_service_.SetMicEnabled(enable);

        auto display = Board::GetInstance().GetDisplay();
        if (!enable) {
            if (mic_test_enabled_) {
                mic_test_enabled_ = false;
                StopMicTest();
            }
            if ((device_state_ == kDeviceStateListening ||
                 device_state_ == kDeviceStateConnecting) &&
                listening_mode_ != kListeningModeManualStop) {
                if (protocol_ && protocol_->IsAudioChannelOpened()) {
                    protocol_->SendStopListening();
                    protocol_->CloseAudioChannel();
                }
                SetDeviceState(kDeviceStateIdle);
            }
            display->ShowNotification("Mic OFF - text va AI audio van hoat dong", 3000);
        } else {
            display->ShowNotification("Mic ON", 3000);
            if (device_state_ == kDeviceStateIdle && !mic_test_enabled_) {
                audio_service_.EnableWakeWordDetection(true);
            }
        }
    });
}

bool Application::SetMicTestEnabled(bool enable) {
    if (enable && device_state_ != kDeviceStateIdle) {
        return false;
    }
    if (!enable) {
        if (!mic_test_enabled_) {
            return true;
        }
        mic_test_enabled_ = false;
        Schedule([this]() {
            StopMicTest();
            /* Giu mic bat sau khi test: truoc day tat mic -> nguoi dung
             * khong con danh thuc duoc AI bang giong noi cho toi khi bam
             * "Bat mic" lai. Bat lai wake word neu dang idle. */
            audio_service_.SetMicEnabled(mic_enabled_);
            if (mic_enabled_ && device_state_ == kDeviceStateIdle) {
                audio_service_.EnableWakeWordDetection(true);
            }
        });
        return true;
    }

    if (mic_test_enabled_) {
        return true;
    }
    if (!mic_enabled_) {
        mic_enabled_ = true;
        Settings mic_settings("mic", true);
        mic_settings.SetBool("enabled", true);
        Schedule([this]() { audio_service_.SetMicEnabled(true); });
    }
    mic_test_enabled_ = true;
    Schedule([this]() {
        if (device_state_ != kDeviceStateIdle) {
            mic_test_enabled_ = false;
            web_console::Notify("Mic test not started: AI conversation is active.");
            return;
        }
        PauseMusicForVoice();
        StopOtherMedia(MediaComponent::kMusic);
        AudioCodec* codec = Board::GetInstance().GetAudioCodec();
        if (codec != nullptr &&
            codec->GetAudioOutputType() == AudioOutputType::kWroom) {
            S3PcmStreamer::FlushPcm();
        }
        audio_service_.EnableWakeWordDetection(false);
        audio_service_.EnableVoiceProcessing(false);
        audio_service_.EnableMicTest(true);
    });
    return true;
}

void Application::StopMicTest() {
    audio_service_.EnableMicTest(false);
    AudioCodec* codec = Board::GetInstance().GetAudioCodec();
    if (codec != nullptr &&
        codec->GetAudioOutputType() == AudioOutputType::kWroom) {
        S3PcmStreamer::FlushPcm();
    }
    ResumeMusicAfterVoice();
}

void Application::SetDeviceState(DeviceState state) {
    if (device_state_ == state) {
        ESP_LOGI(TAG, "Device state already in %s, no need to change", STATE_STRINGS[state]);
        return;
    }
    
    clock_ticks_ = 0;
    auto previous_state = device_state_;
    device_state_ = state;
    ESP_LOGI(TAG, "STATE: %s", STATE_STRINGS[device_state_]);

    // Send the state change event
    DeviceStateEventManager::GetInstance().PostStateChangeEvent(previous_state, state);

    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();

    auto led = board.GetLed();
    led->OnStateChanged();
    // Stop all active media when leaving idle state
    if (previous_state == kDeviceStateIdle && state != kDeviceStateIdle) {
        /* Nhac: pause de nghe tiep sau khi tra loi xong. Radio truc tiep:
         * stop (resume sau hang chuc giay se phat lai audio cu). */
        PauseMusicForVoice();
        StopOtherMedia(MediaComponent::kMusic);
    } else if (state == kDeviceStateIdle && previous_state != kDeviceStateIdle) {
        /* Ket thuc luot: dong Opus stream sang WROOM + nha quyen PCM cho
         * nhac/radio/mic test. Thieu buoc nay thi sau mot luot hoi dap co
         * "voice dang chiem stream" bi ket -> radio khong bao gio phat lai
         * (da gap: AI tra loi "da mo VOV1" nhung loa im). */
        audio_service_.ResetDecoder();
        ResumeMusicAfterVoice();
        /* Reset output sample rate ve gia tri goc de tranh loi resampler
         * khi phat nhac/radio o sample rate khac (vd 48000 Hz). */
        auto codec = Board::GetInstance().GetAudioCodec();
        if (codec && codec->original_output_sample_rate() > 0 &&
            codec->output_sample_rate() != codec->original_output_sample_rate()) {
            ESP_LOGI(TAG, "Reset output sample rate: %d -> %d",
                     codec->output_sample_rate(),
                     codec->original_output_sample_rate());
            codec->SetOutputSampleRate(codec->original_output_sample_rate());
        }
    }
    switch (state) {
        case kDeviceStateUnknown:
        case kDeviceStateIdle:
            display->SetStatus(Lang::Strings::STANDBY);
            display->SetEmotion("neutral");
            audio_service_.EnableVoiceProcessing(false);
            // Media disabled -> do not listen for a wake word at all.
            audio_service_.EnableWakeWordDetection(mic_enabled_ && !mic_test_enabled_);
            break;
        case kDeviceStateConnecting:
            display->SetStatus(Lang::Strings::CONNECTING);
            display->SetEmotion("neutral");
            display->SetChatMessage("system", "");
            break;
        case kDeviceStateListening:
            display->SetStatus(Lang::Strings::LISTENING);
            display->SetEmotion("neutral");

            // Make sure the audio processor is running
            if (!audio_service_.IsAudioProcessorRunning()) {
                // Send the start listening command
                protocol_->SendStartListening(listening_mode_);
                const bool capture_mic = mic_enabled_ && !mic_test_enabled_ &&
                                          listening_mode_ != kListeningModeManualStop;
                audio_service_.EnableWakeWordDetection(false);
                audio_service_.EnableVoiceProcessing(capture_mic);
            }
            break;
        case kDeviceStateSpeaking:
            display->SetStatus(Lang::Strings::SPEAKING);

            if (listening_mode_ != kListeningModeRealtime) {
                audio_service_.EnableVoiceProcessing(false);
                // Only AFE wake word can be detected in speaking mode
                audio_service_.EnableWakeWordDetection(
                    mic_enabled_ && !mic_test_enabled_ && audio_service_.IsAfeWakeWord());
            }
            audio_service_.ResetDecoder();
            break;
        default:
            // Do nothing
            break;
    }
}

const char* Application::GetDeviceStateString() const {
    const int idx = static_cast<int>(device_state_);
    if (idx < 0 || idx >= static_cast<int>(sizeof(STATE_STRINGS) / sizeof(STATE_STRINGS[0]))) {
        return "unknown";
    }
    return STATE_STRINGS[idx];
}

void Application::Reboot() {
    ESP_LOGI(TAG, "Rebooting...");
    // Disconnect the audio channel
    if (protocol_ && protocol_->IsAudioChannelOpened()) {
        protocol_->CloseAudioChannel();
    }
    protocol_.reset();
    audio_service_.Stop();

    vTaskDelay(pdMS_TO_TICKS(1000));
    esp_restart();
}

bool Application::UpgradeFirmware(Ota& ota, const std::string& url) {
    auto& board = Board::GetInstance();
    auto display = board.GetDisplay();
    
    // Use provided URL or get from OTA object
    std::string upgrade_url = url.empty() ? ota.GetFirmwareUrl() : url;
    std::string version_info = url.empty() ? ota.GetFirmwareVersion() : "(Manual upgrade)";
    
    // Close audio channel if it's open
    if (protocol_ && protocol_->IsAudioChannelOpened()) {
        ESP_LOGI(TAG, "Closing audio channel before firmware upgrade");
        protocol_->CloseAudioChannel();
    }
    ESP_LOGI(TAG, "Starting firmware upgrade from URL: %s", upgrade_url.c_str());
    
    Alert(Lang::Strings::OTA_UPGRADE, Lang::Strings::UPGRADING, "download", Lang::Sounds::OGG_UPGRADE);
    vTaskDelay(pdMS_TO_TICKS(3000));

    SetDeviceState(kDeviceStateUpgrading);
    
    std::string message = std::string(Lang::Strings::NEW_VERSION) + version_info;
    display->SetChatMessage("system", message.c_str());

    board.SetPowerSaveMode(false);
    audio_service_.Stop();
    vTaskDelay(pdMS_TO_TICKS(1000));

    bool upgrade_success = ota.StartUpgradeFromUrl(upgrade_url, [display](int progress, size_t speed) {
        std::thread([display, progress, speed]() {
            char buffer[32];
            snprintf(buffer, sizeof(buffer), "%d%% %uKB/s", progress, speed / 1024);
            display->SetChatMessage("system", buffer);
        }).detach();
    });

    if (!upgrade_success) {
        // Upgrade failed, restart audio service and continue running
        ESP_LOGE(TAG, "Firmware upgrade failed, restarting audio service and continuing operation...");
        audio_service_.Start(); // Restart audio service
        board.SetPowerSaveMode(true); // Restore power save mode
        Alert(Lang::Strings::ERROR, Lang::Strings::UPGRADE_FAILED, "circle_xmark", Lang::Sounds::OGG_EXCLAMATION);
        vTaskDelay(pdMS_TO_TICKS(3000));
        return false;
    } else {
        // Upgrade success, reboot immediately
        ESP_LOGI(TAG, "Firmware upgrade successful, rebooting...");
        display->SetChatMessage("system", "Upgrade successful, rebooting...");
        vTaskDelay(pdMS_TO_TICKS(1000)); // Brief pause to show message
        Reboot();
        return true;
    }
}

void Application::WakeWordInvoke(const std::string& wake_word) {
    if (!protocol_) {
        return;
    }

    if (device_state_ == kDeviceStateIdle) {
        if (mic_enabled_ && !mic_test_enabled_) {
            audio_service_.EncodeWakeWord();
        }

        if (!protocol_->IsAudioChannelOpened()) {
            SetDeviceState(kDeviceStateConnecting);
            if (!protocol_->OpenAudioChannel()) {
                audio_service_.EnableWakeWordDetection(mic_enabled_ && !mic_test_enabled_);
                return;
            }
        }

        if (mic_enabled_ && !mic_test_enabled_) {
            ESP_LOGI(TAG, "Wake word detected: %s", wake_word.c_str());
        } else {
            ESP_LOGI(TAG, "Text query: %s", wake_word.c_str());
        }
#if CONFIG_USE_AFE_WAKE_WORD || CONFIG_USE_CUSTOM_WAKE_WORD
        // Encode and send the wake word data to the server (voice mode only)
        if (mic_enabled_ && !mic_test_enabled_) {
            int sent = 0;
            while (auto packet = audio_service_.PopWakeWordPacket()) {
                protocol_->SendAudio(std::move(packet));
                /* Xem ghi chu o OnWakeWordDetected(): nghi 2 ms moi 8 goi
                 * de khong ban ~62 goi UDP cung luc lam nghen lwIP. */
                if ((++sent % 8) == 0) {
                    /* 1 tick = 10 ms (pdMS_TO_TICKS(2) = 0 o HZ=100 -> khong ngu). */
                    vTaskDelay(1);
                }
            }
        }
        // Set the chat state to wake word detected
        protocol_->SendWakeWordDetected(wake_word);
        SetListeningMode(SelectListeningMode());
#else
        SetListeningMode(SelectListeningMode());
        // Play the pop up sound to indicate the wake word is detected
        audio_service_.PlaySound(Lang::Sounds::OGG_POPUP);
#endif
    } else if (device_state_ == kDeviceStateSpeaking) {
        Schedule([this]() {
            AbortSpeaking(kAbortReasonNone);
        });
    } else if (device_state_ == kDeviceStateListening) {   
        Schedule([this]() {
            if (protocol_) {
                protocol_->CloseAudioChannel();
            }
        });
    }
}

bool Application::SendTextQuery(const std::string& text) {
    if (!protocol_ || !ai_server_ready_ || !WifiStation::GetInstance().IsConnected()) {
        return false;
    }
    if (device_state_ != kDeviceStateIdle) {
        return false;
    }

    Schedule([this, text]() {
        if (!protocol_ || !ai_server_ready_ || device_state_ != kDeviceStateIdle) {
            web_console::Notify("AI dang ban hoac chua san sang; vui long thu lai.");
            return;
        }
        if (mic_test_enabled_) {
            mic_test_enabled_ = false;
            StopMicTest();
        }

        ESP_LOGI(TAG, "Text query: %s", text.c_str());
        auto display = Board::GetInstance().GetDisplay();
        if (display != nullptr) {
            display->SetChatMessage("user", text.c_str());
        }
        web_console::UserText(text);

        listening_mode_ = kListeningModeManualStop;
        if (!protocol_->IsAudioChannelOpened()) {
            SetDeviceState(kDeviceStateConnecting);
            if (!protocol_->OpenAudioChannel()) {
                SetDeviceState(kDeviceStateIdle);
                web_console::Notify("Khong mo duoc ket noi AI; vui long thu lai.");
                return;
            }
        }
        listening_mode_ = kListeningModeManualStop;
        text_query_pending_ = true;
        text_query_active_ = true;
        SetDeviceState(kDeviceStateSpeaking);
        if (!protocol_->SendTextQuery(text)) {
            text_query_pending_ = false;
            text_query_active_ = false;
            SetDeviceState(kDeviceStateIdle);
            web_console::Notify("Khong gui duoc tin nhan len AI; vui long thu lai.");
            return;
        }
    });
    return true;
}

bool Application::CanEnterSleepMode() {
    if (device_state_ != kDeviceStateIdle) {
        return false;
    }

    if (protocol_ && protocol_->IsAudioChannelOpened()) {
        return false;
    }

    if (!audio_service_.IsIdle()) {
        return false;
    }

    // Now it is safe to enter sleep mode
    return true;
}

void Application::SendMcpMessage(const std::string& payload) {
    if (protocol_ == nullptr) {
        return;
    }

    // Make sure you are using main thread to send MCP message
    if (xTaskGetCurrentTaskHandle() == main_event_loop_task_handle_) {
        protocol_->SendMcpMessage(payload);
    } else {
        Schedule([this, payload = std::move(payload)]() {
            protocol_->SendMcpMessage(payload);
        });
    }
}

void Application::SetAecMode(AecMode mode) {
    aec_mode_ = mode;
    Schedule([this]() {
        auto& board = Board::GetInstance();
        auto display = board.GetDisplay();
        switch (aec_mode_) {
        case kAecOff:
            audio_service_.EnableDeviceAec(false);
            display->ShowNotification(Lang::Strings::RTC_MODE_OFF);
            break;
        case kAecOnServerSide:
            audio_service_.EnableDeviceAec(false);
            display->ShowNotification(Lang::Strings::RTC_MODE_ON);
            break;
        case kAecOnDeviceSide:
            audio_service_.EnableDeviceAec(true);
            display->ShowNotification(Lang::Strings::RTC_MODE_ON);
            break;
        }

        // If the AEC mode is changed, close the audio channel
        if (protocol_ && protocol_->IsAudioChannelOpened()) {
            protocol_->CloseAudioChannel();
        }
    });
}


// New: Receive external audio data (such as music playback)
void Application::AddAudioData(AudioStreamPacket&& packet) {
    auto codec = Board::GetInstance().GetAudioCodec();
    if (device_state_ == kDeviceStateIdle && codec->output_enabled()) {
        // packet.payload contains raw PCM data (int16_t)
        if (packet.payload.size() >= 2) {
            size_t num_samples = packet.payload.size() / sizeof(int16_t);
            std::vector<int16_t> pcm_data(num_samples);
            memcpy(pcm_data.data(), packet.payload.data(), packet.payload.size());
            
            // Check if sample rate matches, if not, perform simple resampling
            if (packet.sample_rate != codec->output_sample_rate()) {
                // Thu set output sample rate theo packet.sample_rate truoc khi resample
                // de tranh distortion khi resample qua nhieu
                if (packet.sample_rate > 0 && packet.sample_rate <= 192000 &&
                    codec->SetOutputSampleRate(packet.sample_rate)) {
                    ESP_LOGI(TAG, "Set output sample rate to packet rate: %d Hz", packet.sample_rate);
                }
                
                // Validate sample rate parameters
                if (packet.sample_rate <= 0 || codec->output_sample_rate() <= 0) {
                    ESP_LOGE(TAG, "Invalid sample rates: %d -> %d", 
                            packet.sample_rate, codec->output_sample_rate());
                    return;
                }
                
                std::vector<int16_t> resampled;
                
                if (packet.sample_rate > codec->output_sample_rate()) {
                    ESP_LOGI(TAG, "Music playback: Switching sample rate from %d Hz to %d Hz", 
                        codec->output_sample_rate(), packet.sample_rate);

                    // Try to dynamically switch sample rate
                    if (codec->SetOutputSampleRate(packet.sample_rate)) {
                        ESP_LOGI(TAG, "Successfully switched to music playback sample rate: %d Hz", packet.sample_rate);
                    } else {
                        ESP_LOGW(TAG, "Cannot switch sample rate, continue using current sample rate: %d Hz", codec->output_sample_rate());
                    }
                } else {
                    // Upsampling: linear interpolation
                    float upsample_ratio = codec->output_sample_rate() / static_cast<float>(packet.sample_rate);
                    size_t expected_size = static_cast<size_t>(pcm_data.size() * upsample_ratio + 0.5f);
                    resampled.reserve(expected_size);
                    
                    for (size_t i = 0; i < pcm_data.size(); ++i) {
                        // Add original sample
                        resampled.push_back(pcm_data[i]);
                        
                        // Calculate number of samples to interpolate
                        int interpolation_count = static_cast<int>(upsample_ratio) - 1;
                        if (interpolation_count > 0 && i + 1 < pcm_data.size()) {
                            int16_t current = pcm_data[i];
                            int16_t next = pcm_data[i + 1];
                            for (int j = 1; j <= interpolation_count; ++j) {
                                float t = static_cast<float>(j) / (interpolation_count + 1);
                                int16_t interpolated = static_cast<int16_t>(current + (next - current) * t);
                                resampled.push_back(interpolated);
                            }
                        } else if (interpolation_count > 0) {
                            // For the last sample, simply repeat it
                            for (int j = 1; j <= interpolation_count; ++j) {
                                resampled.push_back(pcm_data[i]);
                            }
                        }
                    }
                    
                    ESP_LOGI(TAG, "Upsampled %d -> %d samples (ratio: %.2f)", 
                            pcm_data.size(), resampled.size(), upsample_ratio);
                }
                
                pcm_data = std::move(resampled);
            }
            
            // Ensure audio output is enabled
            if (!codec->output_enabled()) {
                ESP_LOGW(TAG, "%s Enabling audio output for music playback", __func__);
                codec->EnableOutput(true);
            }
            
            // Send PCM data to audio codec
            codec->OutputData(pcm_data);
            
            audio_service_.UpdateOutputTimestamp();
        }
    }
}

void Application::PlaySound(const std::string_view& sound) {
    audio_service_.PlaySound(sound);
}

/* ==================================================================
 * Media Player API Implementations
 * ================================================================== */

bool Application::PlayMusic(const std::string& song_name, const std::string& artist_name) {
    if (!music_) {
        ESP_LOGW(TAG, "Music module not available");
        return false;
    }

    // Stop other media before playing music
    StopOtherMedia(MediaComponent::kMusic);

    // Ensure device is idle before starting playback
    EnsureIdleForMedia();

    ESP_LOGI(TAG, "PlayMusic: song='%s' artist='%s'", song_name.c_str(), artist_name.c_str());

    /* 1) Server nhac rieng (/stream_pcm) — CHI khi nguoi dung da cau hinh.
     * Mac dinh DEFAULT_MUSIC_URL (xiaozhishop.xyz:5005) da chet tu 12/2026
     * (timeout), nen khong goi de khoi treo 15-30 s truoc khi phat. */
    Settings settings("wifi", false);
    if (!settings.GetString("music_url").empty() &&
        music_->Download(song_name, artist_name)) {
        ESP_LOGI(TAG, "PlayMusic: server nhac -> %s", music_->GetDownloadResult().c_str());
        return true;
    }

    /* 2) Nguon nhac mien phi (Deezer public API, khong can key/server).
     * Gioi han cua API mien phi: moi bai chi 30 giay. */
    FreeMusic::Track track;
    const bool any_song = FreeMusic::IsAnySongRequest(song_name);
    std::string query = song_name;
    if (!any_song && !artist_name.empty()) {
        query += " " + artist_name;
    }
    bool found = any_song ? FreeMusic::Random(track) : FreeMusic::Search(query, track);
    if (!found && !any_song) {
        /* Khong tim thay dung ten bai -> van phat mot bai bat ky, con hon
         * tra loi "khong phat duoc". */
        ESP_LOGW(TAG, "PlayMusic: khong tim thay '%s' -> phat bai bat ky", song_name.c_str());
        found = FreeMusic::Random(track);
    }
    if (found && music_->StartStreaming(track.url)) {
        ESP_LOGI(TAG, "PlayMusic: Deezer 30s '%s - %s'", track.title.c_str(), track.artist.c_str());
        web_console::Notify("Nhac (Deezer, 30 giay): " + track.title + " - " + track.artist);
        return true;
    }

    ESP_LOGE(TAG, "PlayMusic: khong co nguon nhac nao phat duoc");
    return false;
}

bool Application::PlayRadio(const std::string& station_name) {
    if (!radio_) {
        ESP_LOGW(TAG, "Radio module not available");
        return false;
    }

    // Stop other media before playing radio
    StopOtherMedia(MediaComponent::kRadio);

    // Ensure device is idle before starting playback
    EnsureIdleForMedia();

    ESP_LOGI(TAG, "PlayRadio: station='%s'", station_name.c_str());
    return radio_->PlayStation(station_name);
}

bool Application::PlayRadioUrl(const std::string& url, const std::string& station_name) {
    if (!radio_) {
        ESP_LOGW(TAG, "Radio module not available");
        return false;
    }

    // Stop other media before playing radio URL
    StopOtherMedia(MediaComponent::kRadio);

    // Ensure device is idle before starting playback
    EnsureIdleForMedia();

    ESP_LOGI(TAG, "PlayRadioUrl: url='%s' name='%s'", url.c_str(), station_name.c_str());
    return radio_->PlayUrl(url, station_name);
}

void Application::StopAllMedia() {
    ESP_LOGI(TAG, "StopAllMedia");
    StopOtherMedia();
}

bool Application::IsMediaPlaying() const {
    if (music_ && music_->IsPlaying()) return true;
    if (radio_ && radio_->IsPlaying()) return true;
    return false;
}

/* ------------------------------------------------------------------
 * EnsureIdleForMedia — transition device to idle before media playback
 *
 * Keeps media components fully decoupled from Application state
 * management. Media players can call this function to ensure the 
 * device is in the correct state for playback without needing to know 
 * the details of the state machine.
 * ------------------------------------------------------------------ */
bool Application::EnsureIdleForMedia() {
    DeviceState ds = device_state_;

    // Already idle or in a non-interactive state — good to go
    if (ds == kDeviceStateIdle || ds == kDeviceStateUnknown) {
        return true;
    }

    // Only transition from Listening / Speaking to Idle
    if (ds != kDeviceStateListening && ds != kDeviceStateSpeaking) {
        ESP_LOGW(TAG, "EnsureIdleForMedia: unexpected state %s, forcing idle",
                 STATE_STRINGS[ds]);
        SetDeviceState(kDeviceStateIdle);
        return true;
    }

    // Toggle chat to end the conversation and return to idle
    constexpr int kMaxRetries = 10;
    constexpr int kRetryDelayMs = 200;
    for (int i = 0; i < kMaxRetries; ++i) {
        ToggleChatState();
        vTaskDelay(pdMS_TO_TICKS(kRetryDelayMs));
        ds = device_state_;
        if (ds == kDeviceStateIdle) {
            ESP_LOGI(TAG, "EnsureIdleForMedia: entered idle after %d toggle(s)", i + 1);
            return true;
        }
    }

    ESP_LOGW(TAG, "EnsureIdleForMedia: timeout — forcing idle");
    SetDeviceState(kDeviceStateIdle);
    return true;
}

/* ------------------------------------------------------------------
 * StopOtherMedia — centralized media teardown
 * ------------------------------------------------------------------ */
void Application::StopOtherMedia(MediaComponent except) {
    if (except != MediaComponent::kMusic && music_ && music_->IsPlaying()) {
        ESP_LOGI(TAG, "StopOtherMedia: stopping music");
        music_->StopStreaming();
    }
    if (except != MediaComponent::kRadio && radio_ && radio_->IsPlaying()) {
        ESP_LOGI(TAG, "StopOtherMedia: stopping radio");
        radio_->Stop();
    }
}

/* Nhac PAUSE (khong stop) suot luot tro chuyen: AudioStreamPlayer::PauseStream
 * chan PlayLoop -> PCM ngung day vao codec -> stream Opus toi WROOM tam dung
 * theo idle-timeout, resume lai dung cho cu. Radio khong pause: stream live
 * resume sau hang chuc giay se phat audio cu -> van StopOtherMedia(). */
void Application::PauseMusicForVoice() {
    if (music_paused_for_voice_ || music_ == nullptr) {
        return;
    }
    if (music_->IsPlaying() && !music_->IsPaused()) {
        music_->PauseStream();
        music_paused_for_voice_ = true;
        ESP_LOGI(TAG, "Music paused for voice (resume when back to idle)");
    }
}

void Application::ResumeMusicAfterVoice() {
    if (!music_paused_for_voice_) {
        return;
    }
    /* Radio dang phat (user doi sang radio trong luc tro chuyen): KHONG
     * resume nhac. Neu resume, hai nguon cung day PCM vao S3PcmStreamer ->
     * tron tieng + giat. */
    if (radio_ != nullptr && radio_->IsPlaying()) {
        music_paused_for_voice_ = false;
        ESP_LOGI(TAG, "Music not resumed: radio is playing");
        return;
    }
    music_paused_for_voice_ = false;
    /* ResumeStream tu kiem tra is_playing_: neu user da stop/het bai trong
     * luc tro chuyen thi khong bat lai nham. */
    if (music_ != nullptr) {
        music_->ResumeStream();
        ESP_LOGI(TAG, "Music resumed after voice");
    }
}

void Application::SetupAudioPlayerCallback(AudioStreamPlayer* player) {
    if (!player) return;

    player->SetPcmCallback([this](int16_t* pcm_data, int total_samples, int channels, int sample_rate) {
        audio_service_.UpdateOutputTimestamp();
    });

    player->SetStateCallback([this](AudioPlayerState /*old_state*/, AudioPlayerState new_state) {
        if (new_state == AudioPlayerState::Playing) {
            EnsureIdleForMedia();
        }
    });
}

/* ==================================================================
 * Component Initializers
 * ================================================================== */

bool Application::InitMusic() {
    music_ = new Esp32Music();
    if (!music_) {
        ESP_LOGE(TAG, "InitMusic: allocation failed");
        return false;
    }

    auto codec = Board::GetInstance().GetAudioCodec();
    music_->Initialize(codec);
    SetupAudioPlayerCallback(music_);

    McpFeatureTools::RegisterMusicTools(music_);
    ESP_LOGI(TAG, "InitMusic: online music player ready");
    return true;
}

bool Application::InitRadio() {
    radio_ = new Esp32Radio();
    if (!radio_) {
        ESP_LOGE(TAG, "InitRadio: allocation failed");
        return false;
    }

    auto codec = Board::GetInstance().GetAudioCodec();
    radio_->Initialize(codec);
    SetupAudioPlayerCallback(radio_);

    McpFeatureTools::RegisterRadioTools(radio_);
    ESP_LOGI(TAG, "InitRadio: internet radio player ready");
    return true;
}
