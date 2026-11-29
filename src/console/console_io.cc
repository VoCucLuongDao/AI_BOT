#include "console_internal.h"

#include "uart_console.h"

#include <esp_log.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <algorithm>
#include <cctype>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include "bt_link.h"
#include "s3_pcm_streamer.h"

#define TAG "UartConsole"

namespace console {

Application* g_app = nullptr;

void SetApp(Application* app) {
    g_app = app;
}

Application* App() {
    return g_app;
}

void ConsoleWrite(const char* data, size_t len) {
    if (data != nullptr && len > 0) {
        uart_write_bytes(CONSOLE_UART_NUM, data, len);
    }
}

void Print(const char* fmt, ...) {
    char buffer[256];
    va_list args;
    va_start(args, fmt);
    vsnprintf(buffer, sizeof(buffer), fmt, args);
    va_end(args);

    ESP_LOGI(TAG, "%s", buffer);

    std::string line(buffer);
    line += "\r\n";
    ConsoleWrite(line.data(), line.size());
}

/* Guard against a noisy/floating RX line (or an accidental TX->RX loopback).
 *
 * Without it, every byte the console prints can come straight back in as
 * "input", get treated as a text query, produce another message, and so on:
 * the log ends up flooded with garbage lines within milliseconds.
 * Anything above MAX_LINES_PER_WINDOW inside WINDOW_US mutes the RX for
 * MUTE_US, and while muted bytes are dropped *without* being echoed, which
 * breaks the feedback loop instead of feeding it. */
constexpr int64_t RX_WINDOW_US = 2 * 1000 * 1000;
constexpr int64_t RX_MUTE_US = 5 * 1000 * 1000;
constexpr int RX_MAX_LINES_PER_WINDOW = 8;

int64_t g_rx_muted_until_us = 0;
int64_t g_rx_window_start_us = 0;
int g_rx_lines_in_window = 0;

bool RxIsMuted() {
    return esp_timer_get_time() < g_rx_muted_until_us;
}

/* Returns true when the line must be dropped. */
bool RxFloodDetected() {
    const int64_t now = esp_timer_get_time();
    if (now < g_rx_muted_until_us) {
        return true;
    }
    if (now - g_rx_window_start_us > RX_WINDOW_US) {
        g_rx_window_start_us = now;
        g_rx_lines_in_window = 0;
    }
    if (++g_rx_lines_in_window <= RX_MAX_LINES_PER_WINDOW) {
        return false;
    }

    g_rx_muted_until_us = now + RX_MUTE_US;
    Print("!! UART%d nhan qua nhieu du lieu - tam dung doc %d giay.",
          (int)CONSOLE_UART_NUM, (int)(RX_MUTE_US / 1000000));
    Print("   kiem tra day RX=GPIO%d: noi vao TX cua USB-TTL, khong de trong",
          (int)CONSOLE_UART_RX_PIN);
    Print("   va KHONG noi GPIO%d (TX board) chung voi GPIO%d (RX board).",
          (int)CONSOLE_UART_TX_PIN, (int)CONSOLE_UART_RX_PIN);
    return true;
}

void PrintInline(const char* text) {
    if (text == nullptr) {
        return;
    }
    ConsoleWrite(text, std::strlen(text));
}

/* Doc non-blocking UART RX trong luc cho event dai (connect/scan A2DP).
 * 'q'/'Q'/ESC = yeu cau huy; cac byte khac bi bo qua (FIFO 128B, go nhanh
 * cung khong tran). */
bool ConsoleCancelRequested() {
    uint8_t ch = 0;
    bool cancel = false;
    while (uart_read_bytes(CONSOLE_UART_NUM, &ch, 1, 0) == 1) {
        if (ch == 'q' || ch == 'Q' || ch == 0x1B) {
            cancel = true;
        }
    }
    return cancel;
}

/* Doc 1 dong tu console UART, echo lai tung ky tu.
 * Tra ve false khi het thoi gian cho hoac gap loi UART. */
bool ReadConsoleLine(std::string* out, int timeout_ms) {
    if (out == nullptr) {
        return false;
    }
    out->clear();
    const int64_t deadline = esp_timer_get_time() + static_cast<int64_t>(timeout_ms) * 1000;
    uint8_t ch = 0;

    /* Enter usually arrives as CR+LF.  The LF is often still queued when the
     * prompt starts, which would cancel it immediately.  Drop leftover
     * terminators; a real character is kept and processed below. */
    int read = uart_read_bytes(CONSOLE_UART_NUM, &ch, 1, pdMS_TO_TICKS(20));
    while (read == 1 && (ch == '\r' || ch == '\n')) {
        read = uart_read_bytes(CONSOLE_UART_NUM, &ch, 1, pdMS_TO_TICKS(20));
    }

    while (esp_timer_get_time() < deadline) {
        if (read != 1) {
            read = uart_read_bytes(CONSOLE_UART_NUM, &ch, 1, pdMS_TO_TICKS(100));
            if (read != 1) {
                continue;
            }
        }

        if (ch == '\r' || ch == '\n') {
            ConsoleWrite("\r\n", 2);
            return true;
        }
        if (ch == 0x1B) {
            SkipEscapeSequence();
        } else if (ch == 0x08 || ch == 0x7F) {
            if (!out->empty()) {
                out->pop_back();
                ConsoleWrite("\b \b", 3);
            }
        } else if (ch >= 0x20) {
            if (out->size() < 64) {   /* password WiFi toi da 64 ky tu */
                out->push_back(static_cast<char>(ch));
                ConsoleWrite(reinterpret_cast<const char*>(&ch), 1);
            }
        }
        read = 0;
    }

    Print("(het thoi gian cho, da huy)");
    return false;
}

/* Hoi 1 so nguyen trong khoang [min, max]. Enter hoac 'q'/'quit' = huy
 * (tra ve false) -> quay ve menu chinh. */
bool PromptNumber(const char* prompt, int min, int max, int* out) {
    for (;;) {
        PrintInline(prompt);
        std::string line;
        if (!ReadConsoleLine(&line, 20000)) {
            return false;
        }
        line = Trim(line);
        const std::string lower = ToLowerCopy(line);
        if (line.empty() || lower == "q" || lower == "quit") {
            return false;
        }

        char* end = nullptr;
        const long value = std::strtol(line.c_str(), &end, 10);
        if (end == line.c_str() || *end != '\0') {
            Print("Chi nhap so.");
            continue;
        }
        if (value < min || value > max) {
            Print("Ngoai khoang %d..%d.", min, max);
            continue;
        }
        *out = static_cast<int>(value);
        return true;
    }
}

/* Gui 1 lenh cho WROOM va in lai cho nguoi dung thay. */
bool SendToWroom(const std::string& command) {
    if (command.empty()) {
        return false;
    }
    if (std::all_of(command.begin(), command.end(), [](unsigned char ch) {
            return std::isdigit(ch) != 0;
        })) {
        Print("Khong gui so don qua Wi-Fi/TCP; dung ma cm00..cm05 hoac lenh chu.");
        return false;
    }
    if (S3PcmStreamer::IsActive()) {
        const std::string command_lower = ToLowerCopy(command);
        const size_t separator = command_lower.find_first_of(" \t");
        const std::string verb = command_lower.substr(0, separator);
        if (verb == "cm03" || verb == "stop" || verb == "disconnect" ||
            verb == "off" || verb == "connect" || verb == "cm02") {
            S3PcmStreamer::Stop();
        }
    }
    if (!BtLink::IsReady()) {
        /* The TCP server is not ready before Wi-Fi/AP starts, so a command
         * queued now would be dropped silently.  Tell the user instead of
         * pretending the command was sent. */
        Print("Wi-Fi/TCP chua san sang (S3 chua bat AP xong).");
        Print("Doi 2-3 giay roi go lai; WROOM can ket noi AP AI_BOT.");
        return false;
    }
    if (!BtLink::SendCommand(command)) {
        Print("Khong gui duoc lenh (hang doi day). Thu lai sau 1 giay.");
        return false;
    }
    Print("-> WROOM: %s", command.c_str());
    return true;
}

std::string Trim(const std::string& text) {
    const auto first = text.find_first_not_of(" \t");
    if (first == std::string::npos) {
        return "";
    }
    const auto last = text.find_last_not_of(" \t");
    return text.substr(first, last - first + 1);
}

/* Reboot after a short delay so the console line is flushed out first. */
void RebootSoon() {
    vTaskDelay(pdMS_TO_TICKS(300));
    esp_restart();
}

std::string ToLowerCopy(const std::string& text) {
    std::string out;
    out.reserve(text.size());
    for (char c : text) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    return out;
}

bool IsCompleteCommand(const std::string& line) {
    const std::string cmd = ToLowerCopy(Trim(line));
    static const char* kCommands[] = {
        "help", "h", "?",       "state",     "s",           "media",       "m",
        "device", "info", "id", "mac",
        "wifi", "w", "wifi status", "wifi scan", "wifi ap", "wifi clear", "wifi reset",
        "bt", "speaker",
        "status", "devices", "scan", "pause",
        "resume", "continue", "stop", "disconnect", "ping",
        "q", "quit",
        "cm00", "cm01", "cm02", "cm03", "cm04", "cm05",
        "volume", "vol",
    };
    for (const char* command : kCommands) {
        if (cmd == command) {
            return true;
        }
    }

    /* `cm02 abc`, `connect 1` ... have arguments, but they are still
     * complete commands: submit them without waiting for Enter. */
    if (cmd.size() > 4 && cmd[4] == ' ' && StartsWith(cmd, "cm") &&
        std::isdigit(static_cast<unsigned char>(cmd[2])) &&
        std::isdigit(static_cast<unsigned char>(cmd[3]))) {
        return true;
    }
    if (StartsWith(cmd, "connect ") || StartsWith(cmd, "volume ") ||
        StartsWith(cmd, "vol ")) {
        return true;
    }
    return false;
}

bool StartsWith(const std::string& text, const char* prefix) {
    return text.rfind(prefix, 0) == 0;
}

/* Skip an ANSI escape sequence (arrow keys, function keys, ...). */
void SkipEscapeSequence() {
    uint8_t ch = 0;
    if (uart_read_bytes(CONSOLE_UART_NUM, &ch, 1, pdMS_TO_TICKS(20)) <= 0) {
        return;
    }
    if (ch != '[' && ch != 'O') {
        return;
    }
    while (uart_read_bytes(CONSOLE_UART_NUM, &ch, 1, pdMS_TO_TICKS(20)) > 0) {
        if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') || ch == '~') {
            return;
        }
    }
}

}  // namespace console
