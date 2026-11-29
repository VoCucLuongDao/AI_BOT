#pragma once

#include <esp_wifi.h>

/* Tra ve true chi khi STA thuc su dang associated.
 * WifiStation::IsConnected() chi doc event-group bit (co the stale),
 * con GetRssi()/GetChannel() goi ESP_ERROR_CHECK(esp_wifi_sta_get_ap_info)
 * -> abort() khi chua connect. Moi call site can so lieu RF phai check
 * bang ham nay truoc. */
inline bool WifiStaGetApInfo(wifi_ap_record_t* ap_info) {
    return ap_info != nullptr && esp_wifi_sta_get_ap_info(ap_info) == ESP_OK;
}
