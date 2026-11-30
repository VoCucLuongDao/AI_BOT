#ifndef WEB_CONSOLE_H
#define WEB_CONSOLE_H

#include <cstdarg>
#include <deque>
#include <mutex>
#include <string>
#include <vector>

/*
 * Web console: bo nho dem cac dong "console" (chat AI, thong bao he thong,
 * trang thai WROOM) de trinh bay tren trang web http://192.168.4.1.
 *
 * Thay the UartConsole cu: cung API Notify/PrintAiReply nhung ghi vao ring
 * buffer thay vi UART. Thread-safe - goi duoc tu moi task (main loop, bt_link,
 * httpd, pcm streamer...). Moi dong cung duoc day ra ESP_LOG (UART0) de
 * `pio device monitor` van xem duoc.
 */
namespace web_console {

enum Role : uint8_t {
    kSys   = 0,   /* thong bao he thong / Notify */
    kUser  = 1,   /* loi user (STT hoac text da go) */
    kAi    = 2,   /* cau tra loi cua AI (tts sentence) */
    kWroom = 3,   /* status text tu WROOM qua bt_link */
};

struct Line {
    Role role;
    uint32_t ts_ms;   /* esp_timer ms, de UI sap xep/dedupe */
    uint32_t seq;     /* tang dan, cho SSE doc incremental */
    std::string text;
};

/* Khoi dong: heap watchdog task (giu tu UartConsole cu). Goi 1 lan. */
void Init();

/* Day 1 dong vao log. Moi ham deu mirror ra ESP_LOGI. */
void Push(Role role, const std::string& text);
void Print(const char* fmt, ...);          /* kSys, co format */
void Notify(const std::string& text);      /* kSys */
void AiReply(const std::string& text);     /* kAi */
void UserText(const std::string& text);    /* kUser */
void Wroom(const std::string& text);       /* kWroom */

/* Snapshot last N dong (copy, an toan goi tu httpd task). */
std::vector<Line> Snapshot(int max_lines = 120);
/* Doc incremental cho SSE: tra ve cac dong co seq > after_seq
 * (theo thu tu cu -> moi) va seq hien tai. */
std::vector<Line> Since(uint32_t after_seq);
uint32_t LatestSeq();
void Clear();

}  // namespace web_console

#endif  // WEB_CONSOLE_H
