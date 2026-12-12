#include "board.h"
#include "wifi_board.h"
#include "system_info.h"
#include "settings.h"
#include "display/display.h"
#include "assets/lang_config.h"

#include <esp_log.h>
#include <esp_ota_ops.h>
#include <esp_chip_info.h>
#include <esp_random.h>
#include <esp_sleep.h>

#include "application.h"
#include "codecs/selectable_audio_codec.h"
#include "button.h"
#include "led/single_led.h"
#include "system_reset.h"
#include "lamp_controller.h"
#include "config.h"
#include "power_save_timer.h"
#include "power_manager.h"

#define TAG "Board"

Board::Board() {
    Settings settings("board", true);
    uuid_ = settings.GetString("uuid");
    if (uuid_.empty()) {
        uuid_ = GenerateUuid();
        settings.SetString("uuid", uuid_);
    }
    ESP_LOGI(TAG, "UUID=%s SKU=%s", uuid_.c_str(), BOARD_NAME);
}

Board::~Board() {}		

std::string Board::GenerateUuid() {
    // UUID v4 requires 16 bytes of random data
    uint8_t uuid[16];
    
    // Use ESP32's hardware random number generator
    esp_fill_random(uuid, sizeof(uuid));
    
    // Set version (version 4) and variant bits
    uuid[6] = (uuid[6] & 0x0F) | 0x40;    // Version 4
    uuid[8] = (uuid[8] & 0x3F) | 0x80;    // Variant 1
    
    // Convert bytes to standard UUID string format
    char uuid_str[37];
    snprintf(uuid_str, sizeof(uuid_str),
        "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
        uuid[0], uuid[1], uuid[2], uuid[3],
        uuid[4], uuid[5], uuid[6], uuid[7],
        uuid[8], uuid[9], uuid[10], uuid[11],
        uuid[12], uuid[13], uuid[14], uuid[15]);
    
    return std::string(uuid_str);
}

bool Board::GetBatteryLevel(int &level, bool& charging, bool& discharging) {
    return false;
}

bool Board::GetTemperature(float& esp32temp){
    return false;
}

Display* Board::GetDisplay() {
    static NoDisplay display;
    return &display;
}

Camera* Board::GetCamera() {
    return nullptr;
}

Led* Board::GetLed() {
    static NoLed led;
    return &led;
}

std::string Board::GetSystemInfoJson() {
    /* 
        {
            "version": 2,
            "flash_size": 4194304,
            "psram_size": 0,
            "minimum_free_heap_size": 123456,
            "mac_address": "00:00:00:00:00:00",
            "uuid": "00000000-0000-0000-0000-000000000000",
            "chip_model_name": "esp32s3",
            "chip_info": {
                "model": 1,
                "cores": 2,
                "revision": 0,
                "features": 0
            },
            "application": {
                "name": "my-app",
                "version": "1.0.0",
                "compile_time": "2021-01-01T00:00:00Z"
                "idf_version": "4.2-dev"
                "elf_sha256": ""
            },
            "partition_table": [
                "app": {
                    "label": "app",
                    "type": 1,
                    "subtype": 2,
                    "address": 0x10000,
                    "size": 0x100000
                }
            ],
            "ota": {
                "label": "ota_0"
            },
            "board": {
                ...
            }
        }
    */
    std::string json = R"({"version":2,"language":")" + std::string(Lang::CODE) + R"(",)";
    json += R"("flash_size":)" + std::to_string(SystemInfo::GetFlashSize()) + R"(,)";
    json += R"("minimum_free_heap_size":")" + std::to_string(SystemInfo::GetMinimumFreeHeapSize()) + R"(",)";
    json += R"("mac_address":")" + SystemInfo::GetMacAddress() + R"(",)";
    json += R"("uuid":")" + uuid_ + R"(",)";
    json += R"("chip_model_name":")" + SystemInfo::GetChipModelName() + R"(",)";

    esp_chip_info_t chip_info;
    esp_chip_info(&chip_info);
    json += R"("chip_info":{)";
    json += R"("model":)" + std::to_string(chip_info.model) + R"(,)";
    json += R"("cores":)" + std::to_string(chip_info.cores) + R"(,)";
    json += R"("revision":)" + std::to_string(chip_info.revision) + R"(,)";
    json += R"("features":)" + std::to_string(chip_info.features) + R"(},)";

    auto app_desc = esp_app_get_description();
    json += R"("application":{)";
    json += R"("name":")" + std::string(app_desc->project_name) + R"(",)";
    json += R"("version":")" + std::string(app_desc->version) + R"(",)";
    json += R"("compile_time":")" + std::string(app_desc->date) + R"(T)" + std::string(app_desc->time) + R"(Z",)";
    json += R"("idf_version":")" + std::string(app_desc->idf_ver) + R"(",)";
    char sha256_str[65];
    for (int i = 0; i < 32; i++) {
        snprintf(sha256_str + i * 2, sizeof(sha256_str) - i * 2, "%02x", app_desc->app_elf_sha256[i]);
    }
    json += R"("elf_sha256":")" + std::string(sha256_str) + R"(")";
    json += R"(},)";

    json += R"("partition_table": [)";
    esp_partition_iterator_t it = esp_partition_find(ESP_PARTITION_TYPE_ANY, ESP_PARTITION_SUBTYPE_ANY, NULL);
    while (it) {
        const esp_partition_t *partition = esp_partition_get(it);
        json += R"({)";
        json += R"("label":")" + std::string(partition->label) + R"(",)";
        json += R"("type":)" + std::to_string(partition->type) + R"(,)";
        json += R"("subtype":)" + std::to_string(partition->subtype) + R"(,)";
        json += R"("address":)" + std::to_string(partition->address) + R"(,)";
        json += R"("size":)" + std::to_string(partition->size) + R"(},)";;
        it = esp_partition_next(it);
    }
    json.pop_back(); // Remove the last comma
    json += R"(],)";

    json += R"("ota":{)";
    auto ota_partition = esp_ota_get_running_partition();
    json += R"("label":")" + std::string(ota_partition->label) + R"(")";
    json += R"(},)";

    // Append display info
    auto display = GetDisplay();
    if (display) {
        json += R"("display":{)";
        // Assume it's a color display by default (without RTTI we can't safely check)
        json += R"("monochrome":)" + std::string("false") + R"(,)";
        json += R"("width":)" + std::to_string(display->width()) + R"(,)";
        json += R"("height":)" + std::to_string(display->height()) + R"(,)";
        json.pop_back(); // Remove the last comma
    }
    json += R"(},)";

    json += R"("board":)" + GetBoardJson();

    // Close the JSON object
    json += R"(})";
    return json;
}
/* ------------------------------------------------------------------ */
/*  Board implementation: Xiaozhi AI IoT Vietnam ES3N28P              */
/*  (ten file cu: xiaozhi_ai_iot_vietnam_es3n28p_lcd_2.8.cc — LCD khong */
/*   con dung, GetDisplay() tra NoDisplay)                            */
/* ------------------------------------------------------------------ */

class XiaozhiAIIoTEs3n28p : public WifiBoard {
 private:
  Button boot_button_;
  NoDisplay no_display_;
  PowerSaveTimer* power_save_timer_;
  PowerManager* power_manager_;

  void InitializePowerManager() {
    power_manager_ = new PowerManager(CHARGING_DETECTION_GPIO);
    power_manager_->OnChargingStatusChanged([this](bool is_charging) {
      if (is_charging) {
        power_save_timer_->SetEnabled(false);
      } else {
        power_save_timer_->SetEnabled(true);
      }
    });
  }

  void InitializePowerSaveTimer() {
    power_save_timer_ = new PowerSaveTimer(-1, SECONDS_TO_SLEEP_MODE, SECONDS_TO_SHUTDOWN);
    power_save_timer_->OnEnterSleepMode([this]() {
        GetDisplay()->SetPowerSaveMode(true);
    });
    power_save_timer_->OnExitSleepMode([this]() {
        GetDisplay()->SetPowerSaveMode(false);
    });
    power_save_timer_->OnShutdownRequest([this]() {
        ESP_LOGI(TAG, "Shutting down");
        vTaskDelay(pdMS_TO_TICKS(100));
        esp_deep_sleep_start();
    });
    power_save_timer_->SetEnabled(true);
  }

  void InitializeButtons() {
    boot_button_.OnMultipleClick([this]() {
        ResetWifiConfiguration();
    }, 5);

    boot_button_.OnClick([this]() {
      Application::GetInstance().ToggleChatState();
    });
  }

  void InitializeTools() {
    static LampController lamp(BUILTIN_LED_GPIO);
  }

 public:
  XiaozhiAIIoTEs3n28p(): boot_button_(BOOT_BUTTON_GPIO)
  {
    InitializePowerManager();
    InitializePowerSaveTimer();
    InitializeButtons();
    InitializeTools();
  }

  virtual Led *GetLed() override {
    static SingleLed led(BUILTIN_LED_GPIO);
    return &led;
  }

  virtual AudioCodec* GetAudioCodec() override {
    /* Kien truc chon dong: 1 SelectableAudioCodec duy nhat, input_type/
     * output_type doi bang duoc bang lenh UART (uart | mic | wroom | spk),
     * gia tri luu trong NVS "audio". Mac dinh lay tu Kconfig. */
    static SelectableAudioCodec audio_codec(
        AUDIO_INPUT_SAMPLE_RATE, AUDIO_OUTPUT_SAMPLE_RATE,
        SelectableAudioCodec::Pins{
            /* Bus mic INMP441 - I2S0 RX (GPIO5/7/6) */
            .bclk     = INMP441_I2S_BCLK,
            .ws       = INMP441_I2S_WS,
            .din      = INMP441_I2S_DIN,
            .dout     = GPIO_NUM_NC,          /* khong dung: xem spk_dout */
            /* Bus loa MAX98357 - I2S1 TX (GPIO38/39/40), tach khoi mic */
            .spk_bclk = MAX98357_I2S_BCLK,
            .spk_ws   = MAX98357_I2S_WS,
            .spk_dout = MAX98357_I2S_DOUT,
            .amp_sd   = MAX98357_SD_MODE_PIN, /* GPIO1: shutdown amp */
        });
    return &audio_codec;
  }

  /* LCD 2.8" (ILI9341 + touch FT6236) khong duoc su dung tren san pham nay:
   * tra ve NoDisplay (no-op), moi call site dung Display* van an toan. */
  virtual Display *GetDisplay() override { return &no_display_; }

  virtual bool GetBatteryLevel(int& level, bool& charging, bool& discharging) override {
    static bool last_discharging = false;
    charging = power_manager_->IsCharging();
    discharging = power_manager_->IsDischarging();
    if (discharging != last_discharging) {
      power_save_timer_->SetEnabled(discharging);
      last_discharging = discharging;
    }
    level = power_manager_->GetBatteryLevel();
    return true;
  }

  virtual bool GetTemperature(float& esp32temp)  override {
    esp32temp = power_manager_->GetTemperature();
    return true;
  }

  virtual void SetPowerSaveMode(bool enabled) override {
    if (!enabled) {
        power_save_timer_->WakeUp();
    }
    WifiBoard::SetPowerSaveMode(enabled);
  }
};

DECLARE_BOARD(XiaozhiAIIoTEs3n28p);
