#ifndef AI_BOT_MDNS_H
#define AI_BOT_MDNS_H

#include <esp_err.h>
#include <string>

namespace mdns_manager {

// Khoi dong mDNS service va advertise hostname cho web console
// Hostname mac dinh: "ai_bot" -> truy cap qua http://ai_bot.local
// Tra ve ESP_OK neu thanh cong
esp_err_t Start(const std::string& hostname = "ai_bot");

// Dung mDNS service
void Stop();

// Lay hostname hien tai
std::string GetHostname();

}  // namespace mdns_manager

#endif  // AI_BOT_MDNS_H
