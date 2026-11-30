#include "ble_store.h"

#include <algorithm>
#include <cstdio>
#include <mutex>

#include <esp_timer.h>

#include "settings.h"

namespace {

constexpr const char* kNvsNamespace = "ble";
constexpr const char* kNvsKey = "devs";
constexpr size_t kMaxDevices = 8;
constexpr size_t kMaxNameLen = 32;
constexpr int64_t kPendingTimeoutUs = 120 * 1000 * 1000;   /* 120 s */

std::mutex g_mutex;
std::vector<std::string> g_devices;      /* cache, moi nhat dung dau list */
bool g_loaded = false;
std::string g_pending_name;
int64_t g_pending_us = 0;

std::string Sanitize(const std::string& name) {
    std::string out;
    out.reserve(name.size());
    for (char c : name) {
        /* Bo ky tu dieu khien/newline; giu space va dau tieng Viet. */
        if (c == '\n' || c == '\r' || c == '\t') continue;
        out.push_back(c);
    }
    while (!out.empty() && out.front() == ' ') out.erase(out.begin());
    while (!out.empty() && out.back() == ' ') out.pop_back();
    if (out.size() > kMaxNameLen) out.resize(kMaxNameLen);
    return out;
}

void LoadLocked() {
    if (g_loaded) return;
    g_loaded = true;
    Settings settings(kNvsNamespace, false);
    const std::string blob = settings.GetString(kNvsKey);
    size_t pos = 0;
    while (pos <= blob.size()) {
        const size_t nl = blob.find('\n', pos);
        const std::string item = Sanitize(
            blob.substr(pos, nl == std::string::npos ? std::string::npos
                                                    : nl - pos));
        if (!item.empty() &&
            std::find(g_devices.begin(), g_devices.end(), item) == g_devices.end()) {
            g_devices.push_back(item);
        }
        if (nl == std::string::npos) break;
        pos = nl + 1;
    }
}

void SaveLocked() {
    Settings settings(kNvsNamespace, true);
    std::string blob;
    for (size_t i = 0; i < g_devices.size(); ++i) {
        if (i) blob += '\n';
        blob += g_devices[i];
    }
    settings.SetString(kNvsKey, blob);
}

}  // namespace

namespace ble_store {

std::vector<std::string> List() {
    std::lock_guard<std::mutex> lock(g_mutex);
    LoadLocked();
    return g_devices;
}

bool Add(const std::string& name) {
    const std::string clean = Sanitize(name);
    if (clean.empty()) return false;
    std::lock_guard<std::mutex> lock(g_mutex);
    LoadLocked();
    g_devices.erase(std::remove(g_devices.begin(), g_devices.end(), clean),
                    g_devices.end());
    g_devices.insert(g_devices.begin(), clean);
    if (g_devices.size() > kMaxDevices) g_devices.resize(kMaxDevices);
    SaveLocked();
    return true;
}

bool Remove(const std::string& name) {
    const std::string clean = Sanitize(name);
    std::lock_guard<std::mutex> lock(g_mutex);
    LoadLocked();
    const auto it = std::find(g_devices.begin(), g_devices.end(), clean);
    if (it == g_devices.end()) return false;
    g_devices.erase(it);
    SaveLocked();
    return true;
}

void Clear() {
    std::lock_guard<std::mutex> lock(g_mutex);
    LoadLocked();
    g_devices.clear();
    SaveLocked();
}

void SetPendingConnect(const std::string& name) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_pending_name = Sanitize(name);
    g_pending_us = g_pending_name.empty() ? 0 : esp_timer_get_time();
}

std::string PendingConnect() {
    std::lock_guard<std::mutex> lock(g_mutex);
    /* Qua cua so cho thi coi nhu that bai: neu khong, UI se hien
     * "Dang ket noi..." mai mai sau mot lan connect that bai. */
    if (!g_pending_name.empty() && g_pending_us != 0 &&
        esp_timer_get_time() - g_pending_us > kPendingTimeoutUs) {
        g_pending_name.clear();
        g_pending_us = 0;
    }
    return g_pending_name;
}

void ClearPendingConnect() {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_pending_name.clear();
    g_pending_us = 0;
}

std::string OnA2dpConnected(const std::string& reported) {
    std::lock_guard<std::mutex> lock(g_mutex);
    std::string name;
    if (!g_pending_name.empty() &&
        esp_timer_get_time() - g_pending_us <= kPendingTimeoutUs) {
        name = g_pending_name;
    } else {
        name = Sanitize(reported);
    }
    g_pending_name.clear();
    g_pending_us = 0;
    if (name.empty()) return "";

    LoadLocked();
    g_devices.erase(std::remove(g_devices.begin(), g_devices.end(), name),
                    g_devices.end());
    g_devices.insert(g_devices.begin(), name);
    if (g_devices.size() > kMaxDevices) g_devices.resize(kMaxDevices);
    SaveLocked();
    return name;
}

}  // namespace ble_store
