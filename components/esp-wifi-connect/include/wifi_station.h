#ifndef _WIFI_STATION_H_
#define _WIFI_STATION_H_

#include <string>
#include <vector>
#include <functional>

#include <esp_event.h>
#include <esp_timer.h>
#include <esp_netif.h>
#include <esp_wifi_types_generic.h>

struct WifiApRecord {
    std::string ssid;
    std::string password;
    int channel;
    wifi_auth_mode_t authmode;
    uint8_t bssid[6];
};

class WifiStation {
public:
    static WifiStation& GetInstance();
    void AddAuth(const std::string &&ssid, const std::string &&password);
    void Start();
    void Stop();
    bool IsConnected();
    bool WaitForConnected(int timeout_ms = 10000);
    int8_t GetRssi();
    std::string GetSsid() const { return ssid_; }
    std::string GetIpAddress() const { return ip_address_; }
    uint8_t GetChannel();
    void SetPowerSaveMode(bool enabled);

    void OnConnect(std::function<void(const std::string& ssid)> on_connect);
    void OnConnected(std::function<void(const std::string& ssid)> on_connected);
    void OnScanBegin(std::function<void()> on_scan_begin);

    /* Thu ket noi voi ssid/password chi dinh (chua luu) de test truoc khi
     * ghi NVS. Tra ve true neu associated + co IP dung SSID do.
     * Tu resume hanh vi scan/connect binh thuong sau khi xong. */
    bool TryConnect(const std::string& ssid, const std::string& password,
                    int timeout_ms = 15000);

    /* SoftAP: WifiStation la chu so huu DUY NHAT cua esp_wifi (init/mode/
     * start). bt_link yeu cau AP qua day thay vi tu goi esp_wifi_set_mode()
     * / esp_netif_create_default_wifi_ap() (hai chu so huu tren cung stack
     * tung lam STA bi restart va mat scan chain).
     * Goi sau Start(). Idempotent. */
    bool StartSoftAp(const char* ssid, const char* password,
                     uint8_t channel = 1, uint8_t max_connection = 4);
    bool IsSoftApStarted() const { return soft_ap_started_; }

    /* Tam dung reconnect/scan-chain tu dong de cho phep scan thu cong
     * (console cm01). Khi STA dang trong chu ky connect toi mang da luu,
     * moi scan_start deu bi driver abort -> 0 AP. Goi Resume() khi xong
     * de khoi dong lai chu ky scan. */
    void Suspend();
    void Resume();

private:
    WifiStation();
    ~WifiStation();
    WifiStation(const WifiStation&) = delete;
    WifiStation& operator=(const WifiStation&) = delete;

    EventGroupHandle_t event_group_;
    esp_timer_handle_t timer_handle_ = nullptr;
    esp_timer_handle_t retry_timer_ = nullptr;   /* backoff 1s giua cac lan reconnect */
    esp_event_handler_instance_t instance_any_id_ = nullptr;
    esp_event_handler_instance_t instance_got_ip_ = nullptr;
    esp_netif_t* station_netif_ = nullptr;
    esp_netif_t* ap_netif_ = nullptr;          /* tao khi StartSoftAp() duoc goi */
    volatile bool soft_ap_started_ = false;
    std::string ssid_;
    std::string password_;
    std::string ip_address_;
    int8_t max_tx_power_;
    uint8_t remember_bssid_;
    /* Cac co nay bi ghi/doc tu nhieu task (sys_evt handler, esp_timer cb,
     * console) -> bat buoc volatile de khong doc gia tri stale. */
    volatile int reconnect_count_ = 0;
    volatile bool test_connect_ = false;   /* TryConnect() dang chay: chan auto-reconnect/StartConnect */
    volatile bool test_connect_issued_ = false; /* da goi esp_wifi_connect() cua TryConnect */
    volatile int test_retry_ = 0;          /* so lan thu lai trong TryConnect() */
    volatile bool suspend_ = false;        /* Suspend() dang giu: khong reconnect/scan-chain */
    std::function<void(const std::string& ssid)> on_connect_;
    std::function<void(const std::string& ssid)> on_connected_;
    std::function<void()> on_scan_begin_;
    std::vector<WifiApRecord> connect_queue_;

    void HandleScanResult();
    void StartConnect();
    static void WifiEventHandler(void* arg, esp_event_base_t event_base, int32_t event_id, void* event_data);
    static void IpEventHandler(void* arg, esp_event_base_t event_base, int32_t event_id, void* event_data);
};

#endif // _WIFI_STATION_H_
