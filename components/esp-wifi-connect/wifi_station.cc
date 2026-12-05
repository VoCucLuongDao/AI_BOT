#include "wifi_station.h"
#include <cstdio>
#include <cstring>
#include <algorithm>

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/event_groups.h>
#include <esp_log.h>
#include <esp_wifi.h>
#include <nvs.h>
#include "nvs_flash.h"
#include <esp_netif.h>
#include <esp_system.h>
#include "ssid_manager.h"

#define TAG "WifiStation"
#define WIFI_EVENT_CONNECTED BIT0
#define MAX_RECONNECT_COUNT 5
/* So lan tu thu lai trong TryConnect() khi auth that bai ngay lap tuc.
 * Doi kenh AP (CSA) de theo router moi lam auth rot truoc khi kip assoc. */
#define TEST_CONNECT_MAX_RETRY 4

WifiStation& WifiStation::GetInstance() {
    static WifiStation instance;
    return instance;
}

WifiStation::WifiStation() {
    // Create the event group
    event_group_ = xEventGroupCreate();

    // 读取配置
    nvs_handle_t nvs;
    esp_err_t err = nvs_open("wifi", NVS_READONLY, &nvs);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to open NVS: %d", err);
    }
    err = nvs_get_i8(nvs, "max_tx_power", &max_tx_power_);
    if (err != ESP_OK) {
        max_tx_power_ = 0;
    }
    err = nvs_get_u8(nvs, "remember_bssid", &remember_bssid_);
    if (err != ESP_OK) {
        remember_bssid_ = 0;
    }
    nvs_close(nvs);
}

WifiStation::~WifiStation() {
    vEventGroupDelete(event_group_);
}

void WifiStation::AddAuth(const std::string &&ssid, const std::string &&password) {
    auto& ssid_manager = SsidManager::GetInstance();
    ssid_manager.AddSsid(ssid, password);
}

void WifiStation::Stop() {
    if (timer_handle_ != nullptr) {
        esp_timer_stop(timer_handle_);
        esp_timer_delete(timer_handle_);
        timer_handle_ = nullptr;
    }
    if (retry_timer_ != nullptr) {
        esp_timer_stop(retry_timer_);
        esp_timer_delete(retry_timer_);
        retry_timer_ = nullptr;
    }

    esp_wifi_scan_stop();
    
    // 取消注册事件处理程序
    if (instance_any_id_ != nullptr) {
        ESP_ERROR_CHECK(esp_event_handler_instance_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, instance_any_id_));
        instance_any_id_ = nullptr;
    }
    if (instance_got_ip_ != nullptr) {
        ESP_ERROR_CHECK(esp_event_handler_instance_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, instance_got_ip_));
        instance_got_ip_ = nullptr;
    }

    // Reset the WiFi stack
    ESP_ERROR_CHECK(esp_wifi_stop());
    ESP_ERROR_CHECK(esp_wifi_deinit());

    if (station_netif_ != nullptr) {
        esp_netif_destroy(station_netif_);
        station_netif_ = nullptr;
    }

    // Clear event group bits to prevent WaitForConnected from returning prematurely on restart
    xEventGroupClearBits(event_group_, WIFI_EVENT_CONNECTED);
}

void WifiStation::OnScanBegin(std::function<void()> on_scan_begin) {
    on_scan_begin_ = on_scan_begin;
}

void WifiStation::OnConnect(std::function<void(const std::string& ssid)> on_connect) {
    on_connect_ = on_connect;
}

void WifiStation::OnConnected(std::function<void(const std::string& ssid)> on_connected) {
    on_connected_ = on_connected;
}

void WifiStation::Start() {
    // Initialize the TCP/IP stack
    ESP_ERROR_CHECK(esp_netif_init());

    // Create the default event loop
    station_netif_ = esp_netif_create_default_wifi_sta();

    // Initialize the WiFi stack in station mode
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    cfg.nvs_enable = false;
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT,
                                                        ESP_EVENT_ANY_ID,
                                                        &WifiStation::WifiEventHandler,
                                                        this,
                                                        &instance_any_id_));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT,
                                                        IP_EVENT_STA_GOT_IP,
                                                        &WifiStation::IpEventHandler,
                                                        this,
                                                        &instance_got_ip_));
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_start());

    if (max_tx_power_ != 0) {
        ESP_ERROR_CHECK(esp_wifi_set_max_tx_power(max_tx_power_));
    }

    // Setup the timer to scan WiFi
    esp_timer_create_args_t timer_args = {
        .callback = [](void* arg) {
            esp_wifi_scan_start(nullptr, false);
        },
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "WiFiScanTimer",
        .skip_unhandled_events = true
    };
    ESP_ERROR_CHECK(esp_timer_create(&timer_args, &timer_handle_));

    /* Timer backoff cho auto-reconnect: retry ngay lap tuc (auth fail ->
     * disconnect -> connect -> fail...) khien radio ban lien tuc va abort
     * moi scan_start (ke ca scan thu cong) -> 0 AP. Delay 1s/lan. */
    esp_timer_create_args_t retry_args = {
        .callback = [](void* arg) {
            esp_wifi_connect();
        },
        .arg = this,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "WiFiRetry",
        .skip_unhandled_events = true
    };
    ESP_ERROR_CHECK(esp_timer_create(&retry_args, &retry_timer_));
}

bool WifiStation::WaitForConnected(int timeout_ms) {
    auto bits = xEventGroupWaitBits(event_group_, WIFI_EVENT_CONNECTED, pdFALSE, pdFALSE, timeout_ms / portTICK_PERIOD_MS);
    return (bits & WIFI_EVENT_CONNECTED) != 0;
}

void WifiStation::Suspend() {
    /* Set flag TRUOC roi moi disconnect: DISCONNECTED event phat ra se
     * bi suspend_ chan auto-reconnect. */
    suspend_ = true;
    /* Huy retry connect dang hen: neu khong no van ban esp_wifi_connect
     * giua luc scan thu cong -> abort scan -> 0 AP. */
    if (retry_timer_ != nullptr) {
        esp_timer_stop(retry_timer_);
    }
    /* Cat luon connect attempt dang chay (auth/assoc): no se abort moi
     * scan_start -> scan tra ESP_OK nhung 0 AP. Neu dang connected that
     * thi giu nguyen - ESP-IDF scan duoc khi STA connected. */
    if (!IsConnected()) {
        esp_wifi_disconnect();
    }
}

void WifiStation::Resume() {
    suspend_ = false;
    /* Dang connected thi chu ky scan von da dung - se tu chay lai khi
     * disconnect. Chua connected: kick mot scan de noi lai chain. */
    if (!IsConnected() && timer_handle_ != nullptr) {
        esp_timer_start_once(timer_handle_, 100 * 1000);
    }
}

void WifiStation::HandleScanResult() {
    /* Suspend(): bo qua hoan toan, KHONG len lich scan tiep - Resume()
     * se kick scan moi. */
    if (suspend_) {
        connect_queue_.clear();
        return;
    }
    /* Dang TryConnect() thu nghiem: bo qua ket qua scan, khong de
     * StartConnect ghi de config dang test - nhung van phai len lich
     * scan tiep theo, neu khong timer chain se dut. */
    if (test_connect_) {
        connect_queue_.clear();
        esp_timer_start_once(timer_handle_, 10 * 1000 * 1000);
        return;
    }
    uint16_t ap_num = 0;
    esp_wifi_scan_get_ap_num(&ap_num);
    wifi_ap_record_t *ap_records = (wifi_ap_record_t *)malloc(ap_num * sizeof(wifi_ap_record_t));
    if (ap_records == nullptr) {
        ESP_LOGW(TAG, "Scan done nhung khong cap phat duoc buffer (%u AP)", ap_num);
        esp_timer_start_once(timer_handle_, 10 * 1000 * 1000);
        return;
    }
    esp_wifi_scan_get_ap_records(&ap_num, ap_records);
    // sort by rssi descending
    std::sort(ap_records, ap_records + ap_num, [](const wifi_ap_record_t& a, const wifi_ap_record_t& b) {
        return a.rssi > b.rssi;
    });

    auto& ssid_manager = SsidManager::GetInstance();
    auto ssid_list = ssid_manager.GetSsidList();
    for (int i = 0; i < ap_num; i++) {
        auto ap_record = ap_records[i];
        auto it = std::find_if(ssid_list.begin(), ssid_list.end(), [ap_record](const SsidItem& item) {
            return strcmp((char *)ap_record.ssid, item.ssid.c_str()) == 0;
        });
        if (it != ssid_list.end()) {
            ESP_LOGI(TAG, "Found AP: %s, BSSID: %02x:%02x:%02x:%02x:%02x:%02x, RSSI: %d, Channel: %d, Authmode: %d",
                (char *)ap_record.ssid, 
                ap_record.bssid[0], ap_record.bssid[1], ap_record.bssid[2],
                ap_record.bssid[3], ap_record.bssid[4], ap_record.bssid[5],
                ap_record.rssi, ap_record.primary, ap_record.authmode);
            WifiApRecord record = {
                .ssid = it->ssid,
                .password = it->password,
                .channel = ap_record.primary,
                .authmode = ap_record.authmode
            };
            memcpy(record.bssid, ap_record.bssid, 6);
            connect_queue_.push_back(record);
        }
    }
    free(ap_records);

    if (connect_queue_.empty()) {
        ESP_LOGI(TAG, "Wait for next scan");
        esp_timer_start_once(timer_handle_, 10 * 1000 * 1000);
        return;
    }

    StartConnect();
}

void WifiStation::StartConnect() {
    auto ap_record = connect_queue_.front();
    connect_queue_.erase(connect_queue_.begin());
    ssid_ = ap_record.ssid;
    password_ = ap_record.password;

    if (on_connect_) {
        on_connect_(ssid_);
    }

    wifi_config_t wifi_config;
    bzero(&wifi_config, sizeof(wifi_config));
    strcpy((char *)wifi_config.sta.ssid, ap_record.ssid.c_str());
    strcpy((char *)wifi_config.sta.password, ap_record.password.c_str());
    if (remember_bssid_) {
        wifi_config.sta.channel = ap_record.channel;
        memcpy(wifi_config.sta.bssid, ap_record.bssid, 6);
        wifi_config.sta.bssid_set = true;
    }
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));

    reconnect_count_ = 0;
    ESP_ERROR_CHECK(esp_wifi_connect());
}

int8_t WifiStation::GetRssi() {
    if (!IsConnected()) return 0;  /* khong connected -> rssi = 0 */
    wifi_ap_record_t ap_info;
    ESP_ERROR_CHECK(esp_wifi_sta_get_ap_info(&ap_info));
    return ap_info.rssi;
}

uint8_t WifiStation::GetChannel() {
    // Get station info
    wifi_ap_record_t ap_info;
    ESP_ERROR_CHECK(esp_wifi_sta_get_ap_info(&ap_info));
    return ap_info.primary;
}

bool WifiStation::IsConnected() {
    return xEventGroupGetBits(event_group_) & WIFI_EVENT_CONNECTED;
}

bool WifiStation::TryConnect(const std::string& ssid, const std::string& password,
                             int timeout_ms) {
    if (ssid.empty() || ssid.size() > 32 || password.size() > 64) {
        return false;
    }

    test_connect_ = true;
    test_connect_issued_ = false;
    test_retry_ = 0;
    if (retry_timer_ != nullptr) {
        esp_timer_stop(retry_timer_);
    }
    xEventGroupClearBits(event_group_, WIFI_EVENT_CONNECTED);

    /* Phong tru STA dang tat (che do AP-only sau cm03). */
    wifi_mode_t mode;
    if (esp_wifi_get_mode(&mode) == ESP_OK && (mode & WIFI_MODE_STA) == 0) {
        esp_wifi_set_mode(static_cast<wifi_mode_t>(WIFI_MODE_AP | WIFI_MODE_STA));
        vTaskDelay(pdMS_TO_TICKS(300));
    }

    wifi_config_t wifi_config;
    bzero(&wifi_config, sizeof(wifi_config));
    strncpy(reinterpret_cast<char*>(wifi_config.sta.ssid), ssid.c_str(),
            sizeof(wifi_config.sta.ssid) - 1);
    strncpy(reinterpret_cast<char*>(wifi_config.sta.password), password.c_str(),
            sizeof(wifi_config.sta.password) - 1);

    esp_wifi_disconnect();
    esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &wifi_config);
    if (err != ESP_OK) {
        test_connect_ = false;
        return false;
    }
    test_connect_issued_ = true;
    err = esp_wifi_connect();
    if (err != ESP_OK) {
        test_connect_ = false;
        test_connect_issued_ = false;
        return false;
    }

    const bool ok = WaitForConnected(timeout_ms);

    /* Verify dung SSID: station co the dang ket noi lai mang cu. */
    wifi_ap_record_t ap_info;
    const bool right_ssid =
        ok && esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK &&
        strcmp(reinterpret_cast<const char*>(ap_info.ssid), ssid.c_str()) == 0;

    test_connect_ = false;
    test_connect_issued_ = false;
    if (!right_ssid) {
        /* Fail: chan auto-reconnect retry lai config sai vua test -
         * ep luong ve connect_queue_/scan cua cac mang da luu. */
        reconnect_count_ = MAX_RECONNECT_COUNT;
        esp_wifi_disconnect();
        return false;
    }

    /* Thanh cong: cap nhat state de callback/log dung, giong StartConnect. */
    ssid_ = ssid;
    password_ = password;
    return true;
}

bool WifiStation::StartSoftAp(const char* ssid, const char* password,
                              uint8_t channel, uint8_t max_connection) {
    if (ssid == nullptr || ssid[0] == '\0' || password == nullptr) {
        return false;
    }
    /* Idempotent: neu AP da start roi thi khong goi esp_wifi_set_config()
     * lai (config lai se restart AP -> AP_STOP/AP_START -> mat client). */
    if (soft_ap_started_) {
        return true;
    }
    if (ap_netif_ == nullptr) {
        ap_netif_ = esp_netif_create_default_wifi_ap();
        if (ap_netif_ == nullptr) {
            ESP_LOGE(TAG, "Khong tao duoc AP netif");
            return false;
        }
    }

    /* Mode la trang thai toan cuc cua driver: chi noi rong them AP bit,
     * khong ghi de STA (STA dang chay scan/connect toi router). */
    wifi_mode_t mode = WIFI_MODE_NULL;
    if (esp_wifi_get_mode(&mode) == ESP_OK && (mode & WIFI_MODE_AP) == 0) {
        const wifi_mode_t target =
            static_cast<wifi_mode_t>(mode | WIFI_MODE_AP);
        const esp_err_t err = esp_wifi_set_mode(target);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_wifi_set_mode(AP|STA): %s", esp_err_to_name(err));
            return false;
        }
    }

    wifi_config_t config{};
    std::snprintf(reinterpret_cast<char*>(config.ap.ssid),
                  sizeof(config.ap.ssid), "%s", ssid);
    std::snprintf(reinterpret_cast<char*>(config.ap.password),
                  sizeof(config.ap.password), "%s", password);
    config.ap.ssid_len = static_cast<uint8_t>(std::strlen(ssid));
    config.ap.channel = channel;
    config.ap.max_connection = max_connection;
    config.ap.authmode = WIFI_AUTH_WPA2_PSK;
    /* Tat PMF: capable=true khien AP gui SA Query dinh ky (802.11w). WROOM
     * vua stream A2DP vua decode Opus/WiFi -> doi khi miss 6 response ->
     * AP disassoc (reason 209 SA_QUERY_TIMEOUT) -> TCP rot, A2DP re.
     * Link point-to-point nay khong can protected management frames. */
    config.ap.pmf_cfg.capable = false;
    config.ap.pmf_cfg.required = false;

    const esp_err_t err = esp_wifi_set_config(WIFI_IF_AP, &config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_set_config(AP): %s", esp_err_to_name(err));
        return false;
    }
    soft_ap_started_ = true;
    ESP_LOGI(TAG, "SoftAP '%s' san sang (kenh %u, toi da %u client)",
             ssid, static_cast<unsigned>(channel),
             static_cast<unsigned>(max_connection));
    return true;
}

void WifiStation::SetPowerSaveMode(bool enabled) {
    /* AP + STA dung chung radio. Modem sleep (WIFI_PS_MIN_MODEM) lam beacon/
     * ACK cua AP tre -> client (WROOM) phai retry, va tren WROOM WiFi/BT
     * coexist co the cat ACL A2DP (loa bao "mat ket noi", reason=1 ngay sau
     * mot su kien WiFi). Board nay cap nguon USB nen khong can tiet kiem:
     * hien SoftAP thi luon WIFI_PS_NONE. */
    if (soft_ap_started_) {
        enabled = false;
    }
    ESP_ERROR_CHECK(esp_wifi_set_ps(enabled ? WIFI_PS_MIN_MODEM : WIFI_PS_NONE));
}

// Static event handler functions
void WifiStation::WifiEventHandler(void* arg, esp_event_base_t event_base, int32_t event_id, void* event_data) {
    auto* this_ = static_cast<WifiStation*>(arg);
    if (event_id == WIFI_EVENT_STA_START) {
        esp_wifi_scan_start(nullptr, false);
        if (this_->on_scan_begin_) {
            this_->on_scan_begin_();
        }
    } else if (event_id == WIFI_EVENT_SCAN_DONE) {
        this_->HandleScanResult();
    } else if (event_id == WIFI_EVENT_STA_DISCONNECTED) {
        xEventGroupClearBits(this_->event_group_, WIFI_EVENT_CONNECTED);
        if (this_->test_connect_) {
            /* TryConnect() dang thu mot mang moi. Ngay sau khi AP phai doi
             * kenh (CSA) de theo router moi, driver co the bao auth that bai
             * tuc thi ("auth -> init (0x8a0)") va KHONG tu thu lai -> neu
             * bo qua, WaitForConnected() doi het 12 s roi bao that bai du
             * lan bam sau ket noi duoc ngay. Tu thu lai vai lan o day.
             * test_connect_issued_: bo qua event cua esp_wifi_disconnect()
             * phat ra TRUOC khi kip set config moi (tranh connect lai mang cu). */
            if (this_->test_connect_issued_ &&
                this_->test_retry_ < TEST_CONNECT_MAX_RETRY) {
                auto* ev = static_cast<wifi_event_sta_disconnected_t*>(event_data);
                const unsigned reason = ev ? ev->reason : 0;
                const int attempt = this_->test_retry_ + 1;   /* volatile: tranh ++ */
                this_->test_retry_ = attempt;
                const esp_err_t ret = esp_wifi_connect();
                ESP_LOGW(TAG, "TryConnect: rot (reason %u), thu lai %d/%d -> %s",
                         reason, attempt, TEST_CONNECT_MAX_RETRY,
                         esp_err_to_name(ret));
            }
            return;
        }
        if (this_->suspend_) {
            /* Suspend() dang giu: khong auto-reconnect, khong StartConnect,
             * de ben ngoai toan quyen quyet dinh. */
            return;
        }
        if (this_->reconnect_count_ < MAX_RECONNECT_COUNT) {
            /* Backoff 1s thay vi connect ngay: giam churn radio khi pass
             * sai, va nhuong cho scan thu cong co hoi hoan thanh. */
            esp_timer_start_once(this_->retry_timer_, 1000 * 1000);
            this_->reconnect_count_ = this_->reconnect_count_ + 1;
            ESP_LOGI(TAG, "Reconnecting %s (attempt %d / %d)", this_->ssid_.c_str(), this_->reconnect_count_, MAX_RECONNECT_COUNT);
            return;
        }

        if (!this_->connect_queue_.empty()) {
            this_->StartConnect();
            return;
        }
        
        ESP_LOGI(TAG, "No more AP to connect, wait for next scan");
        esp_timer_start_once(this_->timer_handle_, 10 * 1000 * 1000);
    } else if (event_id == WIFI_EVENT_STA_CONNECTED) {
    }
}

void WifiStation::IpEventHandler(void* arg, esp_event_base_t event_base, int32_t event_id, void* event_data) {
    auto* this_ = static_cast<WifiStation*>(arg);
    auto* event = static_cast<ip_event_got_ip_t*>(event_data);

    char ip_address[16];
    esp_ip4addr_ntoa(&event->ip_info.ip, ip_address, sizeof(ip_address));
    this_->ip_address_ = ip_address;
    ESP_LOGI(TAG, "Got IP: %s", this_->ip_address_.c_str());
    
    xEventGroupSetBits(this_->event_group_, WIFI_EVENT_CONNECTED);
    if (this_->on_connected_) {
        this_->on_connected_(this_->ssid_);
    }
    this_->connect_queue_.clear();
    this_->reconnect_count_ = 0;
}
