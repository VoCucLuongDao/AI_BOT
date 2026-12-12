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
    bool reported = false;
    int tick = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(1000));
        /* CHI walk heap internal (~600 KB, vai tram block, nhanh).
         * Truoc day con walk ca heap PSRAM (8 MB) moi 5 s: tlsf_walk_pool
         * phai doc toan bo free-list trong PSRAM va GIU HEAP LOCK trong
         * suot thoi gian do. Moi task audio dang cap phat (std::vector
         * trong AudioStreamPlayer, chunk HTTP, TCB) bi block hang chuc ms
         * -> nhip 5 s bi "khung" dung luc dang phat radio/nhac, FIFO nhac
         * day va rot frame ("FIFO nhac day: drop 1024 byte"), player tre
         * >2 s nen task PCM tu ket thuc roi khoi dong lai.
         * Chinh lan walk PSRAM do cung la cho panic: gap block metadata
         * hong -> `Cache error / MMU entry fault` trong tlsf_walk_pool.
         * Giu lai kiem tra internal (re, nhanh, bat duoc ghi de buffer
         * nho) + in thong ke PSRAM khong walk. */
        const bool ok = heap_caps_check_integrity(
            MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT, true);
        if (!ok && !reported) {
            reported = true;
            ESP_LOGE(TAG,
                     "HEAP CORRUPT detected: internal heap hong luc %lld ms "
                     "(free int=%u psram=%u)",
                     (long long)(esp_timer_get_time() / 1000),
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
        } else if (ok) {
            reported = false;
        }

        /* Thong ke nhe moi 60 s: internal walk (nho, ~vai chuc us) + PSRAM
         * CHI total (hang so, KHONG walk).
         * Truoc day con goi get_largest_free_block(MALLOC_CAP_SPIRAM): ham do
         * walk toan bo free-list PSRAM (~4.4 MB) trong khi giu khoa heap ->
         * chan moi cap phat hang chuc ms (giat audio dung nhip 60 s) va da
         * panic that trong tlsf_walk_pool (xem system_info.cc PrintHeapStats). */
        if (++tick >= 60) {
            tick = 0;
            ESP_LOGI(TAG, "heap: int free=%u block=%u | psram total=%u (khong walk)",
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                     (unsigned)heap_caps_get_largest_free_block(
                         MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                     (unsigned)heap_caps_get_total_size(MALLOC_CAP_SPIRAM));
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
