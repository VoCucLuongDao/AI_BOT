#include "ai_bot_mdns.h"

#include <esp_log.h>
#include <esp_mac.h>
#include <mdns.h>
#include <string>

static const char* TAG = "ai_bot_mdns";

static std::string g_hostname;
static bool g_started = false;

namespace mdns_manager {

esp_err_t Start(const std::string& hostname) {
    if (g_started) {
        ESP_LOGW(TAG, "mDNS already started");
        return ESP_OK;
    }

    // Khoi tao mDNS
    esp_err_t err = mdns_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "mdns_init failed: %s", esp_err_to_name(err));
        return err;
    }

    // Dat hostname
    g_hostname = hostname;
    err = mdns_hostname_set(hostname.c_str());
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "mdns_hostname_set failed: %s", esp_err_to_name(err));
        return err;
    }

    // Dat instance name
    err = mdns_instance_name_set("AI_BOT Web Console");
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "mdns_instance_name_set failed: %s", esp_err_to_name(err));
        return err;
    }

    // Advertise HTTP service tren port 80
    err = mdns_service_add(NULL, "_http", "_tcp", 80, NULL, 0);
    if (err != ESP_OK) {
        /* Hostname van chay du service loi: khong duoc coi la Start that bai
         * (truoc day return err lam g_started=false va log WARN "mDNS start
         * failed" du ai_bot.local van phan giai duoc). */
        ESP_LOGW(TAG, "mdns_service_add failed: %s", esp_err_to_name(err));
    } else {
        // Advertise TXT record voi thong tin
        mdns_service_txt_item_set("_http", "_tcp", "path", "/");
        mdns_service_txt_item_set("_http", "_tcp", "description",
                                  "AI_BOT Web Console");
    }

    g_started = true;
    ESP_LOGI(TAG, "mDNS started: http://%s.local (AP AI_BOT 192.168.4.1)", hostname.c_str());
    return ESP_OK;
}

void Stop() {
    if (!g_started) {
        return;
    }
    mdns_free();
    g_started = false;
    ESP_LOGI(TAG, "mDNS stopped");
}

std::string GetHostname() {
    return g_hostname;
}

}  // namespace mdns_manager
