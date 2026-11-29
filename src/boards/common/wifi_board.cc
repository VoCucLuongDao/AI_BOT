#include "wifi_board.h"

#include "audio_codec.h"
#include "display.h"
#include "system_info.h"
#include "assets/lang_config.h"

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <esp_network.h>
#include <esp_log.h>

#include <font_awesome.h>
#include <wifi_station.h>
#include <ssid_manager.h>
#include <esp_system.h>
#include "wifi_utils.h"

static const char *TAG = "WifiBoard";

WifiBoard::WifiBoard() = default;

std::string WifiBoard::GetBoardType() {
    return "wifi";
}

void WifiBoard::StartNetwork() {
    /* Khong con che do AP cau hinh (TienHuyIoT-XXXX): WiFi duoc cai dat qua
     * console 'wifi <ssid> <password>'. Station van chay nen va tu connect
     * khi AP da luu xuat hien lai. */
    auto display = Board::GetInstance().GetDisplay();
    auto& wifi_station = WifiStation::GetInstance();
    display->ShowNotification(Lang::Strings::SCANNING_WIFI, 30000);
    wifi_station.Start();

    auto& ssid_manager = SsidManager::GetInstance();
    if (ssid_manager.GetSsidList().empty()) {
        ESP_LOGW(TAG, "Chua co WiFi nao duoc luu - dung console 'wifi <ssid> <password>' de cau hinh");
        display->ShowNotification("No WiFi - console: wifi <ssid> <password>", 0);
        return;
    }

    // Try to connect to WiFi; on timeout the station keeps scanning in the
    // background and retries the saved SSIDs on its own.
    if (!wifi_station.WaitForConnected(60 * 1000)) {
        ESP_LOGW(TAG, "WiFi chua ket noi sau 60s - station van tiep tuc scan/retry");
        return;
    }

    const std::string& ssid = wifi_station.GetSsid();
    std::string notification = Lang::Strings::CONNECTED_TO;
    notification += ssid;
    display->ShowNotification(notification.c_str(), 30000);

    const std::string ip_address = wifi_station.GetIpAddress();
    ESP_LOGI(TAG, "WiFi connected successfully - SSID: %s, IP Address: %s",
             ssid.c_str(), ip_address.c_str());
}

NetworkInterface* WifiBoard::GetNetwork() {
    static EspNetwork network;
    return &network;
}

const char* WifiBoard::GetNetworkStateIcon() {
    auto& wifi_station = WifiStation::GetInstance();
    if (!wifi_station.IsConnected()) {
        return FONT_AWESOME_WIFI_SLASH;
    }
    wifi_ap_record_t ap_info;
    if (!WifiStaGetApInfo(&ap_info)) {
        return FONT_AWESOME_WIFI_SLASH;
    }
    int8_t rssi = ap_info.rssi;
    if (rssi >= -60) {
        return FONT_AWESOME_WIFI;
    } else if (rssi >= -70) {
        return FONT_AWESOME_WIFI_FAIR;
    } else {
        return FONT_AWESOME_WIFI_WEAK;
    }
}

std::string WifiBoard::GetBoardJson() {
    // Set the board type for OTA
    auto& wifi_station = WifiStation::GetInstance();
    std::string board_json = R"({)";
    board_json += R"("type":")" + std::string(BOARD_TYPE) + R"(",)";
    board_json += R"("name":")" + std::string(BOARD_NAME) + R"(",)";
    {
        board_json += R"("ssid":")" + wifi_station.GetSsid() + R"(",)";
        wifi_ap_record_t ap_info;
        if (WifiStaGetApInfo(&ap_info)) {
            board_json += R"("rssi":)" + std::to_string(ap_info.rssi) + R"(,)";
            board_json += R"("channel":)" + std::to_string(ap_info.primary) + R"(,)";
        }
        board_json += R"("ip":")" + wifi_station.GetIpAddress() + R"(",)";
    }
    board_json += R"("mac":")" + SystemInfo::GetMacAddress() + R"(")";
    board_json += R"(})";
    return board_json;
}

void WifiBoard::SetPowerSaveMode(bool enabled) {
    auto& wifi_station = WifiStation::GetInstance();
    wifi_station.SetPowerSaveMode(enabled);
}

void WifiBoard::ResetWifiConfiguration() {
    /* Khong con AP provisioning: nut BOOT nhieu lan = xoa WiFi da luu roi
     * reboot, user cai lai bang console 'wifi <ssid> <password>'. */
    SsidManager::GetInstance().Clear();
    GetDisplay()->ShowNotification("Xoa WiFi da luu - khoi dong lai", 2000);
    vTaskDelay(pdMS_TO_TICKS(1000));
    esp_restart();
}

std::string WifiBoard::GetDeviceStatusJson() {
    /*
     * 返回设备状态JSON
     * 
     * 返回的JSON结构如下：
     * {
     *     "audio_speaker": {
     *         "volume": 70
     *     },
     *     "screen": {
     *         "brightness": 100,
     *         "theme": "light"
     *     },
     *     "battery": {
     *         "level": 50,
     *         "charging": true
     *     },
     *     "network": {
     *         "type": "wifi",
     *         "ssid": "Xiaozhi",
     *         "rssi": -60
     *     },
     *     "chip": {
     *         "temperature": 25
     *     }
     * }
     */
    auto& board = Board::GetInstance();
    auto root = cJSON_CreateObject();

    // Audio speaker
    auto audio_speaker = cJSON_CreateObject();
    auto audio_codec = board.GetAudioCodec();
    if (audio_codec) {
        cJSON_AddNumberToObject(audio_speaker, "volume", audio_codec->output_volume());
    }
    cJSON_AddItemToObject(root, "audio_speaker", audio_speaker);

    // Screen brightness
    auto backlight = board.GetBacklight();
    auto screen = cJSON_CreateObject();
    if (backlight) {
        cJSON_AddNumberToObject(screen, "brightness", backlight->brightness());
    }
    auto display = board.GetDisplay();
    if (display && display->height() > 64) { // For LCD display only
        auto theme = display->GetTheme();
        if (theme != nullptr) {
            cJSON_AddStringToObject(screen, "theme", theme->name().c_str());
        }
    }
    cJSON_AddItemToObject(root, "screen", screen);

    // Battery
    int battery_level = 0;
    bool charging = false;
    bool discharging = false;
    if (board.GetBatteryLevel(battery_level, charging, discharging)) {
        cJSON* battery = cJSON_CreateObject();
        cJSON_AddNumberToObject(battery, "level", battery_level);
        cJSON_AddBoolToObject(battery, "charging", charging);
        cJSON_AddItemToObject(root, "battery", battery);
    }

    // Network
    auto network = cJSON_CreateObject();
    auto& wifi_station = WifiStation::GetInstance();
    cJSON_AddStringToObject(network, "type", "wifi");
    cJSON_AddStringToObject(network, "ssid", wifi_station.GetSsid().c_str());
    wifi_ap_record_t ap_info;
    int rssi = WifiStaGetApInfo(&ap_info) ? ap_info.rssi : -127;
    if (rssi >= -60) {
        cJSON_AddStringToObject(network, "signal", "strong");
    } else if (rssi >= -70) {
        cJSON_AddStringToObject(network, "signal", "medium");
    } else {
        cJSON_AddStringToObject(network, "signal", "weak");
    }
    cJSON_AddItemToObject(root, "network", network);

    // Chip
    float esp32temp = 0.0f;
    if (board.GetTemperature(esp32temp)) {
        auto chip = cJSON_CreateObject();
        cJSON_AddNumberToObject(chip, "temperature", esp32temp);
        cJSON_AddItemToObject(root, "chip", chip);
    }

    auto json_str = cJSON_PrintUnformatted(root);
    std::string json(json_str);
    cJSON_free(json_str);
    cJSON_Delete(root);
    return json;
}
