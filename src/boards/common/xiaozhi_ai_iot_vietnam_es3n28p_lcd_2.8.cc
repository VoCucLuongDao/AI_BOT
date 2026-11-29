#include <esp_log.h>
#include <esp_sleep.h>
#include "application.h"
#include "codecs/selectable_audio_codec.h"
#include "button.h"
#include "led/single_led.h"
#include "assets/lang_config.h"
#include "system_reset.h"
#include "wifi_board.h"
#include "lamp_controller.h"
#include "config.h"
#include "power_save_timer.h"
#include "power_manager.h"
#ifdef CONFIG_SD_CARD_MMC_INTERFACE
#include "sdmmc.h"
#elif defined(CONFIG_SD_CARD_SPI_INTERFACE)
#include "sdspi.h"
#endif

#define TAG "XiaozhiAIIoTEs3n28p"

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
        GetBacklight()->SetBrightness(1);
    });
    power_save_timer_->OnExitSleepMode([this]() {
        GetDisplay()->SetPowerSaveMode(false);
        GetBacklight()->RestoreBrightness();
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
            .bclk   = INMP441_I2S_BCLK,   /* GPIO5: BCLK chung mic+loa */
            .ws     = INMP441_I2S_WS,     /* GPIO7: WS  chung mic+loa */
            .din    = INMP441_I2S_DIN,    /* GPIO6: mic INMP441 */
            .dout   = MAX98357_I2S_DOUT,  /* GPIO8: MAX98357 */
            .amp_sd = MAX98357_SD_MODE_PIN, /* GPIO1: shutdown amp */
        });
    return &audio_codec;
  }

  /* LCD 2.8" (ILI9341 + touch FT6236) khong duoc su dung tren san pham nay:
   * tra ve NoDisplay (no-op), moi call site dung Display* van an toan. */
  virtual Display *GetDisplay() override { return &no_display_; }

  virtual Backlight *GetBacklight() override {
    static PwmBacklight backlight(DISPLAY_BACKLIGHT_PIN,
                                  DISPLAY_BACKLIGHT_OUTPUT_INVERT);
    return &backlight;
  }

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

#ifdef CONFIG_SD_CARD_MMC_INTERFACE
    virtual SdCard* GetSdCard() override {
#ifdef CARD_SDMMC_BUS_WIDTH_4BIT
        static SdMMC sdmmc(CARD_SDMMC_CLK_GPIO,
                           CARD_SDMMC_CMD_GPIO,
                           CARD_SDMMC_D0_GPIO,
                           CARD_SDMMC_D1_GPIO,
                           CARD_SDMMC_D2_GPIO,
                           CARD_SDMMC_D3_GPIO);
#else
        static SdMMC sdmmc(CARD_SDMMC_CLK_GPIO,
                           CARD_SDMMC_CMD_GPIO,
                           CARD_SDMMC_D0_GPIO);
#endif
        return &sdmmc;
    }
#endif
#ifdef CONFIG_SD_CARD_SPI_INTERFACE
    virtual SdCard* GetSdCard() override {
        static SdSPI sdspi(CARD_SPI_MISO_GPIO,
                           CARD_SPI_MOSI_GPIO,
                           CARD_SPI_SCLK_GPIO,
                           CARD_SPI_CS_GPIO);
        return &sdspi;
    }
#endif

};

DECLARE_BOARD(XiaozhiAIIoTEs3n28p);
