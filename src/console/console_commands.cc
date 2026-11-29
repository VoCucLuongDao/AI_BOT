#include "console_internal.h"

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <esp_wifi.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <ssid_manager.h>
#include <wifi_station.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "application.h"
#include "audio_codec.h"
#include "board.h"
#include "bt_link.h"
#include "device_state.h"
#include "s3_pcm_streamer.h"
#include "system_info.h"
#include "uart_console.h"

namespace console {

namespace {

const char* StateName(DeviceState state) {
    switch (state) {
        case kDeviceStateUnknown:        return "unknown";
        case kDeviceStateStarting:       return "starting";
        case kDeviceStateWifiConfiguring:return "wifi_configuring";
        case kDeviceStateIdle:           return "idle";
        case kDeviceStateConnecting:     return "connecting";
        case kDeviceStateListening:      return "listening";
        case kDeviceStateSpeaking:       return "speaking";
        case kDeviceStateUpgrading:      return "upgrading";
        case kDeviceStateActivating:     return "activating";
        case kDeviceStateAudioTesting:   return "audio_testing";
        case kDeviceStateFatalError:     return "fatal_error";
        default:                         return "?";
    }
}

void PrintConsoleMenu() {
    Print("===== Xiaozhi AI_BOT console (UART%d @ %d) =====",
          (int)CONSOLE_UART_NUM, (int)CONSOLE_UART_BAUD_RATE);
    Print("0) [cm00] Menu + danh sach lenh");
    Print("1) [cm01] Setting: WiFi (scan/nhap pass) + quet Bluetooth");
    Print("2) [cm02] Test: mic->WROOM / AI UART / voice AI->WROOM");
    Print("3) [cm03] Ngat ket noi: 1=Bluetooth 2=WiFi 3=ca hai");
    Print("4) [cm04] Trang thai ket noi + thong tin he thong");
    Print("5) [cm05] Am luong WROOM [0-100]");
}

void PrintHelp() {
    PrintConsoleMenu();
    Print("  media on|off     bat/tat mic + loa (voice hoac UART text)");
    Print("  wifi <ssid> <pw> luu WiFi roi khoi dong lai");
    Print("  mic_test [giay]    do muc mic INMP441 (RMS/peak)");
    Print("  micgain [dB]       xem/cai dat gain mic (6=mac dinh)");
    Print("  heapmap            dump block map PSRAM heap (debug corrupt)");
    Print("  help             danh sach lenh nay");
    Print("  q / quit         thoat option dang chay -> ve menu");
    Print("  AI: <cau hoi>    (chi khi media OFF) gui cau hoi toi AI");
    Print("  Lenh chu (status/devices/connect/stop/volume/...) forward sang WROOM.");
}

void PrintMusicHelp() {
    Print("---- Loa Bluetooth ESP32-WROOM (dieu khien qua Wi-Fi/TCP) ----");
    Print("  cm00                yeu cau WROOM in menu");
    Print("  cm02                quet Bluetooth -> xoa ds cu -> luu flash");
    Print("  connect <n|ten>     ket noi thiet bi (so thu tu hoac ten)");
    Print("  devices             liet ke thiet bi da quet/da luu");
    Print("  status              trang thai A2DP / Opus stream / TCP");
    Print("  stop                dung Opus stream, giu ket noi A2DP");
    Print("  disconnect          dung stream + ngat ket noi A2DP");
    Print("  pause | resume      tam dung / tiep tuc stream Opus");
    Print("  cm06 [0-100]       am luong WROOM (gain phan mem, luu NVS)");
    Print("  volume [0-100]     xem/cai dat am luong (tuong duong cm06)");
    Print("  ping                kiem tra duong Wi-Fi/TCP");
    Print("  (go truc tiep lenh, khong can tien to)");
}

class Cm02WorkflowGuard {
public:
    Cm02WorkflowGuard() {
        BtLink::SetCm02WorkflowActive(true);
    }

    ~Cm02WorkflowGuard() {
        BtLink::SetCm02WorkflowActive(false);
    }
};

/* Forward decls: cac ham WiFi/codec/media dinh nghia phia duoi file. */
void PrintWifiStatus();
void PrintWifiScan();
void SaveWifiAndReboot(const std::string& ssid, const std::string& password);
void ClearSavedWifi();
void SetMedia(bool enable);
AudioCodec* ConsoleAudioCodec();
const char* InputTypeLabel(AudioInputType t);
const char* OutputTypeLabel(AudioOutputType t);

/* Doi input/output type cua codec runtime (SelectableAudioCodec). */
bool SetAudioPath(AudioInputType in, AudioOutputType out, const char* what) {
    AudioCodec* codec = ConsoleAudioCodec();
    if (codec == nullptr) {
        Print("audio codec chua san sang");
        return false;
    }
    if (!codec->SetAudioInputType(in) || !codec->SetAudioOutputType(out)) {
        Print("audio path khong duoc codec hien tai ho tro");
        return false;
    }
    Print("%s: input=%s output=%s", what,
          InputTypeLabel(codec->GetAudioInputType()),
          OutputTypeLabel(codec->GetAudioOutputType()));
    return true;
}

struct WifiApItem {
    std::string ssid;
    int8_t rssi;
    uint8_t channel;
};

/* Scan AP, tra ve list da loc trung SSID va sap xep theo RSSI giam dan.
 * WifiStation tu scan ~10s/lan bang esp_wifi_scan_start(non-blocking) nen
 * scan thu cong co the dap ESP_ERR_WIFI_STATE - khi do doi scan dang chay
 * xong roi doc luon ket qua cua no. */
std::vector<WifiApItem> ScanWifiAps() {
    std::vector<WifiApItem> aps;

    /* cm03 co the da tat STA (che do AP-only). User vao cm01 la de cau
     * hinh WiFi moi nen bat lai STA luon - WifiStation se scan/connect
     * theo danh sach da luu ngay sau do. */
    wifi_mode_t mode;
    if (esp_wifi_get_mode(&mode) == ESP_OK && (mode & WIFI_MODE_STA) == 0) {
        Print("STA dang tat (AP-only) - bat lai de scan...");
        esp_wifi_set_mode(static_cast<wifi_mode_t>(WIFI_MODE_AP | WIFI_MODE_STA));
        vTaskDelay(pdMS_TO_TICKS(300));
    }

    if (WifiStation::GetInstance().IsConnected()) {
        Print("dang ket noi - scan se lam rot ket noi tam thoi...");
    }

    /* Tam dung auto-reconnect/scan-chain cua WifiStation: khi STA dang
     * retry cac mang da luu, moi scan_start deu bi driver abort -> 0 AP.
     * Resume() truoc khi return de khoi dong lai chu ky. */
    WifiStation::GetInstance().Suspend();
    /* Cho disconnect/auth attempt cu teardown xong (~300ms) truoc khi
     * scan - neu khong scan dau tien van bi abort -> 0 AP. */
    vTaskDelay(pdMS_TO_TICKS(300));

    wifi_scan_config_t config = {};
    config.show_hidden = true;

    for (int attempt = 0; attempt < 4 && aps.empty(); ++attempt) {
        const esp_err_t err = esp_wifi_scan_start(&config, true);
        if (err == ESP_ERR_WIFI_STATE) {
            /* Scan khac (WifiStation) dang chay: doi toi da ~2.5s cho no
             * xong, roi doc luon ket qua cua no trong driver. */
            for (int w = 0; w < 25; ++w) {
                vTaskDelay(pdMS_TO_TICKS(100));
                uint16_t n = 0;
                esp_wifi_scan_get_ap_num(&n);
                if (n > 0) {
                    break;
                }
            }
        } else if (err != ESP_OK) {
            Print("scan loi: %s", esp_err_to_name(err));
            break;
        }

        uint16_t count = 0;
        esp_wifi_scan_get_ap_num(&count);
        Print("scan #%d: err=%s ap_num=%u", attempt + 1,
              err == ESP_ERR_WIFI_STATE ? "in-progress" : esp_err_to_name(err),
              static_cast<unsigned>(count));
        if (count == 0) {
            if (attempt < 3) {
                vTaskDelay(pdMS_TO_TICKS(500));
            }
            continue;
        }
        auto* records = static_cast<wifi_ap_record_t*>(
            malloc(sizeof(wifi_ap_record_t) * count));
        if (records == nullptr) {
            Print("het bo nho de luu ket qua scan");
            break;
        }
        esp_wifi_scan_get_ap_records(&count, records);

        for (uint16_t i = 0; i < count; ++i) {
            const char* ssid = reinterpret_cast<const char*>(records[i].ssid);
            if (ssid[0] == '\0') {
                continue;
            }
            /* Giu lai BSS co tin hieu manh nhat cho moi SSID. */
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
            if (!dup) {
                aps.push_back({ssid, records[i].rssi, records[i].primary});
            }
        }
        free(records);
    }
    std::sort(aps.begin(), aps.end(),
              [](const WifiApItem& a, const WifiApItem& b) { return a.rssi > b.rssi; });
    WifiStation::GetInstance().Resume();
    return aps;
}

/* Tra ve password da luu cua ssid (rong neu chua co). */
std::string SavedWifiPassword(const std::string& ssid) {
    for (const auto& item : SsidManager::GetInstance().GetSsidList()) {
        if (item.ssid == ssid) {
            return item.password;
        }
    }
    return "";
}

/* Option 1: quet AP -> chon -> nhap password -> luu NVS -> STA tu connect.
 * SSID da ton tai thi AddSsid se ghi de password (update). */
void HandleWifiScanConnect() {
    const auto aps = ScanWifiAps();
    if (aps.empty()) {
        Print("khong thay AP nao");
        return;
    }

    const auto& saved = SsidManager::GetInstance().GetSsidList();
    Print("tim thay %d mang:", static_cast<int>(aps.size()));
    for (size_t i = 0; i < aps.size(); ++i) {
        const bool is_saved = std::any_of(
            saved.begin(), saved.end(),
            [&](const SsidItem& s) { return s.ssid == aps[i].ssid; });
        Print("  %2u) %-32s ch=%2d rssi=%4d%s",
              static_cast<unsigned>(i + 1), aps[i].ssid.c_str(),
              aps[i].channel, aps[i].rssi, is_saved ? "  [da luu]" : "");
    }

    int pick = 0;
    if (!PromptNumber("Chon mang (Enter/q = huy): ", 1,
                      static_cast<int>(aps.size()), &pick)) {
        return;
    }
    const std::string& ssid = aps[static_cast<size_t>(pick - 1)].ssid;
    const std::string old_pass = SavedWifiPassword(ssid);

    if (!old_pass.empty()) {
        PrintInline("Password moi (Enter = giu nguyen): ");
    } else {
        PrintInline("Password: ");
    }
    std::string pass;
    if (!ReadConsoleLine(&pass, 20000)) {
        return;
    }
    pass = Trim(pass);
    const std::string pass_lower = ToLowerCopy(pass);
    if (pass_lower == "q" || pass_lower == "quit") {
        Print("Da huy.");
        return;
    }
    if (pass.empty()) {
        if (!old_pass.empty()) {
            pass = old_pass;
        } else {
            Print("canh bao: password rong -> se thu ket noi mang mo (open)");
        }
    }
    if (pass.size() > 64) {
        Print("password qua dai (toi da 64 ky tu)");
        return;
    }

    /* Thu ket noi truoc (toi da ~15s): chi luu NVS khi connect + nhan IP
     * thanh cong, tranh ghi credential sai khien station scan mai khong
     * thay. TryConnect giu nguyen ket noi neu OK. */
    Print("dang thu ket noi toi '%s' (toi da ~15s)...", ssid.c_str());
    if (!WifiStation::GetInstance().TryConnect(ssid, pass, 15000)) {
        Print("KHONG ket noi duoc '%s' - khong luu.", ssid.c_str());
        Print("Kiem tra lai password, hoac thu mang khac.");
        return;
    }

    SsidManager::GetInstance().AddSsid(ssid, pass);
    Print("ket noi OK - da luu WiFi '%s'%s", ssid.c_str(),
          old_pass.empty() ? "" : " (cap nhat)");
}

/* Option 2: hien thi WiFi da luu, chon so de xoa (Enter/q = thoat). */
void HandleSavedWifiList() {
    auto& manager = SsidManager::GetInstance();
    for (;;) {
        const auto& list = manager.GetSsidList();
        if (list.empty()) {
            Print("Chua co WiFi nao duoc luu.");
            return;
        }
        Print("WiFi da luu:");
        for (size_t i = 0; i < list.size(); ++i) {
            Print("  %u) %s", static_cast<unsigned>(i), list[i].ssid.c_str());
        }
        PrintInline("Nhap so de xoa (Enter/q = thoat): ");
        std::string line;
        if (!ReadConsoleLine(&line, 20000)) {
            return;
        }
        line = Trim(line);
        const std::string lower = ToLowerCopy(line);
        if (line.empty() || lower == "q" || lower == "quit") {
            return;
        }
        char* end = nullptr;
        const long idx = std::strtol(line.c_str(), &end, 10);
        if (end == line.c_str() || *end != '\0' || idx < 0 ||
            idx >= static_cast<long>(list.size())) {
            Print("So khong hop le.");
            continue;
        }
        const std::string ssid = list[static_cast<size_t>(idx)].ssid;
        PrintInline(("Xac nhan xoa WiFi '" + ssid + "'? (y/N, q=thoat): ").c_str());
        std::string ans;
        if (!ReadConsoleLine(&ans, 20000)) {
            return;
        }
        ans = Trim(ans);
        const std::string ans_lower = ToLowerCopy(ans);
        if (ans_lower == "q" || ans_lower == "quit") {
            return;
        }
        if (ans != "y" && ans != "Y") {
            Print("Da huy xoa.");
            continue;
        }
        manager.RemoveSsid(static_cast<int>(idx));
        Print("da xoa '%s'", ssid.c_str());
    }
}

/* Cho su kien cm02 theo lat cat 300 ms de con poll ConsoleCancelRequested():
 * user go 'q'/ESC giua chung -> *user_cancel = true, tra ve false.
 * Tra ve true khi WaitForCm02Event nhan duoc event. */
bool WaitCm02EventCancellable(Cm02Event* event, int timeout_ms,
                              bool* user_cancel) {
    const int64_t deadline = esp_timer_get_time() +
                             static_cast<int64_t>(timeout_ms) * 1000;
    for (;;) {
        const int64_t remain_us = deadline - esp_timer_get_time();
        if (remain_us <= 0) {
            return false;
        }
        int slice_ms = static_cast<int>(remain_us / 1000);
        if (slice_ms > 300) {
            slice_ms = 300;
        }
        if (slice_ms < 1) {
            slice_ms = 1;
        }
        if (BtLink::WaitForCm02Event(event, slice_ms)) {
            return true;
        }
        if (ConsoleCancelRequested()) {
            if (user_cancel != nullptr) {
                *user_cancel = true;
            }
            return false;
        }
    }
}

/* Gui "disconnect" de WROOM huy connect/scan dang chay (flag
 * s_connect_cancel phia WROOM bat ngay khi lenh duoc enqueue). */
void CancelWroomConnect() {
    Print("Da huy - gui disconnect sang WROOM.");
    SendToWroom("disconnect");
}

/* cm01: 4 option — WiFi scan+connect / WiFi da luu / quet BT WROOM /
 * xem BT da luu. (Che do AP provisioning TienHuyIoT-XXXX da bi xoa.) */

/* cm02: quet Bluetooth tren WROOM. WROOM tu XOA danh sach cu, quet ~13-40 s,
 * luu NVS roi in danh sach (hien lai tren console qua [WROOM]). */
void HandleBtScan() {
    Cm02WorkflowGuard workflow;
    BtLink::ClearCm02Events();
    if (!SendToWroom("cm01")) {   /* WROOM moi: cm01 = quet BT */
        return;
    }
    Print("WROOM dang quet Bluetooth (~40s), danh sach se hien ben duoi...");
    Print("(go 'q' de huy)");
    Cm02Event event;
    bool user_cancel = false;
    if (!WaitCm02EventCancellable(&event, 90000, &user_cancel)) {
        if (user_cancel) {
            CancelWroomConnect();
        } else {
            Print("WROOM khong tra ket qua quet trong thoi gian cho.");
        }
        return;
    }
    if (event == Cm02Event::DevicesEmpty) {
        Print("Khong tim thay thiet bi Bluetooth nao.");
    }
    /* devices-ready: danh sach da duoc WROOM in qua cac dong [WROOM]. */
}

/* Gui "connect <arg>" sang WROOM (arg = so thu tu hoac ten thiet bi) va
 * cho ket qua connect-ok / connect-failed. */
bool ConnectBtDevice(const std::string& arg) {
    if (arg.empty()) {
        return false;
    }
    Cm02WorkflowGuard workflow;
    BtLink::ClearCm02Events();
    if (!SendToWroom("connect " + arg)) {
        return false;
    }
    Print("(go 'q' de huy ket noi)");
    Cm02Event event;
    bool user_cancel = false;
    if (!WaitCm02EventCancellable(&event, 90000, &user_cancel)) {
        if (user_cancel) {
            CancelWroomConnect();
        } else {
            Print("WROOM khong tra ket qua ket noi trong thoi gian cho.");
        }
        return false;
    }
    if (event == Cm02Event::ConnectOk) {
        return true;
    }
    Print("Ket noi Bluetooth that bai; xem thong bao [WROOM] o tren.");
    return false;
}

/* Hoi so thu tu / ten thiet bi BT roi ket noi A2DP (dung cho cm04/cm05). */
bool PromptAndConnectBt() {
    std::string dev;
    PrintInline("Nhap so thu tu hoac ten thiet bi (Enter/q = huy): ");
    if (!ReadConsoleLine(&dev, 30000)) {
        Print("(het thoi gian cho)");
        return false;
    }
    dev = Trim(dev);
    const std::string dev_lower = ToLowerCopy(dev);
    if (dev.empty() || dev_lower == "q" || dev_lower == "quit") {
        Print("Da huy.");
        return false;
    }
    return ConnectBtDevice(dev);
}

/* Cho WROOM broadcast 'a2dp: da ket noi' sau khi vua gui 'connect'.
 * Abort som neu TCP toi WROOM roi (khong the nhan broadcast nua) hoac
 * user go 'q'/ESC (*user_cancel = true). */
bool WaitA2dpConnected(int timeout_ms, bool* user_cancel) {
    const int64_t deadline = esp_timer_get_time() +
                             static_cast<int64_t>(timeout_ms) * 1000;
    while (esp_timer_get_time() < deadline) {
        if (!BtLink::WroomTcpConnected()) {
            return false;
        }
        if (BtLink::A2dpConnected()) {
            return true;
        }
        if (ConsoleCancelRequested()) {
            if (user_cancel != nullptr) {
                *user_cancel = true;
            }
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(200));
    }
    return BtLink::A2dpConnected();
}

/* Precondition cho test duong audio S3 -> WROOM -> loa BT:
 *  - A2DP da ket noi -> tra ve luon, vao test ngay.
 *  - Chua ket noi -> tu lay danh sach thiet bi WROOM da luu (lenh
 *    'devices' in qua console), hoi user chon so thu tu / ten, connect
 *    roi cho broadcast 'a2dp: da ket noi'. */
bool EnsureBtConnected() {
    if (BtLink::A2dpConnected()) {
        return true;
    }
    Print("A2DP chua ket noi toi loa Bluetooth.");
    Print("Dang lay danh sach thiet bi da luu tu WROOM...");
    BtLink::ResetDevicesListDone();
    if (!SendToWroom("devices")) {
        return false;
    }
    /* Cho WROOM in xong list (dong trailer) thay vi delay co dinh; abort
     * som neu TCP roi giua chung. */
    if (!BtLink::WaitDevicesList(10000)) {
        Print("WROOM khong tra device list (kiem tra TCP WROOM).");
        return false;
    }
    if (!PromptAndConnectBt()) {
        return false;
    }
    bool cancelled = false;
    if (!WaitA2dpConnected(15000, &cancelled)) {
        if (cancelled) {
            CancelWroomConnect();
        } else {
            Print("A2DP van chua ket noi; kiem tra log WROOM.");
        }
        return false;
    }
    return true;
}

/* Kiem tra STA that su dang associated (khong tin event group cua
 * WifiStation: no co the stale sau khi ta doi mode AP-only thu cong). */
bool WifiStaAssociated() {
    if (!WifiStation::GetInstance().IsConnected()) {
        return false;
    }
    wifi_ap_record_t ap;
    return esp_wifi_sta_get_ap_info(&ap) == ESP_OK;
}

/* Precondition cho moi test can AI server: WiFi STA phai da ket noi
 * (AI server nam tren internet; SoftAP 'AI_BOT' cho WROOM khong tinh). */
bool EnsureWifiForAi() {
    if (WifiStaAssociated()) {
        return true;
    }
    Print("AI server can WiFi STA nhung chua ket noi.");
    Print("Vao cm01 -> chon 1 de cai dat WiFi truoc.");
    return false;
}

/* Ma "cm00".."cm06" -> so menu. */
bool ParseMenuCode(const std::string& text, int* out) {
    if (out == nullptr) {
        return false;
    }
    if (text.size() == 4 && text[0] == 'c' && text[1] == 'm' &&
        std::isdigit(static_cast<unsigned char>(text[2])) &&
        std::isdigit(static_cast<unsigned char>(text[3]))) {
        *out = (text[2] - '0') * 10 + (text[3] - '0');
        return true;
    }
    return false;
}

/* cm02 - Test: 3 che do thu audio.
 *  1) mic -> bandpass/noise gate -> Opus -> WROOM -> giai nen -> loa BT
 *  2) AI qua UART text: input=uart, output=uart, media off
 *  3) he thong day du: mic -> AI server -> reply -> WROOM -> loa BT */
void HandleTestChoice(int choice) {
    switch (choice) {
    case 1: {   /* test device: mic -> Opus -> WROOM -> BT */
        if (S3PcmStreamer::IsActive()) {
            Print("Mic stream dang chay; go 'stop' de dung truoc.");
            return;
        }
        /* Precondition: phai co ket noi A2DP toi loa BT. */
        if (!EnsureBtConnected()) {
            return;
        }
        if (!SetAudioPath(AudioInputType::kInmp441, AudioOutputType::kWroom,
                          "audio path")) {
            SendToWroom("disconnect");
            return;
        }
        SetMedia(false);
        /* Media OFF lam AudioService tat input sau 15 s; MicStep se tu
         * EnableInput(true) lai moi vong doc nen mic van chay. */
        if (!S3PcmStreamer::StartMic()) {
            Print("Khong khoi dong duoc mic stream.");
            SendToWroom("disconnect");
            return;
        }
        Print("Test device: noi vao INMP441, giong se phat qua loa Bluetooth.");
        Print("Dung: 'stop' (giu ket noi) hoac 'disconnect'.");
        return;
    }

    case 2: {   /* test AI: input=uart, output=uart, media off */
        if (S3PcmStreamer::IsActive()) {
            Print("Mic stream dang chay; go 'stop' de dung truoc.");
            return;
        }
        /* Precondition: AI server can WiFi STA. */
        if (!EnsureWifiForAi()) {
            return;
        }
        if (!SetAudioPath(AudioInputType::kUart, AudioOutputType::kUart,
                          "audio path")) {
            return;
        }
        SetMedia(false);
        Print("Test AI: chat bang text - go 'AI: <cau hoi>' roi Enter de hoi AI.");
        return;
    }

    case 3: {   /* test he thong: mic -> AI server -> WROOM -> BT */
        if (S3PcmStreamer::IsActive()) {
            Print("Mic stream dang chay; go 'stop' de dung truoc.");
            return;
        }
        /* Precondition: AI server can WiFi STA + audio ra loa can A2DP. */
        if (!EnsureWifiForAi() || !EnsureBtConnected()) {
            return;
        }
        if (!SetAudioPath(AudioInputType::kInmp441, AudioOutputType::kWroom,
                          "audio path")) {
            SendToWroom("disconnect");
            return;
        }
        SetMedia(true);
        Print("Test he thong: noi 'hi ESP' hoac nhan nut de noi chuyen;");
        Print("AI tra loi se phat qua loa Bluetooth (WROOM).");
        return;
    }

    default:
        return;
    }
}

/* cm04 - trang thai ket noi + thong tin lien quan. */
void PrintLinkStatus() {
    Print("---- Trang thai ket noi ----");
    auto& station = WifiStation::GetInstance();
    if (WifiStaAssociated()) {
        Print("WiFi STA : CONNECTED  ssid=%s  ip=%s  rssi=%d",
              station.GetSsid().c_str(), station.GetIpAddress().c_str(),
              static_cast<int>(station.GetRssi()));
    } else if (station.IsConnected()) {
        Print("WiFi STA : dang ngat thu cong (che do AP-only)");
    } else {
        Print("WiFi STA : chua ket noi");
    }
    Print("SoftAP   : '%s' TCP :%u  ->  %s",
          BT_LINK_AP_SSID, static_cast<unsigned>(BT_LINK_TCP_PORT),
          BtLink::IsReady() ? "san sang" : "chua san sang");
    Print("WROOM    : %s", BtLink::HeardWroom() ? "da lien lac" : "chua thay");
    Print("A2DP-ready: %s", BtLink::OpusA2dpReady() ? "co" : "chua");
    Print("Mic stream: %s", S3PcmStreamer::IsActive() ? "dang chay" : "dung");
    if (App() != nullptr) {
        Print("Device   : %s   media=%s",
              StateName(App()->GetDeviceState()),
              App()->IsMediaEnabled() ? "ON" : "OFF");
    }
    AudioCodec* codec = ConsoleAudioCodec();
    if (codec != nullptr) {
        Print("Audio    : input=%s output=%s",
              InputTypeLabel(codec->GetAudioInputType()),
              OutputTypeLabel(codec->GetAudioOutputType()));
    }
}

/* Thuc hien 1 muc menu cm00..cm05 tren console S3.
 * `rest` = phan tham so sau ma menu (vd "cm05 50" -> rest="50"). */
void HandleCmMenu(int menu, const std::string& rest) {
    switch (menu) {
    case 0:     /* menu + danh sach lenh (PrintHelp da gom menu) */
        PrintHelp();
        return;

    case 1: {   /* Setting: WiFi scan/quan ly + Bluetooth WROOM */
        Print("---- Setting ----");
        Print("1) WiFi: quet AP -> chon -> password -> thu connect -> luu neu OK");
        Print("2) WiFi da luu (xem / xoa)");
        Print("3) Quet Bluetooth tren WROOM -> xoa ds cu -> luu neu OK");
        Print("4) Bluetooth da luu (chi xem)");
        int c = 0;
        if (!PromptNumber("Chon (Enter/q = huy): ", 1, 4, &c)) {
            return;
        }
        switch (c) {
        case 1:
            PrintWifiStatus();
            HandleWifiScanConnect();
            break;
        case 2:
            PrintWifiStatus();
            HandleSavedWifiList();
            break;
        case 3:
            HandleBtScan();
            break;
        case 4:
            /* WROOM in danh sach thiet bi da luu qua cac dong [WROOM]. */
            SendToWroom("devices");
            break;
        default:
            break;
        }
        return;
    }

    case 2: {   /* Test: chon 1 trong 3 che do */
        Print("---- Test ----");
        Print("1) Mic -> loc/noise gate -> Opus -> WROOM -> loa BT");
        Print("2) AI qua UART text (media off)");
        Print("3) He thong: mic -> AI server -> WROOM -> loa BT");
        int c = 0;
        if (!PromptNumber("Chon (Enter/q = huy): ", 1, 3, &c)) {
            return;
        }
        HandleTestChoice(c);
        return;
    }

    case 3: {   /* Ngat ket noi: 1=BT 2=WiFi STA 3=ca hai */
        int c = 0;
        if (!PromptNumber("Ngat: 1=Bluetooth 2=WiFi 3=ca hai (Enter/q = huy): ",
                          1, 3, &c)) {
            return;
        }
        if (c == 1 || c == 3) {
            if (S3PcmStreamer::IsActive()) {
                S3PcmStreamer::Stop();
            }
            SendToWroom("disconnect");
            Print("Da ngat ket noi Bluetooth (WROOM).");
        }
        if (c == 2 || c == 3) {
            /* TA chi ha STA, giu SoftAP 'AI_BOT' cho WROOM. Dung
             * esp_wifi_set_mode(AP): ngat STA ma KHONG ban event
             * STA_DISCONNECTED -> WifiStation khong tu reconnect
             * (esp_wifi_disconnect() bi no reconnect lai ngay). */
            esp_err_t err = esp_wifi_set_mode(WIFI_MODE_AP);
            Print("Ngat WiFi STA: %s (SoftAP + link WROOM giu nguyen)",
                  err == ESP_OK ? "OK" : esp_err_to_name(err));
            if (err == ESP_OK) {
                Print("Noi lai WiFi: cm01 -> cai dat, hoac 'wifi <ssid> <pw>'.");
            }
        }
        return;
    }

    case 4:     /* trang thai ket noi + thong tin */
        PrintLinkStatus();
        return;

    case 5: {   /* am luong WROOM: cm05 [0-100] hoac hoi so */
        int v = -1;
        if (!rest.empty()) {
            /* Parse strict: 'cm05 abc' khong duoc thanh volume 0 (atoi=0). */
            char* end = nullptr;
            const long val = std::strtol(rest.c_str(), &end, 10);
            if (end != rest.c_str() && *end == '\0') {
                v = static_cast<int>(val);
            } else {
                Print("Tham so khong hop le: '%s' (can so 0-100).", rest.c_str());
                return;
            }
        }
        if (v < 0 || v > 100) {
            if (!PromptNumber("Am luong WROOM 0-100 (Enter/q = huy): ",
                              0, 100, &v)) {
                return;
            }
        }
        SendToWroom("cm04 " + std::to_string(v));   /* WROOM cm04 = volume */
        return;
    }

    default:
        Print("Ma menu '%02d' khong hop le (cm00..cm05).", menu);
        return;
    }
}

/* `args` la phan sau 'bt'/'speaker' (hoac ca dong khi go truc tiep).
 * Nhan ma menu "cm00".."cm06" hoac lenh chu forward sang WROOM. */
void HandleMusicCommand(const std::string& args_in) {
    const std::string args = Trim(args_in);
    const std::string sub = ToLowerCopy(args);

    if (sub == "help" || sub == "?") {
        PrintMusicHelp();
        return;
    }

    /* Tach token dau: "cm02" -> head "cm02", rest "". */
    std::string head = sub;
    std::string rest;
    const auto space = sub.find(' ');
    if (space != std::string::npos) {
        head = sub.substr(0, space);
        rest = Trim(sub.substr(space + 1));
    }

    if (head.size() == 1 && std::isdigit(static_cast<unsigned char>(head[0]))) {
        Print("So menu don khong duoc ho tro; hay dung cm00..cm05 hoac lenh chu.");
        return;
    }

    int menu = -1;
    if (ParseMenuCode(head, &menu)) {
        if (menu <= 5) {
            HandleCmMenu(menu, rest);
        } else {
            Print("Ma menu '%s' khong hop le (cm00..cm05).", head.c_str());
        }
        return;
    }

    /* ---- Lenh chu: gui nguyen van cho WROOM ---- */
    SendToWroom(args);
}

/* Lenh go truc tiep (khong co tien to 'music'), giong console cua WROOM.
 * Tra ve true neu da xu ly. */
bool HandleBareMusicCommand(const std::string& cmd) {
    /* Ma menu dung chung voi WROOM: cm00..cm05 (co the kem tham so). */
    if (StartsWith(cmd, "cm") && cmd.size() >= 4 &&
        std::isdigit(static_cast<unsigned char>(cmd[2])) &&
        std::isdigit(static_cast<unsigned char>(cmd[3])) &&
        (cmd.size() == 4 || cmd[4] == ' ')) {
        HandleMusicCommand(cmd);
        return true;
    }

    static const char* kExact[] = {
        "status", "devices", "scan", "connect", "stop", "disconnect",
        "pause", "resume", "continue", "ping", "help", "volume", "vol",
    };
    for (const char* command : kExact) {
        if (cmd == command) {
            HandleMusicCommand(cmd);
            return true;
        }
    }

    if (StartsWith(cmd, "connect ") || StartsWith(cmd, "volume ") ||
        StartsWith(cmd, "vol ")) {
        HandleMusicCommand(cmd);
        return true;
    }
    return false;
}

void PrintMedia() {
    if (App() == nullptr) {
        Print("application not ready");
        return;
    }
    Print("media: %s   (%s)", App()->IsMediaEnabled() ? "ON" : "OFF",
          App()->IsMediaEnabled() ? "voice: mic + speaker"
                                  : "text: UART only, mic + speaker off");
}

void SetMedia(bool enable) {
    if (App() == nullptr) {
        Print("application not ready");
        return;
    }
    /* Voice chat can AI server tren internet -> bat buoc WiFi STA.
     * Chi SoftAP 'AI_BOT' (cho WROOM) khong du. Chan o day de mic/wake-word
     * khong chay vo ich khi chua co mang. */
    if (enable && !WifiStaAssociated()) {
        Print("media ON can WiFi STA nhung chua ket noi.");
        Print("Vao cm01 -> chon 1 de cai dat WiFi, hoac 'wifi <ssid> <password>'.");
        return;
    }
    App()->SetMediaEnabled(enable);
    if (enable) {
        Print("media ON  -> noi 'hi ESP' hoac nhan nut de noi chuyen");
    } else {
        Print("media OFF -> go 'AI: <cau hoi>' roi Enter de chat bang text");
    }
}

/* 'q'/'quit': thoat option dang chay -> ve trang thai menu.
 * - Dung mic stream (cm04) neu dang chay.
 * - Bao WROOM dung stream Opus (cm04/cm05).
 * - Tat media + dua audio path ve uart/uart (cm03/cm05). */
void HandleQuit() {
    bool did = false;
    if (S3PcmStreamer::IsActive()) {
        S3PcmStreamer::Stop();
        did = true;
    }
    if (SendToWroom("stop")) {
        did = true;
    }
    if (App() != nullptr && App()->IsMediaEnabled()) {
        SetMedia(false);
        did = true;
    }
    if (SetAudioPath(AudioInputType::kUart, AudioOutputType::kUart,
                     "audio path")) {
        did = true;
    }
    Print(did ? "Da thoat ve menu (cm00 de xem lai)."
              : "Dang o trang thai menu.");
}

void PrintWifiStatus() {
    auto& station = WifiStation::GetInstance();
    auto& manager = SsidManager::GetInstance();
    const auto& list = manager.GetSsidList();

    if (WifiStaAssociated()) {
        Print("wifi: CONNECTED");
        Print("  ssid: %s", station.GetSsid().c_str());
        Print("  ip  : %s", station.GetIpAddress().c_str());
        Print("  rssi: %d dBm", static_cast<int>(station.GetRssi()));
    } else if (station.IsConnected()) {
        Print("wifi: NOT associated (che do AP-only, STA da tat)");
    } else {
        Print("wifi: NOT connected");
    }

    Print("  da luu %d mang:", static_cast<int>(list.size()));
    for (size_t i = 0; i < list.size(); i++) {
        Print("   [%d] %s", static_cast<int>(i), list[i].ssid.c_str());
    }
    if (list.empty()) {
        Print("   (chua co) -> go: wifi <ssid> <password>");
    }
}

void PrintDeviceInfo() {
    auto& board = Board::GetInstance();
    auto& station = WifiStation::GetInstance();

    Print("---- thong tin thiet bi ----");
    Print("  board      : %s", board.GetBoardType().c_str());
    Print("  firmware   : %s", SystemInfo::GetUserAgent().c_str());
    Print("  chip       : %s", SystemInfo::GetChipModelName().c_str());
    Print("  Device-Id  : %s", SystemInfo::GetMacAddress().c_str());
    Print("  Client-Id  : %s", board.GetUuid().c_str());
    if (WifiStaAssociated()) {
        Print("  wifi       : %s  ip %s", station.GetSsid().c_str(),
              station.GetIpAddress().c_str());
    } else {
        Print("  wifi       : not connected");
    }
    if (App() != nullptr) {
        const std::string code = App()->GetActivationCode();
        if (!code.empty()) {
            Print("  ma kich hoat: %s  (nhap tai xiaozhi.me)", code.c_str());
        }
    }
    Print("  (Device-Id = dia chi MAC WiFi, Client-Id = UUID luu trong NVS)");
}

void PrintWifiScan() {
    wifi_scan_config_t config = {};
    config.show_hidden = true;  // SSID an (hidden) cung phai thay

    if (WifiStation::GetInstance().IsConnected()) {
        Print("dang ket noi - scan se lam rot ket noi tam thoi...");
    }

    esp_err_t err = esp_wifi_scan_start(&config, true);
    if (err != ESP_OK) {
        Print("scan loi: %s (wifi chua san sang, thu lai sau vai giay)", esp_err_to_name(err));
        return;
    }

    uint16_t count = 0;
    esp_wifi_scan_get_ap_num(&count);
    if (count == 0) {
        Print("khong thay AP nao");
        return;
    }

    auto* records = static_cast<wifi_ap_record_t*>(malloc(sizeof(wifi_ap_record_t) * count));
    if (records == nullptr) {
        Print("het bo nho de luu ket qua scan");
        return;
    }
    esp_wifi_scan_get_ap_records(&count, records);

    Print("tim thay %d AP:", static_cast<int>(count));
    for (uint16_t i = 0; i < count; i++) {
        Print("  %-32s ch=%2d rssi=%4d auth=%d", reinterpret_cast<const char*>(records[i].ssid),
              records[i].primary, records[i].rssi, static_cast<int>(records[i].authmode));
    }
    free(records);
}

void SaveWifiAndReboot(const std::string& ssid, const std::string& password) {
    if (ssid.empty() || ssid.size() > 32) {
        Print("ssid khong hop le (1..32 ky tu)");
        return;
    }
    if (password.size() > 64) {
        Print("password qua dai (toi da 64 ky tu)");
        return;
    }
    if (password.empty()) {
        Print("canh bao: password rong -> se thu ket noi mang mo (open)");
    }

    SsidManager::GetInstance().AddSsid(ssid, password);
    Print("da luu WiFi '%s' vao NVS", ssid.c_str());
    Print("khoi dong lai de ket noi...");
    RebootSoon();
}

void ClearSavedWifi() {
    SsidManager::GetInstance().Clear();
    Print("da xoa danh sach WiFi da luu, khoi dong lai...");
    RebootSoon();
}

/* wifi | wifi status | wifi scan | wifi <ssid> <password> | wifi ap | wifi clear */
void HandleWifiCommand(const std::string& command, const std::string& raw_line) {
    if (command == "wifi" || command == "w" || command == "wifi status") {
        PrintWifiStatus();
        return;
    }
    if (command == "wifi scan" || command == "wifi s") {
        PrintWifiScan();
        return;
    }
    if (command == "wifi ap") {
        Print("che do AP cau hinh da bi xoa - dung 'wifi <ssid> <password>'");
        return;
    }
    if (command == "wifi clear" || command == "wifi reset") {
        ClearSavedWifi();
        return;
    }

    // wifi <ssid> <password>  (lay tu dong goc de giu nguyen chu hoa/thuong)
    const auto space = raw_line.find(' ');
    if (space == std::string::npos) {
        Print("usage: wifi <ssid> <password>   |   wifi   |   wifi scan   |   wifi ap");
        return;
    }
    const std::string args = Trim(raw_line.substr(space + 1));
    const auto split = args.find(' ');
    const std::string ssid = Trim(split == std::string::npos ? args : args.substr(0, split));
    const std::string password = split == std::string::npos ? "" : Trim(args.substr(split + 1));
    SaveWifiAndReboot(ssid, password);
}

/* input_type / output_type: xem hoac doi kien truc audio luc runtime.
 * Cac codec tinh (khong phai SelectableAudioCodec) tra false -> bao khong
 * ho tro. Ten goi: input uart|mic|inmp441|es8311;
 * output uart|wroom|bluetooth|bt|spk|max98357|es8311. */
AudioCodec* ConsoleAudioCodec() {
    return Board::GetInstance().GetAudioCodec();
}

const char* InputTypeLabel(AudioInputType t) {
    switch (t) {
        case AudioInputType::kUart:    return "uart";
        case AudioInputType::kInmp441: return "mic";
        case AudioInputType::kEs8311:  return "es8311";
        default:                       return "none";
    }
}

const char* OutputTypeLabel(AudioOutputType t) {
    switch (t) {
        case AudioOutputType::kUart:     return "uart";
        case AudioOutputType::kWroom:    return "wroom";
        case AudioOutputType::kMax98357: return "spk";
        case AudioOutputType::kEs8311:   return "es8311";
        default:                         return "none";
    }
}

bool ParseInputTypeName(const std::string& name, AudioInputType* out) {
    if (name == "uart") {
        *out = AudioInputType::kUart;
    } else if (name == "mic" || name == "inmp441") {
        *out = AudioInputType::kInmp441;
    } else if (name == "es8311") {
        *out = AudioInputType::kEs8311;
    } else {
        return false;
    }
    return true;
}

bool ParseOutputTypeName(const std::string& name, AudioOutputType* out) {
    if (name == "uart") {
        *out = AudioOutputType::kUart;
    } else if (name == "wroom" || name == "bluetooth" || name == "bt") {
        *out = AudioOutputType::kWroom;
    } else if (name == "spk" || name == "max98357") {
        *out = AudioOutputType::kMax98357;
    } else if (name == "es8311") {
        *out = AudioOutputType::kEs8311;
    } else {
        return false;
    }
    return true;
}

void HandleAudioTypeCommand(const std::string& cmd) {
    AudioCodec* codec = ConsoleAudioCodec();
    if (codec == nullptr) {
        Print("audio codec chua san sang");
        return;
    }

    const bool is_input = StartsWith(cmd, "input_type");
    std::string arg;
    if (is_input) {
        arg = Trim(cmd.substr(10));
    } else {
        arg = Trim(cmd.substr(11));
    }
    arg = ToLowerCopy(arg);

    if (is_input) {
        if (arg.empty()) {
            Print("input_type       hien tai: %s",
                  InputTypeLabel(codec->GetAudioInputType()));
            Print("usage: input_type uart | input_type mic");
            return;
        }
        AudioInputType t;
        if (!ParseInputTypeName(arg, &t)) {
            Print("input_type '%s' khong hop le. Dung: uart | mic", arg.c_str());
            return;
        }
        if (codec->SetAudioInputType(t)) {
            Print("input_type -> %s", InputTypeLabel(t));
        } else {
            Print("input_type '%s' khong duoc codec hien tai ho tro", arg.c_str());
        }
        return;
    }

    /* output_type */
    if (arg.empty()) {
        Print("output_type      hien tai: %s",
              OutputTypeLabel(codec->GetAudioOutputType()));
        Print("usage: output_type uart | output_type wroom | output_type spk");
        return;
    }
    AudioOutputType t;
    if (!ParseOutputTypeName(arg, &t)) {
        Print("output_type '%s' khong hop le. Dung: uart | wroom | spk",
              arg.c_str());
        return;
    }
    if (codec->SetAudioOutputType(t)) {
        Print("output_type -> %s", OutputTypeLabel(t));
    } else {
        Print("output_type '%s' khong duoc codec hien tai ho tro", arg.c_str());
    }
}

/* mic_test [giay]: doc mic (INMP441) trong N giay, in RMS/max level ra UART
 * de kiem tra mic + wiring ma khong can server. Mac dinh 3 giay. */
void HandleMicTestCommand(const std::string& arg) {
    AudioCodec* codec = ConsoleAudioCodec();
    if (codec == nullptr) {
        Print("audio codec chua san sang");
        return;
    }
    if (codec->GetAudioInputType() != AudioInputType::kInmp441) {
        Print("input_type hien tai khong phai mic; go 'input_type mic' truoc.");
        return;
    }
    int seconds = 3;
    if (!arg.empty()) {
        seconds = std::atoi(arg.c_str());
        seconds = std::clamp(seconds, 1, 15);
    }
    Print("mic_test: doc %d giay... (noi thu vao mic)", seconds);

    std::vector<int16_t> buf(512);
    const int64_t deadline = esp_timer_get_time() +
                             static_cast<int64_t>(seconds) * 1000000LL;
    uint32_t blocks = 0;
    double sum_sq = 0.0;
    int16_t peak = 0;
    while (esp_timer_get_time() < deadline) {
        if (!codec->InputData(buf)) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        for (int16_t s : buf) {
            const int v = s < 0 ? -static_cast<int>(s) : s;
            if (v > peak) {
                peak = static_cast<int16_t>(v);
            }
            sum_sq += static_cast<double>(s) * s;
        }
        ++blocks;
    }
    const double rms = (blocks > 0)
        ? std::sqrt(sum_sq / (static_cast<double>(blocks) * buf.size()))
        : 0.0;
    Print("mic_test xong: %u block, RMS=%.0f, peak=%d / 32767", blocks, rms,
          static_cast<int>(peak));
    if (rms < 30.0) {
        Print("-> Mic gan nhu im lang. Kiem tra VDD 3V3, GND, SCK=GPIO5, WS=GPIO7, SD=GPIO6, L/R=GND.");
    } else if (rms < 300.0) {
        Print("-> Co tin hieu nhung yeu. Thu noi to gan hon hoac kiem tra gain.");
    } else {
        Print("-> Mic hoat dong tot.");
    }
}

/* micgain [dB]: xem/cai dat gain mic INMP441 luc runtime (khong can
 * rebuild). input_gain_ tinh bang dB, tuyen tinh hoa trong Read. */
void HandleMicGainCommand(const std::string& arg) {
    AudioCodec* codec = ConsoleAudioCodec();
    if (codec == nullptr) {
        Print("audio codec chua san sang");
        return;
    }
    if (arg.empty()) {
        Print("micgain hien tai: %.1f dB", codec->input_gain());
        Print("usage: micgain <dB>   (6=mac dinh ~2x; 9-12 neu bat xa; >14 de clip)");
        return;
    }
    char* end = nullptr;
    const float v = std::strtof(arg.c_str(), &end);
    if (end == arg.c_str() || *end != '\0') {
        Print("micgain '%s' khong hop le (can so dB).", arg.c_str());
        return;
    }
    codec->SetInputGain(std::clamp(v, 0.0f, 30.0f));
    Print("micgain -> %.1f dB", codec->input_gain());
}

/* heapmap: dump block map PSRAM heap. Implementation trong uart_console.cc
 * (console::DumpPsramHeapMap) de watchdog cung dung chung khi phat hien
 * corrupt - can map DUNG trang thai luc corrupt, khong phai luc user go
 * lenh. */
void HandleHeapMapCommand() {
    DumpPsramHeapMap();
}

}  // namespace

void HandleLine(const std::string& raw_line) {
    const std::string line = Trim(raw_line);
    std::string cmd;
    cmd.reserve(line.size());
    for (char c : line) {
        cmd.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }

    if (cmd == "help" || cmd == "h" || cmd == "?") {
        PrintHelp();
        return;
    }

    if (cmd == "state" || cmd == "s") {
        if (App() != nullptr) {
            Print("state: %s", StateName(App()->GetDeviceState()));
        }
        return;
    }

    if (cmd == "device" || cmd == "info" || cmd == "id" || cmd == "mac") {
        PrintDeviceInfo();
        return;
    }

    if (cmd == "media" || cmd == "m") {
        PrintMedia();
        return;
    }

    if (StartsWith(cmd, "media ") || StartsWith(cmd, "m ")) {
        std::string arg = cmd.substr(cmd.find(' ') + 1);
        // Trim surrounding spaces
        const auto first = arg.find_first_not_of(" \t");
        const auto last = arg.find_last_not_of(" \t");
        arg = (first == std::string::npos) ? "" : arg.substr(first, last - first + 1);

        if (arg == "on" || arg == "1" || arg == "enable" || arg == "voice") {
            SetMedia(true);
        } else if (arg == "off" || arg == "0" || arg == "disable" || arg == "text") {
            SetMedia(false);
        } else if (arg == "toggle") {
            if (App() != nullptr) {
                SetMedia(!App()->IsMediaEnabled());
            }
        } else {
            Print("usage: media on | media off | media toggle | media");
        }
        return;
    }

    // WiFi commands must work in both media modes (they are not AI questions).
    if (cmd == "w" || cmd == "wifi" || StartsWith(cmd, "wifi ")) {
        HandleWifiCommand(cmd, line);
        return;
    }

    // Do muc mic INMP441 (chi khi input_type=mic).
    if (cmd == "mic_test" || StartsWith(cmd, "mic_test ")) {
        HandleMicTestCommand(cmd == "mic_test" ? "" : Trim(cmd.substr(9)));
        return;
    }

    // Gain mic INMP441 (dB) - chinh live, khong anh huong WiFi/WROOM.
    if (cmd == "micgain" || StartsWith(cmd, "micgain ")) {
        HandleMicGainCommand(cmd == "micgain" ? "" : Trim(cmd.substr(8)));
        return;
    }

    // Dump block map PSRAM heap (debug heap corrupt).
    if (cmd == "heapmap") {
        HandleHeapMapCommand();
        return;
    }

    // Doi chieu tieng dong luc runtime (SelectableAudioCodec).
    if (cmd == "input_type" || StartsWith(cmd, "input_type ") ||
        cmd == "output_type" || StartsWith(cmd, "output_type ")) {
        HandleAudioTypeCommand(cmd);
        return;
    }

    // Bluetooth speaker control is forwarded over Wi-Fi/TCP. Commands use cmNN
    // or text on UART and Wi-Fi/TCP; bare menu numbers are not commands.
    // Must be checked before the AI-text fallback.
    if (cmd.size() == 1 && std::isdigit(static_cast<unsigned char>(cmd[0]))) {
        Print("So menu don khong duoc ho tro; hay dung cm00..cm05 hoac lenh chu.");
        return;
    }
    if (StartsWith(cmd, "bt ") || StartsWith(cmd, "speaker ")) {
        HandleMusicCommand(line.substr(line.find(' ') + 1));
        return;
    }
    if (cmd == "q" || cmd == "quit") {
        HandleQuit();
        return;
    }
    /* 'stop'/'disconnect' phai dung ca mic stream local (cm04) chu khong
     * chi forward sang WROOM. */
    if (cmd == "stop") {
        if (S3PcmStreamer::IsActive()) {
            S3PcmStreamer::Stop();
            Print("Da dung mic stream.");
        }
        SendToWroom("stop");
        return;
    }
    if (cmd == "pcmtx drop" || cmd == "pcmtx send") {
        const bool drop = cmd == "pcmtx drop";
        S3PcmStreamer::SetDropOpusData(drop);
        Print("pcmtx: %s OPUS_DATA%s", drop ? "DROP" : "SEND",
              drop ? " (chi encode, khong gui TCP)" : " (gui TCP binh thuong)");
        return;
    }
    if (cmd == "disconnect") {
        if (S3PcmStreamer::IsActive()) {
            S3PcmStreamer::Stop();
        }
        SendToWroom("disconnect");
        Print("Da ngat ket noi Bluetooth.");
        return;
    }
    if (HandleBareMusicCommand(cmd)) {
        return;
    }

    if (StartsWith(cmd, "ai:")) {
        const std::string question = Trim(line.substr(3));
        if (question.empty()) {
            Print("usage: AI: <cau hoi>");
            return;
        }
        if (App() == nullptr) {
            Print("application not ready");
            return;
        }
        if (App()->IsMediaEnabled()) {
            Print("media dang ON - hay noi voi thiet bi, hoac go 'media off' de chat bang text");
            return;
        }

        Print("> %s", question.c_str());
        App()->SendTextQuery(question);
        return;
    }

    Print("Khong nhan dang lenh. Cau hoi AI phai bat dau bang 'AI:'; go 'help' de xem lenh.");
}

}  // namespace console
