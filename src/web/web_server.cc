#include "web_server.h"

#include <esp_http_server.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_netif.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <arpa/inet.h>
#include <lwip/sockets.h>
#include <cJSON.h>

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <string>
#include <vector>

#include "application.h"
#include "audio_codec.h"
#include "ble_store.h"
#include "bt_link.h"
#include "board.h"
#include "ai_bot_mdns.h"
#include "ai_bot_dns.h"
#include "ota_server.h"
#include "s3_pcm_streamer.h"
#include "settings.h"
#include "ssid_manager.h"
#include "system_info.h"
#include "web_console.h"
#include "wifi_station.h"

#define TAG "WebServer"

namespace {

/* index.html nhung vao firmware qua EMBED_FILES (src/web/index.html). */
extern const uint8_t index_html_start[] asm("_binary_index_html_start");
extern const uint8_t index_html_end[] asm("_binary_index_html_end");

httpd_handle_t g_server = nullptr;
bool g_manual_disconnect = false;

/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */

std::string Trim(const std::string& s) {
    const auto a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return "";
    const auto b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

std::string Lower(const std::string& s) {
    std::string out = s;
    for (auto& c : out) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return out;
}

std::string ReadBody(httpd_req_t* req) {
    std::string body;
    if (req->content_len <= 0 || req->content_len > 4096) {
        return body;
    }
    body.reserve(req->content_len);
    char buf[512];
    int remaining = req->content_len;
    while (remaining > 0) {
        const int chunk = std::min<int>(sizeof(buf), remaining);
        const int r = httpd_req_recv(req, buf, chunk);
        if (r <= 0) break;
        body.append(buf, r);
        remaining -= r;
    }
    return body;
}

esp_err_t SendJson(httpd_req_t* req, cJSON* root) {
    char* s = cJSON_PrintUnformatted(root);
    httpd_resp_set_type(req, "application/json");
    /* Dien thoai cache manh: UI/API luon phai la ban moi nhat. */
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    const esp_err_t err = httpd_resp_sendstr(req, s ? s : "{}");
    if (s) cJSON_free(s);
    cJSON_Delete(root);
    return err;
}

esp_err_t SendError(httpd_req_t* req, int code, const char* msg) {
    const char* reason = "Error";
    if (code == 400) reason = "Bad Request";
    else if (code == 403) reason = "Forbidden";
    else if (code == 404) reason = "Not Found";
    else if (code == 409) reason = "Conflict";
    else if (code == 503) reason = "Service Unavailable";
    httpd_resp_set_status(req, (std::to_string(code) + " " + reason).c_str());
    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", false);
    cJSON_AddStringToObject(root, "error", msg);
    return SendJson(req, root);
}

cJSON* ParseBody(httpd_req_t* req) {
    const std::string body = ReadBody(req);
    if (body.empty()) return nullptr;
    return cJSON_Parse(body.c_str());
}

const char* JsonStr(cJSON* obj, const char* key) {
    auto* item = cJSON_GetObjectItem(obj, key);
    return cJSON_IsString(item) ? item->valuestring : "";
}

/* ------------------------------------------------------------------ */
/* State snapshot                                                      */
/* ------------------------------------------------------------------ */

const char* InputTypeName(AudioInputType t) {
    switch (t) {
        case AudioInputType::kUart:    return "uart";
        case AudioInputType::kInmp441: return "mic";
        default:                       return "unknown";
    }
}

const char* OutputTypeName(AudioOutputType t) {
    switch (t) {
        case AudioOutputType::kUart:     return "uart";
        case AudioOutputType::kWroom:    return "wroom";
        case AudioOutputType::kMax98357: return "spk";
        case AudioOutputType::kNone:     return "none";
        default:                         return "unknown";
    }
}

bool ParseInputType(const std::string& name, AudioInputType* out) {
    if (name == "uart")            *out = AudioInputType::kUart;
    else if (name == "mic" || name == "inmp441") *out = AudioInputType::kInmp441;
    else return false;
    return true;
}

bool ParseOutputType(const std::string& name, AudioOutputType* out) {
    if (name == "uart")                          *out = AudioOutputType::kUart;
    else if (name == "wroom" || name == "bluetooth" || name == "bt")
                                                *out = AudioOutputType::kWroom;
    else if (name == "spk" || name == "max98357") *out = AudioOutputType::kMax98357;
    else if (name == "none")                     *out = AudioOutputType::kNone;
    else return false;
    return true;
}

bool WifiStaAssociated() {
    auto& station = WifiStation::GetInstance();
    if (!station.IsConnected()) return false;
    wifi_ap_record_t ap;
    return esp_wifi_sta_get_ap_info(&ap) == ESP_OK;
}

esp_err_t GuardApOnly(httpd_req_t* req) {
    // Cho phep truy cap tu ca AP va STA (qua mDNS hostname)
    // Khong can authentication theo yeu cau
    return ESP_OK;
}

void AddChatJson(cJSON* root) {
    cJSON* arr = cJSON_CreateArray();
    for (const auto& line : web_console::Snapshot(120)) {
        cJSON* o = cJSON_CreateObject();
        const char* role = "sys";
        switch (line.role) {
            case web_console::kUser:  role = "user";  break;
            case web_console::kAi:    role = "ai";    break;
            case web_console::kWroom: role = "wroom"; break;
            default: break;
        }
        cJSON_AddStringToObject(o, "r", role);
        cJSON_AddStringToObject(o, "t", line.text.c_str());
        cJSON_AddNumberToObject(o, "ts", line.ts_ms);
        cJSON_AddItemToArray(arr, o);
    }
    cJSON_AddItemToObject(root, "chat", arr);
}

cJSON* BuildStateJson() {
    auto& app = Application::GetInstance();
    auto& station = WifiStation::GetInstance();
    const double uptime_s = static_cast<double>(esp_timer_get_time()) / 1000000.0;
    const double heap_int = static_cast<double>(heap_caps_get_free_size(
        MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    const double heap_psram = static_cast<double>(heap_caps_get_free_size(
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));

    cJSON* root = cJSON_CreateObject();
    /* ok=true: moi endpoint tra ve cung mot "envelope" de UI chi can kiem tra
     * res.ok truoc khi dung du lieu. */
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddStringToObject(root, "device_state", app.GetDeviceStateString());
    cJSON_AddNumberToObject(root, "uptime_s", uptime_s);
    cJSON_AddNumberToObject(root, "heap_int", heap_int);
    cJSON_AddNumberToObject(root, "heap_psram", heap_psram);
    /* Ban rut gon (KB / giay) cho panel TRANG THAI cua web UI. */
    cJSON_AddNumberToObject(root, "uptime", uptime_s);
    cJSON_AddNumberToObject(root, "heap", heap_int / 1024.0);
    cJSON_AddNumberToObject(root, "psram", heap_psram / 1024.0);
    cJSON_AddBoolToObject(root, "ai_ready", app.IsAiServerReady());
    cJSON_AddStringToObject(root, "activation", app.GetActivationCode().c_str());
    cJSON_AddStringToObject(root, "version", SystemInfo::GetUserAgent().c_str());
    cJSON_AddStringToObject(root, "board", Board::GetInstance().GetBoardType().c_str());

    cJSON* mdns = cJSON_CreateObject();
    cJSON_AddStringToObject(mdns, "hostname", mdns_manager::GetHostname().c_str());
    cJSON_AddItemToObject(root, "mdns", mdns);

    cJSON* wifi = cJSON_CreateObject();
    cJSON_AddBoolToObject(wifi, "connected", WifiStaAssociated());
    cJSON_AddBoolToObject(wifi, "link_up", station.IsConnected());
    cJSON_AddStringToObject(wifi, "ssid", station.GetSsid().c_str());
    cJSON_AddStringToObject(wifi, "ip", station.GetIpAddress().c_str());
    cJSON_AddNumberToObject(wifi, "rssi", station.GetRssi());
    cJSON* saved = cJSON_CreateArray();
    for (const auto& item : SsidManager::GetInstance().GetSsidList()) {
        cJSON_AddItemToArray(saved, cJSON_CreateString(item.ssid.c_str()));
    }
    cJSON_AddItemToObject(wifi, "saved", saved);
    cJSON_AddItemToObject(root, "wifi", wifi);

    AudioCodec* codec = Board::GetInstance().GetAudioCodec();
    cJSON* audio = cJSON_CreateObject();
    cJSON_AddStringToObject(audio, "input",
        codec ? InputTypeName(codec->GetAudioInputType()) : "none");
    cJSON_AddStringToObject(audio, "output",
        codec ? OutputTypeName(codec->GetAudioOutputType()) : "none");
    cJSON_AddItemToObject(root, "audio", audio);

    cJSON* bt = cJSON_CreateObject();
    cJSON_AddBoolToObject(bt, "link_ready", BtLink::IsReady());
    cJSON_AddBoolToObject(bt, "wroom_heard", BtLink::HeardWroom());
    cJSON_AddBoolToObject(bt, "tcp", BtLink::WroomTcpConnected());
    cJSON_AddBoolToObject(bt, "a2dp", BtLink::A2dpConnected());
    cJSON_AddStringToObject(bt, "a2dp_name", BtLink::A2dpName().c_str());
    cJSON_AddBoolToObject(bt, "opus_ready", BtLink::OpusA2dpReady());
    cJSON_AddItemToObject(root, "bt", bt);

    cJSON* ap = cJSON_CreateObject();
    cJSON_AddBoolToObject(ap, "started", WifiStation::GetInstance().IsSoftApStarted());
    cJSON_AddStringToObject(ap, "ssid", BT_LINK_AP_SSID);
    cJSON_AddStringToObject(ap, "ip", BT_LINK_AP_IP);
    cJSON_AddItemToObject(root, "ap", ap);

    cJSON* ble = cJSON_CreateObject();
    cJSON* ble_saved = cJSON_CreateArray();
    for (const auto& name : ble_store::List()) {
        cJSON_AddItemToArray(ble_saved, cJSON_CreateString(name.c_str()));
    }
    cJSON_AddItemToObject(ble, "saved", ble_saved);
    cJSON_AddBoolToObject(ble, "pending",
                          !ble_store::PendingConnect().empty());
    cJSON_AddItemToObject(root, "ble", ble);

    cJSON* mic = cJSON_CreateObject();
    const bool mic_active = (app.IsMicEnabled() || app.IsMicTestEnabled()) &&
                            codec && codec->GetAudioInputType() == AudioInputType::kInmp441;
    cJSON_AddBoolToObject(mic, "enabled", app.IsMicEnabled());
    cJSON_AddBoolToObject(mic, "active", mic_active);
    cJSON_AddBoolToObject(mic, "test", app.IsMicTestEnabled());
    cJSON_AddStringToObject(mic, "type", codec ? InputTypeName(codec->GetAudioInputType()) : "none");
    cJSON_AddItemToObject(root, "mic", mic);

    cJSON_AddBoolToObject(root, "pcm_stream", S3PcmStreamer::IsActive());

    /* AI server override: NVS wifi/ota_url. Rong = OTA mac dinh
     * (api.tenclass.net). Gia tri custom duoc CheckVersion("") doc qua
     * Ota::GetCheckVersionUrl() -> response mqtt/websocket ghi de config.
     * music_url: server nhac rieng (API /stream_pcm), rong = DEFAULT_MUSIC_URL. */
    cJSON* srv = cJSON_CreateObject();
    cJSON_AddStringToObject(srv, "ota_url",
                            Settings("wifi", false).GetString("ota_url").c_str());
    cJSON_AddStringToObject(srv, "music_url",
                            Settings("wifi", false).GetString("music_url").c_str());
    cJSON_AddItemToObject(root, "server", srv);

    AddChatJson(root);
    return root;
}

esp_err_t HandleState(httpd_req_t* req) {
    if (GuardApOnly(req) != ESP_OK) return ESP_OK;
    return SendJson(req, BuildStateJson());
}

/* ------------------------------------------------------------------ */
/* Chat                                                                */
/* ------------------------------------------------------------------ */

esp_err_t HandleChat(httpd_req_t* req) {
    if (GuardApOnly(req) != ESP_OK) return ESP_OK;
    cJSON* body = ParseBody(req);
    if (body == nullptr) {
        return SendError(req, 400, "bad json");
    }
    const std::string text = Trim(JsonStr(body, "text"));
    cJSON_Delete(body);
    if (text.empty() || text.size() > 480) {
        return SendError(req, 400, "text rong hoac qua dai");
    }
    auto& app = Application::GetInstance();
    if (!WifiStaAssociated()) {
        return SendError(req, 503, "WiFi STA chua ket noi");
    }
    if (!app.IsAiServerReady()) {
        return SendError(req, 503, "AI server chua san sang");
    }
    if (!app.SendTextQuery(text)) {
        return SendError(req, 409, "thiet bi dang ban; doi AI hoan tat roi thu lai");
    }
    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    return SendJson(req, root);
}

/* ------------------------------------------------------------------ */
/* Microphone controls                                                 */
/* ------------------------------------------------------------------ */

esp_err_t HandleMic(httpd_req_t* req) {
    if (GuardApOnly(req) != ESP_OK) return ESP_OK;
    cJSON* body = ParseBody(req);
    if (body == nullptr) {
        return SendError(req, 400, "bad json");
    }
    cJSON* enabled = cJSON_GetObjectItem(body, "enabled");
    if (!cJSON_IsBool(enabled)) {
        cJSON_Delete(body);
        return SendError(req, 400, "enabled phai la boolean");
    }
    const bool enable = cJSON_IsTrue(enabled);
    cJSON_Delete(body);

    auto& app = Application::GetInstance();
    AudioCodec* codec = Board::GetInstance().GetAudioCodec();
    if (enable && codec == nullptr) {
        return SendError(req, 503, "audio codec chua san sang");
    }
    if (enable && codec->GetAudioInputType() != AudioInputType::kInmp441 &&
        !codec->SetAudioInputType(AudioInputType::kInmp441)) {
        return SendError(req, 409, "INMP441 microphone is not available");
    }
    app.SetMicEnabled(enable);
    /* Mic khong gui gi sang WROOM, nhung bam mic la luc web UI day SSE/poll
     * (burst WiFi). Ghi kem trang thai A2DP de doi chieu voi dong
     * "a2dp: disconnected ..." neu loa rot dung luc nay. */
    {
        char line[BT_LINK_TEXT_LEN];
        snprintf(line, sizeof(line),
                 "Mic %s | wroom tcp=%d a2dp=%d epoch=%u peer=%s",
                 enable ? "ON" : "OFF", BtLink::IsReady() ? 1 : 0,
                 BtLink::A2dpConnected() ? 1 : 0,
                 (unsigned)BtLink::ConnectionEpoch(),
                 BtLink::A2dpName().c_str());
        web_console::Notify(line);
    }
    web_console::Notify(enable ? "Microphone enabled" : "Microphone disabled");
    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddBoolToObject(root, "enabled", enable);
    return SendJson(req, root);
}

esp_err_t HandleMicTest(httpd_req_t* req) {
    if (GuardApOnly(req) != ESP_OK) return ESP_OK;
    cJSON* body = ParseBody(req);
    if (body == nullptr) {
        return SendError(req, 400, "bad json");
    }
    cJSON* enabled = cJSON_GetObjectItem(body, "enabled");
    if (!cJSON_IsBool(enabled)) {
        cJSON_Delete(body);
        return SendError(req, 400, "enabled phai la boolean");
    }
    const bool enable = cJSON_IsTrue(enabled);
    cJSON_Delete(body);

    AudioCodec* codec = Board::GetInstance().GetAudioCodec();
    if (!codec || (codec->GetAudioInputType() != AudioInputType::kInmp441 &&
                   !codec->SetAudioInputType(AudioInputType::kInmp441))) {
        return SendError(req, 409, "INMP441 microphone is not available");
    }
    auto& app = Application::GetInstance();
    const bool micWasEnabled = app.IsMicEnabled();
    if (enable) {
        app.SetMicEnabled(true);
    }
    if (!app.SetMicTestEnabled(enable)) {
        return SendError(req, 409, "AI conversation is active; wait before testing the mic");
    }
    if (enable) {
        if (!micWasEnabled) {
            web_console::Notify("Microphone enabled");
        }
    } else {
        /* Giu mic bat sau khi test de wake word van hoat dong. */
        web_console::Notify("Mic test stopped (microphone van bat)");
    }

    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddBoolToObject(root, "test", enable);
    return SendJson(req, root);
}

esp_err_t HandleMicSignal(httpd_req_t* req) {
    if (GuardApOnly(req) != ESP_OK) return ESP_OK;
    AudioCodec* codec = Board::GetInstance().GetAudioCodec();
    if (codec == nullptr) {
        return SendError(req, 503, "audio codec chua san sang");
    }
    int16_t samples[128] = {};
    const size_t count = codec->GetMicWaveform(samples, 128);
    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON* waveform = cJSON_CreateArray();
    for (size_t i = 0; i < count; ++i) {
        cJSON_AddItemToArray(waveform, cJSON_CreateNumber(samples[i]));
    }
    cJSON_AddItemToObject(root, "samples", waveform);
    return SendJson(req, root);
}

/* ------------------------------------------------------------------ */
/* WiFi                                                                */
/* ------------------------------------------------------------------ */

struct WifiApItem {
    std::string ssid;
    int8_t rssi;
    uint8_t channel;
};

std::vector<WifiApItem> ScanWifiAps() {
    std::vector<WifiApItem> aps;

    wifi_mode_t mode;
    if (esp_wifi_get_mode(&mode) == ESP_OK && (mode & WIFI_MODE_STA) == 0) {
        esp_wifi_set_mode(static_cast<wifi_mode_t>(WIFI_MODE_AP | WIFI_MODE_STA));
        vTaskDelay(pdMS_TO_TICKS(300));
    }

    auto& station = WifiStation::GetInstance();
    station.Suspend();
    vTaskDelay(pdMS_TO_TICKS(300));

    wifi_scan_config_t config = {};
    config.show_hidden = true;

    for (int attempt = 0; attempt < 3 && aps.empty(); ++attempt) {
        const esp_err_t err = esp_wifi_scan_start(&config, true);
        if (err == ESP_ERR_WIFI_STATE) {
            for (int w = 0; w < 25; ++w) {
                vTaskDelay(pdMS_TO_TICKS(100));
                uint16_t n = 0;
                esp_wifi_scan_get_ap_num(&n);
                if (n > 0) break;
            }
        } else if (err != ESP_OK) {
            break;
        }

        uint16_t count = 0;
        esp_wifi_scan_get_ap_num(&count);
        if (count == 0) {
            if (attempt < 2) vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }
        auto* records = static_cast<wifi_ap_record_t*>(
            malloc(sizeof(wifi_ap_record_t) * count));
        if (records == nullptr) break;
        esp_wifi_scan_get_ap_records(&count, records);

        for (uint16_t i = 0; i < count; ++i) {
            const char* ssid = reinterpret_cast<const char*>(records[i].ssid);
            if (ssid[0] == '\0') continue;
            bool dup = false;
            for (auto& ap : aps) {
                if (ap.ssid == ssid) {
                    dup = true;
                    if (records[i].rssi > ap.rssi) {
                        ap.rssi = records[i].rssi;
                        ap.channel = records[i].primary;
                    }
                    break;
                }
            }
            if (!dup) aps.push_back({ssid, records[i].rssi, records[i].primary});
        }
        free(records);
    }
    std::sort(aps.begin(), aps.end(),
              [](const WifiApItem& a, const WifiApItem& b) { return a.rssi > b.rssi; });
    if (!g_manual_disconnect) {
        station.Resume();
    }
    return aps;
}

esp_err_t HandleWifiScan(httpd_req_t* req) {
    if (GuardApOnly(req) != ESP_OK) return ESP_OK;
    const auto aps = ScanWifiAps();
    cJSON* root = cJSON_CreateObject();
    cJSON* arr = cJSON_CreateArray();
    for (const auto& ap : aps) {
        cJSON* o = cJSON_CreateObject();
        cJSON_AddStringToObject(o, "ssid", ap.ssid.c_str());
        cJSON_AddNumberToObject(o, "rssi", ap.rssi);
        cJSON_AddNumberToObject(o, "channel", ap.channel);
        cJSON_AddItemToArray(arr, o);
    }
    cJSON_AddItemToObject(root, "aps", arr);
    cJSON_AddBoolToObject(root, "ok", true);
    return SendJson(req, root);
}

esp_err_t HandleWifiSave(httpd_req_t* req) {
    if (GuardApOnly(req) != ESP_OK) return ESP_OK;
    cJSON* body = ParseBody(req);
    if (body == nullptr) {
        return SendError(req, 400, "bad json");
    }
    const std::string ssid = Trim(JsonStr(body, "ssid"));
    const std::string password = JsonStr(body, "password");
    cJSON_Delete(body);

    if (ssid.empty() || ssid.size() > 32) {
        return SendError(req, 400, "ssid khong hop le (1..32 ky tu)");
    }
    if (password.size() > 64) {
        return SendError(req, 400, "password qua dai (toi da 64 ky tu)");
    }

    g_manual_disconnect = false;
    SsidManager::GetInstance().AddSsid(ssid, password);
    web_console::Notify("da luu WiFi '" + ssid + "' vao NVS - khoi dong lai...");

    auto* app = &Application::GetInstance();
    app->Schedule([app]() { app->Reboot(); });

    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddStringToObject(root, "message", "saved, rebooting");
    return SendJson(req, root);
}

/* POST /api/server {"ota_url": "...", "music_url": "..."} - doi server AI
 * (OTA) va server nhac (API /stream_pcm) sang server khac, vd server
 * xiaozhi self-hosted + dich vu nhac tai Viet Nam. Gia tri rong = xoa
 * override, ve mac dinh. Ghi NVS roi reboot giong HandleWifiSave.
 * music_url chi bi ghi khi co trong JSON (client cu khong gui -> giu nguyen). */
esp_err_t HandleServerSave(httpd_req_t* req) {
    if (GuardApOnly(req) != ESP_OK) return ESP_OK;
    cJSON* body = ParseBody(req);
    if (body == nullptr) {
        return SendError(req, 400, "bad json");
    }
    const std::string ota_url = Trim(JsonStr(body, "ota_url"));
    const bool have_music = cJSON_GetObjectItem(body, "music_url") != nullptr;
    const std::string music_url = Trim(JsonStr(body, "music_url"));
    cJSON_Delete(body);

    if (ota_url.size() > 200 ||
        (!ota_url.empty() &&
         ota_url.rfind("http://", 0) != 0 &&
         ota_url.rfind("https://", 0) != 0)) {
        return SendError(req, 400,
                         "ota_url phai bat dau http:// hoac https:// (rong = mac dinh)");
    }
    if (music_url.size() > 200 ||
        (!music_url.empty() &&
         music_url.rfind("http://", 0) != 0 &&
         music_url.rfind("https://", 0) != 0)) {
        return SendError(req, 400,
                         "music_url phai bat dau http:// hoac https:// (rong = mac dinh)");
    }

    {
        Settings settings("wifi", true);
        if (ota_url.empty()) {
            settings.EraseKey("ota_url");
        } else {
            settings.SetString("ota_url", ota_url);
        }
        if (have_music) {
            if (music_url.empty()) {
                settings.EraseKey("music_url");
            } else {
                settings.SetString("music_url", music_url);
            }
        }
    }
    web_console::Notify(ota_url.empty()
        ? "AI server: da ve OTA mac dinh, khoi dong lai..."
        : "AI server OTA: " + ota_url + " - khoi dong lai...");
    if (have_music) {
        web_console::Notify(music_url.empty()
            ? "Nhac: da ve server mac dinh"
            : "Nhac: server " + music_url);
    }

    auto* app = &Application::GetInstance();
    app->Schedule([app]() { app->Reboot(); });

    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddStringToObject(root, "message", "saved, rebooting");
    return SendJson(req, root);
}

esp_err_t HandleWifiTry(httpd_req_t* req) {
    if (GuardApOnly(req) != ESP_OK) return ESP_OK;
    cJSON* body = ParseBody(req);
    if (body == nullptr) {
        return SendError(req, 400, "bad json");
    }
    const std::string ssid = Trim(JsonStr(body, "ssid"));
    std::string password = JsonStr(body, "password");
    const bool save = cJSON_IsTrue(cJSON_GetObjectItem(body, "save"));
    const bool use_saved = cJSON_IsTrue(cJSON_GetObjectItem(body, "use_saved"));
    cJSON_Delete(body);

    if (ssid.empty() || ssid.size() > 32) {
        return SendError(req, 400, "ssid khong hop le (1..32 ky tu)");
    }

    /* use_saved: giao dien khong gui password len nua - lay tu NVS.
     * Nho vay bam "Connect" o danh sach WiFi da luu la vao thang, khong
     * bat nguoi dung nhap lai mat khau. */
    if (use_saved) {
        bool found = false;
        for (const auto& item : SsidManager::GetInstance().GetSsidList()) {
            if (item.ssid == ssid) {
                password = item.password;
                found = true;
                break;
            }
        }
        if (!found) {
            return SendError(req, 404,
                             ("khong tim thay mat khau da luu cua '" + ssid + "'").c_str());
        }
    }
    if (password.size() > 64) {
        return SendError(req, 400, "password qua dai (toi da 64 ky tu)");
    }

    auto& station = WifiStation::GetInstance();
    const bool was_connected = WifiStaAssociated();
    const std::string prev_ssid = station.GetSsid();

    web_console::Notify("wifi: dang thu ket noi '" + ssid + "'...");
    station.Suspend();
    const bool ok = station.TryConnect(ssid, password, 12000);

    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddBoolToObject(root, "connected", ok);

    if (ok) {
        g_manual_disconnect = false;
        if (save) {
            SsidManager::GetInstance().AddSsid(ssid, password);
            web_console::Notify("wifi: ket noi OK - da luu '" + ssid + "'");
            cJSON_AddBoolToObject(root, "saved", true);
        } else {
            web_console::Notify("wifi: ket noi OK");
        }
        station.Resume();
    } else {
        web_console::Notify("wifi: KHONG ket noi duoc '" + ssid + "'");
        cJSON_AddStringToObject(root, "error", "khong ket noi duoc - kiem tra lai password");

        if (was_connected && !prev_ssid.empty() && !g_manual_disconnect) {
            std::string prev_pass;
            for (const auto& item : SsidManager::GetInstance().GetSsidList()) {
                if (item.ssid == prev_ssid) {
                    prev_pass = item.password;
                    break;
                }
            }
            web_console::Notify("wifi: dang quay lai mang cu '" + prev_ssid + "'...");
            station.TryConnect(prev_ssid, prev_pass, 10000);
            station.Resume();
        } else {
            esp_wifi_disconnect();
        }
    }
    return SendJson(req, root);
}

esp_err_t HandleWifiRemove(httpd_req_t* req) {
    if (GuardApOnly(req) != ESP_OK) return ESP_OK;
    cJSON* body = ParseBody(req);
    if (body == nullptr) {
        return SendError(req, 400, "bad json");
    }
    const std::string ssid = Trim(JsonStr(body, "ssid"));
    cJSON_Delete(body);
    if (ssid.empty()) {
        return SendError(req, 400, "ssid rong");
    }
    auto& mgr = SsidManager::GetInstance();
    const auto list = mgr.GetSsidList();
    int idx = -1;
    for (size_t i = 0; i < list.size(); ++i) {
        if (list[i].ssid == ssid) { idx = static_cast<int>(i); break; }
    }
    if (idx < 0) {
        return SendError(req, 404, "khong thay SSID trong list");
    }
    mgr.RemoveSsid(idx);
    web_console::Notify("wifi: da xoa '" + ssid + "' khoi danh sach");
    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    return SendJson(req, root);
}

esp_err_t HandleWifiDisconnect(httpd_req_t* req) {
    if (GuardApOnly(req) != ESP_OK) return ESP_OK;
    auto& station = WifiStation::GetInstance();
    g_manual_disconnect = true;
    station.Suspend();
    esp_wifi_disconnect();
    web_console::Notify("wifi: da disconnect STA (khong tu dong ket noi lai)");
    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    return SendJson(req, root);
}

esp_err_t HandleWifiClear(httpd_req_t* req) {
    if (GuardApOnly(req) != ESP_OK) return ESP_OK;
    SsidManager::GetInstance().Clear();
    web_console::Notify("da xoa danh sach WiFi da luu - khoi dong lai...");
    auto* app = &Application::GetInstance();
    app->Schedule([app]() { app->Reboot(); });
    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    return SendJson(req, root);
}

/* ------------------------------------------------------------------ */
/* Audio path                                                          */
/* ------------------------------------------------------------------ */

esp_err_t HandleAudio(httpd_req_t* req) {
    if (GuardApOnly(req) != ESP_OK) return ESP_OK;
    cJSON* body = ParseBody(req);
    if (body == nullptr) {
        return SendError(req, 400, "bad json");
    }
    const std::string in_name = Lower(Trim(JsonStr(body, "input")));
    const std::string out_name = Lower(Trim(JsonStr(body, "output")));
    cJSON_Delete(body);

    AudioCodec* codec = Board::GetInstance().GetAudioCodec();
    if (codec == nullptr) {
        return SendError(req, 503, "audio codec chua san sang");
    }

    if (!in_name.empty()) {
        AudioInputType t;
        if (!ParseInputType(in_name, &t)) {
            return SendError(req, 400, "input khong hop le: uart|mic|es8311");
        }
        if (!codec->SetAudioInputType(t)) {
            return SendError(req, 400, "codec khong ho tro input do");
        }
    }
    if (!out_name.empty()) {
        AudioOutputType t;
        if (!ParseOutputType(out_name, &t)) {
            return SendError(req, 400, "output khong hop le: uart|wroom|spk|es8311");
        }
        if (!codec->SetAudioOutputType(t)) {
            return SendError(req, 400, "codec khong ho tro output do");
        }
    }
    web_console::Notify(std::string("audio path: input=") +
        InputTypeName(codec->GetAudioInputType()) + " output=" +
        OutputTypeName(codec->GetAudioOutputType()));

    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddStringToObject(root, "input", InputTypeName(codec->GetAudioInputType()));
    cJSON_AddStringToObject(root, "output", OutputTypeName(codec->GetAudioOutputType()));
    return SendJson(req, root);
}

/* ------------------------------------------------------------------ */
/* WROOM command                                                       */
/* ------------------------------------------------------------------ */

esp_err_t HandleWroom(httpd_req_t* req) {
    if (GuardApOnly(req) != ESP_OK) return ESP_OK;
    cJSON* body = ParseBody(req);
    if (body == nullptr) {
        return SendError(req, 400, "bad json");
    }
    std::string cmd = Trim(JsonStr(body, "cmd"));
    cJSON_Delete(body);
    if (cmd.empty() || cmd.size() >= BT_LINK_TEXT_LEN) {
        return SendError(req, 400, "cmd rong hoac qua dai");
    }
    if (std::all_of(cmd.begin(), cmd.end(), [](unsigned char ch) {
            return std::isdigit(ch) != 0;
        })) {
        return SendError(req, 400, "khong gui so don - dung lenh chu");
    }

    if (!BtLink::IsReady()) {
        return SendError(req, 503, "Wi-Fi/TCP chua san sang (S3 chua bat AP)");
    }
    if (!BtLink::WroomTcpConnected()) {
        return SendError(req, 503, "WROOM chua ket noi TCP voi S3");
    }
    if (Lower(cmd) == "test-mp3") {
        auto& app = Application::GetInstance();
        /* Chi dung mic test (neu dang chay); KHONG tat mic - neu tat thi
         * sau khi test loa nguoi dung khong con danh thuc duoc AI bang
         * giong noi. Mic o idle chi chay wake word, khong stream sang WROOM
         * nen khong xung dot voi MP3 test. */
        app.SetMicTestEnabled(false);
    }
    if (S3PcmStreamer::IsActive()) {
        const std::string lower = Lower(cmd);
        const size_t sep = lower.find_first_of(" \t");
        const std::string verb = lower.substr(0, sep);
        if (verb == "cm03" || verb == "stop" || verb == "disconnect" ||
            verb == "off" || verb == "connect" || verb == "cm02" ||
            verb == "scan" || verb == "cm01" || verb == "test-mp3") {
            S3PcmStreamer::Stop();
        }
    }
    if (!BtLink::SendCommand(cmd)) {
        return SendError(req, 503, "khong gui duoc - hang doi day, thu lai");
    }
    web_console::Notify("-> WROOM: " + cmd);

    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    return SendJson(req, root);
}

/* ------------------------------------------------------------------ */
/* BLE (WROOM A2DP) device list                                        */
/* ------------------------------------------------------------------ */

esp_err_t HandleBleConnect(httpd_req_t* req) {
    if (GuardApOnly(req) != ESP_OK) return ESP_OK;
    cJSON* body = ParseBody(req);
    if (body == nullptr) {
        return SendError(req, 400, "bad json");
    }
    const std::string name = Trim(JsonStr(body, "name"));
    std::string arg = Trim(JsonStr(body, "arg"));
    cJSON_Delete(body);

    if (arg.empty()) arg = name;
    if (arg.empty() || arg.size() >= BT_LINK_TEXT_LEN - 16) {
        return SendError(req, 400, "ten/index thiet bi khong hop le");
    }
    if (name.empty()) {
        return SendError(req, 400, "thieu name de luu sau khi ket noi");
    }
    if (!BtLink::IsReady()) {
        return SendError(req, 503, "Wi-Fi/TCP chua san sang (S3 chua bat AP)");
    }
    if (!BtLink::WroomTcpConnected()) {
        return SendError(req, 503, "WROOM chua ket noi TCP voi S3");
    }
    if (S3PcmStreamer::IsActive()) {
        S3PcmStreamer::Stop();
    }
    const std::string cmd = "connect " + arg;
    if (!BtLink::SendCommand(cmd)) {
        return SendError(req, 503, "khong gui duoc - hang doi day, thu lai");
    }
    ble_store::SetPendingConnect(name);
    web_console::Notify("-> WROOM: " + cmd + " (cho A2DP...)");

    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    return SendJson(req, root);
}

esp_err_t HandleBleScan(httpd_req_t* req) {
    if (GuardApOnly(req) != ESP_OK) return ESP_OK;
    if (!BtLink::IsReady() || !BtLink::WroomTcpConnected()) {
        return SendError(req, 503, "WROOM chua ket noi TCP voi S3");
    }
    if (!BtLink::SendCommand("scan")) {
        return SendError(req, 503, "khong gui duoc - hang doi day, thu lai");
    }
    web_console::Notify("-> WROOM: scan (ket qua se hien trong danh sach)");
    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    cJSON_AddStringToObject(root, "message", "dang quet (~13s)");
    return SendJson(req, root);
}

esp_err_t HandleBleDisconnect(httpd_req_t* req) {
    if (GuardApOnly(req) != ESP_OK) return ESP_OK;
    if (!BtLink::IsReady() || !BtLink::WroomTcpConnected()) {
        return SendError(req, 503, "WROOM chua ket noi TCP voi S3");
    }
    if (!BtLink::SendCommand("disconnect")) {
        return SendError(req, 503, "khong gui duoc - hang doi day, thu lai");
    }
    web_console::Notify("-> WROOM: disconnect (ngat A2DP)");
    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    return SendJson(req, root);
}

esp_err_t HandleBleRemove(httpd_req_t* req) {
    if (GuardApOnly(req) != ESP_OK) return ESP_OK;
    cJSON* body = ParseBody(req);
    if (body == nullptr) {
        return SendError(req, 400, "bad json");
    }
    const std::string name = Trim(JsonStr(body, "name"));
    cJSON_Delete(body);
    if (!ble_store::Remove(name)) {
        return SendError(req, 404, "khong thay thiet bi trong list");
    }
    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    return SendJson(req, root);
}

esp_err_t HandleBleClear(httpd_req_t* req) {
    if (GuardApOnly(req) != ESP_OK) return ESP_OK;
    ble_store::Clear();
    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    return SendJson(req, root);
}

esp_err_t HandleBleList(httpd_req_t* req) {
    if (GuardApOnly(req) != ESP_OK) return ESP_OK;
    if (!BtLink::IsReady() || !BtLink::WroomTcpConnected()) {
        return SendError(req, 503, "WROOM chua ket noi TCP voi S3");
    }
    /* Gui lenh 'list' toi WROOM de yeu cau danh sach thiet bi da luu.
     * WROOM tra ve qua TCP, state cap nhat qua SSE, renderBleSaved hien thi. */
    if (!BtLink::SendCommand("list")) {
        return SendError(req, 503, "khong gui duoc - hang doi day, thu lai");
    }
    web_console::Notify("-> WROOM: list (yeu cau danh sach BLE da luu)");
    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    return SendJson(req, root);
}

/* ------------------------------------------------------------------ */
/* Reboot / misc                                                       */
/* ------------------------------------------------------------------ */

esp_err_t HandleReboot(httpd_req_t* req) {
    if (GuardApOnly(req) != ESP_OK) return ESP_OK;
    web_console::Notify("reboot theo yeu cau web...");
    auto* app = &Application::GetInstance();
    app->Schedule([app]() { app->Reboot(); });
    cJSON* root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ok", true);
    return SendJson(req, root);
}

/* ETag cua trang nhung: FNV-1a tren toan bo index.html, tinh 1 lan.
 * Browser revalidate bang If-None-Match: sau khi nap firmware moi hash doi
 * -> tai trang moi; khong doi -> 304 (khong ton RAM/CPU). Truoc day
 * 'immutable, max-age=86400' lam browser giu UI cu ca ngay sau khi nap ban
 * sua loi moi - nguoi dung tuong la chua duoc sua. */
uint32_t IndexEtagHash() {
    static uint32_t hash = 0;
    if (hash == 0) {
        uint32_t h = 2166136261u;
        const uint8_t* p = index_html_start;
        const size_t n = static_cast<size_t>(index_html_end - index_html_start);
        for (size_t i = 0; i < n; ++i) {
            h ^= p[i];
            h *= 16777619u;
        }
        hash = (h != 0) ? h : 1u;
    }
    return hash;
}

esp_err_t HandleIndex(httpd_req_t* req) {
    if (GuardApOnly(req) != ESP_OK) return ESP_OK;
    char etag[16];
    snprintf(etag, sizeof(etag), "\"%08x\"", (unsigned)IndexEtagHash());
    httpd_resp_set_hdr(req, "ETag", etag);
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    char inm[32];
    if (httpd_req_get_hdr_value_str(req, "If-None-Match", inm, sizeof(inm)) == ESP_OK &&
        std::strcmp(inm, etag) == 0) {
        httpd_resp_set_status(req, "304 Not Modified");
        return httpd_resp_send(req, nullptr, 0);
    }
    httpd_resp_set_type(req, "text/html");
    return httpd_resp_send(req,
        reinterpret_cast<const char*>(index_html_start),
        index_html_end - index_html_start);
}

const char* RoleTag(web_console::Role role) {
    switch (role) {
        case web_console::kUser:  return "user";
        case web_console::kAi:    return "ai";
        case web_console::kWroom: return "wroom";
        default:                  return "sys";
    }
}

std::string StateSignature() {
    auto& app = Application::GetInstance();
    auto& station = WifiStation::GetInstance();
    char buf[320];
    AudioCodec* codec = Board::GetInstance().GetAudioCodec();
    snprintf(buf, sizeof(buf), "%s|%d|%d|%d|%d|%d|%d|%d|%d|%s|%s|%d|%d",
             app.GetDeviceStateString(),
             app.IsMicEnabled() ? 1 : 0,
             app.IsMicTestEnabled() ? 1 : 0,
             app.IsAiServerReady() ? 1 : 0,
             BtLink::IsReady() ? 1 : 0,
             BtLink::WroomTcpConnected() ? 1 : 0,
             BtLink::A2dpConnected() ? 1 : 0,
             BtLink::OpusA2dpReady() ? 1 : 0,
             S3PcmStreamer::IsActive() ? 1 : 0,
             station.GetSsid().c_str(),
             station.GetIpAddress().c_str(),
             static_cast<int>(station.GetRssi()),
             codec ? static_cast<int>(codec->GetAudioOutputType()) : 0);
    return buf;
}

bool SseSend(httpd_req_t* req, const char* event, const std::string& data) {
    std::string out = "event: ";
    out += event;
    out += "\ndata: ";
    out += data;
    out += "\n\n";
    return httpd_resp_send_chunk(req, out.data(), out.size()) == ESP_OK;
}

void SseTask(void* arg) {
    httpd_req_t* req = static_cast<httpd_req_t*>(arg);

    httpd_resp_set_type(req, "text/event-stream");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    httpd_resp_set_hdr(req, "Connection", "keep-alive");
    httpd_resp_set_hdr(req, "X-Accel-Buffering", "no");

    uint32_t last_seq = web_console::LatestSeq();

    cJSON* root = BuildStateJson();
    char* s = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    bool ok = s != nullptr && SseSend(req, "state", s ? s : "{}");
    if (s) cJSON_free(s);

    std::string last_sig = StateSignature();
    int since_state_ms = 0;
    int since_hb_ms = 0;

    while (ok) {
        vTaskDelay(pdMS_TO_TICKS(200));
        since_state_ms += 200;
        since_hb_ms += 200;

        for (const auto& line : web_console::Since(last_seq)) {
            cJSON* o = cJSON_CreateObject();
            cJSON_AddStringToObject(o, "r", RoleTag(line.role));
            cJSON_AddStringToObject(o, "t", line.text.c_str());
            cJSON_AddNumberToObject(o, "ts", line.ts_ms);
            char* js = cJSON_PrintUnformatted(o);
            cJSON_Delete(o);
            ok = js != nullptr && SseSend(req, "line", js ? js : "{}");
            if (js) cJSON_free(js);
            if (!ok) break;
            last_seq = line.seq;
        }
        if (!ok) break;

        const std::string sig = StateSignature();
        if (sig != last_sig || since_state_ms >= 5000) {
            since_state_ms = 0;
            last_sig = sig;
            root = BuildStateJson();
            s = cJSON_PrintUnformatted(root);
            cJSON_Delete(root);
            ok = s != nullptr && SseSend(req, "state", s ? s : "{}");
            if (s) cJSON_free(s);
            if (!ok) break;
        }

        if (since_hb_ms >= 10000) {
            since_hb_ms = 0;
            ok = httpd_resp_send_chunk(req, ":ka\n\n", 6) == ESP_OK;
            if (!ok) break;
        }
    }

    ESP_LOGI(TAG, "SSE client ngat");
    httpd_req_async_handler_complete(req);
    vTaskDelete(nullptr);
}

esp_err_t HandleEvents(httpd_req_t* req) {
    if (GuardApOnly(req) != ESP_OK) return ESP_OK;
    httpd_req_t* async_req = nullptr;
    if (httpd_req_async_handler_begin(req, &async_req) != ESP_OK ||
        async_req == nullptr) {
        return SendError(req, 500, "async handler failed");
    }
    if (xTaskCreate(SseTask, "web_sse", 6144, async_req, 4, nullptr) != pdPASS) {
        httpd_req_async_handler_complete(async_req);
        return SendError(req, 500, "khong du RAM cho SSE");
    }
    return ESP_OK;
}

const httpd_uri_t kRoutes[] = {
    { .uri = "/",                    .method = HTTP_GET,  .handler = HandleIndex },
    { .uri = "/api/state",           .method = HTTP_GET,  .handler = HandleState },
    { .uri = "/api/events",          .method = HTTP_GET,  .handler = HandleEvents },
    { .uri = "/api/chat",            .method = HTTP_POST, .handler = HandleChat },
    { .uri = "/api/mic",             .method = HTTP_POST, .handler = HandleMic },
    { .uri = "/api/mic/test",        .method = HTTP_POST, .handler = HandleMicTest },
    { .uri = "/api/mic/signal",      .method = HTTP_GET,  .handler = HandleMicSignal },
    { .uri = "/api/wifi/scan",       .method = HTTP_POST, .handler = HandleWifiScan },
    { .uri = "/api/wifi",            .method = HTTP_POST, .handler = HandleWifiSave },
    { .uri = "/api/wifi/try",        .method = HTTP_POST, .handler = HandleWifiTry },
    { .uri = "/api/wifi/disconnect", .method = HTTP_POST, .handler = HandleWifiDisconnect },
    { .uri = "/api/wifi/remove",     .method = HTTP_POST, .handler = HandleWifiRemove },
    { .uri = "/api/wifi/clear",      .method = HTTP_POST, .handler = HandleWifiClear },
    { .uri = "/api/server",          .method = HTTP_POST, .handler = HandleServerSave },
    { .uri = "/api/ble/connect",     .method = HTTP_POST, .handler = HandleBleConnect },
    { .uri = "/api/ble/scan",        .method = HTTP_POST, .handler = HandleBleScan },
    { .uri = "/api/ble/list",        .method = HTTP_POST, .handler = HandleBleList },
    { .uri = "/api/ble/disconnect",  .method = HTTP_POST, .handler = HandleBleDisconnect },
    { .uri = "/api/ble/remove",      .method = HTTP_POST, .handler = HandleBleRemove },
    { .uri = "/api/ble/clear",       .method = HTTP_POST, .handler = HandleBleClear },
    { .uri = "/api/audio",           .method = HTTP_POST, .handler = HandleAudio },
    { .uri = "/api/wroom",           .method = HTTP_POST, .handler = HandleWroom },
    { .uri = "/api/reboot",          .method = HTTP_POST, .handler = HandleReboot },
};

}  // namespace

namespace web_server {

esp_err_t Start() {
    if (g_server != nullptr) {
        return ESP_OK;
    }

    BtLink::Start();

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = 80;
    config.send_wait_timeout = 15;
    config.recv_wait_timeout = 10;
    config.max_open_sockets = 7;
    /* 23 route web + 4 route OTA (ota_server) = 27 handler: de 24 thi 2
     * route OTA cuoi (/assets, /assets_upload) khong dang ky duoc ->
     * log "httpd_uri: no slots left" va OTA/assets khong dung duoc. */
    config.max_uri_handlers = 32;
    config.lru_purge_enable = true;

    esp_err_t err = httpd_start(&g_server, &config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start failed: %s", esp_err_to_name(err));
        g_server = nullptr;
        return err;
    }

    for (const auto& route : kRoutes) {
        httpd_register_uri_handler(g_server, &route);
    }

    ota::OtaServer::GetInstance().Attach(g_server);

    // Khoi dong mDNS de advertise hostname local (ai_bot.local)
    // Cho phep truy cap tu ca AP va STA network
    err = mdns_manager::Start("ai_bot");
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "mDNS start failed: %s", esp_err_to_name(err));
        // Khong critical, web van chay tren IP
    }

    // DNS noi bo tren AP: DHCP cap 192.168.4.1 lam DNS server, server nho
    // nay tra ai_bot.local -> 192.168.4.1. Nho vay ten mien van vao duoc
    // tren may tat/chan mDNS (Windows firewall, Chrome secure DNS, Android cu).
    err = ai_bot_dns::Start();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "DNS noi bo khong chay: %s", esp_err_to_name(err));
    }

    web_console::Notify("web server san sang: http://192.168.4.1 (AP AI_BOT) hoac http://ai_bot.local");
    ESP_LOGI(TAG, "web UI + API on :80, OTA routes attached, mDNS/DNS: http://ai_bot.local");
    return ESP_OK;
}

void Stop() {
    if (g_server != nullptr) {
        httpd_stop(g_server);
        g_server = nullptr;
    }
    ai_bot_dns::Stop();
    mdns_manager::Stop();
}

bool IsRunning() {
    return g_server != nullptr;
}

}  // namespace web_server
