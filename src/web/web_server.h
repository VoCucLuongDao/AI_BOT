#ifndef WEB_SERVER_H
#define WEB_SERVER_H

#include <esp_err.h>

/*
 * Web server: giao dien cai dat + chat AI + dieu khien WROOM.
 *
 * Chay httpd tren port 80, bind 0.0.0.0. Cho phep truy cap tu ca:
 * - SoftAP 'AI_BOT' (http://192.168.4.1)
 * - STA network qua mDNS (http://ai_bot.local)
 * Khong can authentication theo yeu cau.
 *
 * Routes:
 *   GET  /                 trang UI nhung san (src/web/index.html)
 *   GET  /api/state        snapshot JSON: device/wifi/audio/bt/chat
 *   POST /api/chat         {"text":"..."}   -> Application::SendTextQuery
 *   POST /api/mic          {"enabled":bool}-> enable/disable microphone input
 *   POST /api/mic/test     {"enabled":bool}-> local mic loopback, never AI
 *   GET  /api/mic/signal   — recent filtered mic samples for waveform
 *   GET  /api/wifi/scan    (POST)           -> {"aps":[{ssid,rssi,channel}]}
 *   POST /api/wifi         {"ssid","password"} -> luu NVS + reboot
 *   POST /api/wifi/clear   {}                -> xoa WiFi da luu + reboot
 *   POST /api/ble/connect  {"name","arg?"}   -> ket noi WROOM, tu luu khi A2DP thanh cong
 *   POST /api/ble/remove   {"name"}          -> xoa mot BLE da luu
 *   POST /api/ble/clear    {}                -> xoa toan bo BLE da luu
 *   POST /api/audio        {"input","output"}-> doi AudioInput/OutputType
 *   POST /api/wroom        {"cmd":"..."}     -> forward lenh sang WROOM
 *   POST /api/reboot       {}                -> khoi dong lai
 *   GET  /ota /ota_upload /assets /assets_upload  (OTA, share cung httpd)
 *
 * Threading: moi handler chay trong httpd task. Handler KHONG block lau
 * (scan WiFi ~3s la ngoai le duy nhat, nam trong POST /api/wifi/scan).
 * Thay doi trang thai di qua Application::Schedule / API thread-safe san co.
 */
namespace web_server {

esp_err_t Start();
void Stop();
bool IsRunning();

}  // namespace web_server

#endif  // WEB_SERVER_H
