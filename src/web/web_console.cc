#include "web_console.h"

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <cstdarg>
#include <cstdio>

#define TAG "WebConsole"

namespace {

constexpr size_t kMaxLines = 200;

std::mutex g_mutex;
std::deque<web_console::Line> g_lines;
uint32_t g_seq = 0;

const char* RoleName(web_console::Role role) {
    switch (role) {
        case web_console::kUser:  return "user";
        case web_console::kAi:    return "ai";
        case web_console::kWroom: return "wroom";
        default:                  return "sys";
    }
}

/* ------------------------------------------------------------------ */
/* Heap watchdog (chuyen nguyen tu uart_console.cc)                     */
/* ------------------------------------------------------------------ */

void HeapWatchdogTask(void*) {
    bool reported[2] = { false, false };
    int tick = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(400));
        /* PSRAM (8 MB) walk ton CPU hon nhieu: kiem tra 400 ms/lan chi cho
         * internal (nho, nhanh), PSRAM 5 s/lan. Task priority 1 nen khong
         * chiem CPU cua audio, nhung van tranh giu heap lock qua lau. */
        const bool check_psram = ((++tick % 12) == 0);
        const uint32_t caps[] = {
            MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT,
            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT,
        };
        const char* names[] = { "internal", "psram" };
        for (int i = 0; i < 2; ++i) {
            if (i == 1 && !check_psram) {
                continue;
            }
            /* print_errors=true: multi_heap se in dia chi block corrupt
             * -> doi chieu voi allocation map de khoanh vung nho bi ghi de. */
            const bool ok = heap_caps_check_integrity(caps[i], true);
            if (!ok && !reported[i]) {
                reported[i] = true;
                ESP_LOGE(TAG,
                         "HEAP CORRUPT detected: %s heap hong luc %lld ms "
                         "(free int=%u psram=%u)",
                         names[i],
                         (long long)(esp_timer_get_time() / 1000),
                         (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                         (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
                if (i == 1) {
                    heap_caps_print_heap_info(MALLOC_CAP_SPIRAM);
                }
            } else if (ok) {
                reported[i] = false;
            }
        }
    }
}

}  // namespace

namespace web_console {

void Init() {
    if (xTaskCreate(HeapWatchdogTask, "heap_watch", 3072, nullptr, 1, nullptr) != pdPASS) {
        ESP_LOGW(TAG, "khong tao duoc heap watchdog");
    }
}

void Push(Role role, const std::string& text) {
    if (text.empty()) {
        return;
    }
    /* Mirror ra UART0 log: role khac sys kem tien to de phan biet nguon. */
    if (role == kSys) {
        ESP_LOGI(TAG, "%s", text.c_str());
    } else {
        ESP_LOGI(TAG, "[%s] %s", RoleName(role), text.c_str());
    }

    std::lock_guard<std::mutex> lock(g_mutex);
    g_lines.push_back({role, static_cast<uint32_t>(esp_timer_get_time() / 1000),
                       ++g_seq, text});
    while (g_lines.size() > kMaxLines) {
        g_lines.pop_front();
    }
}

void Print(const char* fmt, ...) {
    char buffer[384];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buffer, sizeof(buffer), fmt, args);
    va_end(args);
    Push(kSys, buffer);
}

void Notify(const std::string& text) { Push(kSys, text); }
void AiReply(const std::string& text) { Push(kAi, text); }
void UserText(const std::string& text) { Push(kUser, text); }
void Wroom(const std::string& text) { Push(kWroom, text); }

std::vector<Line> Snapshot(int max_lines) {
    std::lock_guard<std::mutex> lock(g_mutex);
    std::vector<Line> out;
    const int skip = static_cast<int>(g_lines.size()) - max_lines;
    auto it = g_lines.begin();
    if (skip > 0) {
        std::advance(it, skip);
    }
    out.assign(it, g_lines.end());
    return out;
}

std::vector<Line> Since(uint32_t after_seq) {
    std::lock_guard<std::mutex> lock(g_mutex);
    std::vector<Line> out;
    for (const auto& line : g_lines) {
        if (line.seq > after_seq) {
            out.push_back(line);
        }
    }
    return out;
}

uint32_t LatestSeq() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_seq;
}

void Clear() {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_lines.clear();
    g_seq = 0;
}

}  // namespace web_console
