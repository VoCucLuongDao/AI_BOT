#ifndef CONSOLE_INTERNAL_H
#define CONSOLE_INTERNAL_H

#include <cstddef>
#include <string>

class Application;

/*
 * Internal API shared by the UART console modules (src/console/).
 * uart_console.cc owns the UART driver + RX task; console_io.cc owns the
 * line/prompt primitives and the WROOM forwarder; console_commands.cc owns
 * every command handler and the HandleLine() dispatcher.
 */
namespace console {

void SetApp(Application* app);
Application* App();

/* Write raw bytes to the dedicated console UART. */
void ConsoleWrite(const char* data, size_t len);

/* Message for the user: shown on the console UART and in the ESP_LOG (UART0). */
void Print(const char* fmt, ...);

/* Prompt without a trailing newline (Print() always adds one). */
void PrintInline(const char* text);

/* Read one line from the console UART with echo. false on timeout/error. */
bool ReadConsoleLine(std::string* out, int timeout_ms);

/* Ask for an integer in [min, max]. Empty line = cancel (returns false). */
bool PromptNumber(const char* prompt, int min, int max, int* out);

/* Forward a command to the WROOM speaker over the Wi-Fi/TCP link. */
bool SendToWroom(const std::string& command);

/* Dump block map PSRAM heap (debug heap corrupt). An toan goi tu task
 * bat ky; bo qua neu dang co dump khac chay. */
void DumpPsramHeapMap();

/* Poll UART RX khong block: true neu user vua go 'q'/'Q'/ESC — dung de huy
 * cac vong cho dai (connect/scan A2DP). Cac ky tu khac bi bo qua. */
bool ConsoleCancelRequested();

/* RX flood guard (noisy/floating RX line or TX->RX loopback). */
bool RxIsMuted();
bool RxFloodDetected();

/* Command helpers shared by the RX task and the handlers. */
std::string Trim(const std::string& text);
std::string ToLowerCopy(const std::string& text);
bool StartsWith(const std::string& text, const char* prefix);
void SkipEscapeSequence();
void RebootSoon();
bool IsCompleteCommand(const std::string& line);

/* Top-level dispatcher: one trimmed input line -> the matching handler. */
void HandleLine(const std::string& raw_line);

}  // namespace console

#endif  // CONSOLE_INTERNAL_H
