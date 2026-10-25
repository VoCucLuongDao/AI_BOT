#include "uart_console.h"

#include "console/console_internal.h"

#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include <string>

#include "application.h"
#include "bt_link.h"

#define TAG "UartConsole"

#define CONSOLE_MAX_LINE 220
#define CONSOLE_RX_BUFFER 2048

namespace {

/* Some serial tools are configured with "no line ending", so the Enter key
 * sends nothing and the line sits in the buffer forever - commands look like
 * they were "not received". After a pause we print a hint, and for a complete
 * argument-less command we submit it anyway so the console stays usable. */
constexpr int64_t LINE_HINT_AFTER_US = 2500 * 1000;
constexpr int64_t LINE_AUTO_SUBMIT_US = 3000 * 1000;

void ConsoleTask(void* /*arg*/) {
    std::string line;
    uint8_t ch = 0;
    int64_t last_rx_us = 0;
    bool enter_hint_shown = false;
    bool startup_menu_sent = false;

    while (true) {
        if (!startup_menu_sent && BtLink::HeardWroom()) {
            /* In menu console S3 (cm00) mot lan khi WROOM da lien lac. */
            console::HandleLine("cm00");
            startup_menu_sent = true;
        }

        int read = uart_read_bytes(CONSOLE_UART_NUM, &ch, 1, pdMS_TO_TICKS(100));
        if (read <= 0) {
            // Nothing arrived: the terminal may never send CR/LF on Enter.
            if (!line.empty()) {
                const int64_t idle_us = esp_timer_get_time() - last_rx_us;
                if (idle_us > LINE_AUTO_SUBMIT_US && console::IsCompleteCommand(line)) {
                    console::ConsoleWrite("\r\n", 2);
                    console::Print("(khong nhan duoc Enter -> tu gui lenh sau %d giay)",
                          (int)(LINE_AUTO_SUBMIT_US / 1000000));
                    if (!console::RxFloodDetected()) {
                        console::HandleLine(line);
                    }
                    line.clear();
                    enter_hint_shown = false;
                } else if (idle_us > LINE_HINT_AFTER_US && !enter_hint_shown) {
                    console::Print("(chua nhan duoc Enter: dat terminal gui CR+LF, hoac bam Ctrl+J)");
                    enter_hint_shown = true;
                }
            }
            continue;
        }
        last_rx_us = esp_timer_get_time();

        if (console::RxIsMuted()) {
            // Drop the byte *and* do not echo it: echoing would keep feeding
            // a TX->RX loopback (the classic "console repeats itself" flood).
            line.clear();
            continue;
        }

        if (ch == 0x1B) {
            console::SkipEscapeSequence();
            continue;
        }

        if (ch == '\r' || ch == '\n') {
            console::ConsoleWrite("\r\n", 2);
            if (!line.empty()) {
                if (!console::RxFloodDetected()) {
                    console::HandleLine(line);
                }
                line.clear();
            }
            continue;
        }

        if (ch == 0x08 || ch == 0x7F) {  // backspace / delete
            if (!line.empty()) {
                line.pop_back();
                console::ConsoleWrite("\b \b", 3);
            }
            continue;
        }

        // Many people type the two characters "\n" / "\r" instead of pressing
        // Enter (some terminals send nothing at all for Enter). Accept that as
        // a line terminator so commands still work.
        if (ch == '\\') {
            uint8_t next = 0;
            if (uart_read_bytes(CONSOLE_UART_NUM, &next, 1, pdMS_TO_TICKS(60)) > 0) {
                last_rx_us = esp_timer_get_time();
                if (next == 'n' || next == 'r') {
                    console::ConsoleWrite("\r\n", 2);
                    if (!line.empty()) {
                        if (!console::RxFloodDetected()) {
                            console::HandleLine(line);
                        }
                        line.clear();
                    }
                    enter_hint_shown = false;
                    continue;
                }
                // Not a terminator: keep both characters as typed.
                if (line.size() + 2 <= CONSOLE_MAX_LINE) {
                    line.push_back('\\');
                    line.push_back(static_cast<char>(next));
                    console::ConsoleWrite("\\", 1);
                    console::ConsoleWrite(reinterpret_cast<const char*>(&next), 1);
                    enter_hint_shown = false;
                }
                continue;
            }
        }

        // Control bytes are noise: never echo them (echoing noise is what
        // turns a dirty RX line into an endless loop).
        if (ch < 0x20) {
            continue;
        }

        if (line.size() < CONSOLE_MAX_LINE) {
            line.push_back(static_cast<char>(ch));
            console::ConsoleWrite(reinterpret_cast<const char*>(&ch), 1);
            enter_hint_shown = false;
        }
    }
}

/* Check heap integrity moi 400 ms. Khi phat hien corrupt thi log NGAY voi
 * moc thoi gian + free heap: doi chieu voi log xung quanh de biet task/
 * duong code nao dang chay luc ghi de xay ra. Log 1 lan/heap (flag)
 * de khong spam UART; reset flag khi heap sach lai. */
void HeapWatchdogTask(void*) {
    bool reported[2] = { false, false };
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(400));
        const uint32_t caps[] = {
            MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT,
            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT,
        };
        const char* names[] = { "internal", "psram" };
        for (int i = 0; i < 2; ++i) {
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
                /* Dump toan bo block map PSRAM 1 lan: block chua dia chi
                 * corrupt se lo ra (size -> doan allocation nao). */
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

void UartConsole::PrintAiReply(const std::string& text) {
    console::Print("AI: %s", text.c_str());
}

void UartConsole::Notify(const std::string& text) {
    console::Print("%s", text.c_str());
}

void UartConsole::Start(Application* app) {
    console::SetApp(app);

    uart_config_t config = {};
    config.baud_rate = CONSOLE_UART_BAUD_RATE;
    config.data_bits = UART_DATA_8_BITS;
    config.parity = UART_PARITY_DISABLE;
    config.stop_bits = UART_STOP_BITS_1;
    config.flow_ctrl = UART_HW_FLOWCTRL_DISABLE;
    config.source_clk = UART_SCLK_DEFAULT;

    esp_err_t err = uart_driver_install(CONSOLE_UART_NUM, CONSOLE_RX_BUFFER, 0, 0, nullptr, 0);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "uart_driver_install(UART%d) failed: %s", (int)CONSOLE_UART_NUM,
                 esp_err_to_name(err));
        console::SetApp(nullptr);
        return;
    }
    ESP_ERROR_CHECK(uart_param_config(CONSOLE_UART_NUM, &config));
    ESP_ERROR_CHECK(uart_set_pin(CONSOLE_UART_NUM, CONSOLE_UART_TX_PIN, CONSOLE_UART_RX_PIN,
                                 UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE));

    // A floating RX pin picks up noise (and even crosstalk from our own TX
    // wire), which the console would read as endless garbage typing.
    // The USB-TTL adapter drives the line when connected, so the pull-up is
    // harmless there but keeps the idle state clean when nothing is wired.
    if (CONSOLE_UART_RX_PIN != GPIO_NUM_NC) {
        gpio_set_pull_mode(CONSOLE_UART_RX_PIN, GPIO_PULLUP_ONLY);
    }

    uart_flush_input(CONSOLE_UART_NUM);

    /* Wi-Fi/TCP link to the WROOM music player. It waits for WiFi to start, so
     * calling it here (before board.StartNetwork()) is safe and lets the
     * S3 AP and TCP listener start while the device is still booting. */
    BtLink::Start();

    if (xTaskCreate(ConsoleTask, "uart_console", 4096, nullptr, 2, nullptr) != pdPASS) {
        ESP_LOGE(TAG, "failed to create console task");
        console::SetApp(nullptr);
        return;
    }
    /* Heap watchdog: 2 crash gan day (CORRUPT HEAP trong WiFi RX free,
     * LoadProhibited trong ppTask) deu la heap metadata bi ghi de tu truoc.
     * Check integrity dinh ky de bat dung luc corrupt thay vi khi crash. */
    if (xTaskCreate(HeapWatchdogTask, "heap_watch", 3072, nullptr, 1, nullptr) != pdPASS) {
        ESP_LOGW(TAG, "khong tao duoc heap watchdog");
    }

    console::Print("");
    console::Print("================================");
    console::Print(" Xiaozhi text console ready");
    console::Print(" UART%d @ %d 8N1, TX=GPIO%d, RX=GPIO%d", (int)CONSOLE_UART_NUM,
          (int)CONSOLE_UART_BAUD_RATE, (int)CONSOLE_UART_TX_PIN, (int)CONSOLE_UART_RX_PIN);
    console::Print(" media: %s", app->IsMediaEnabled() ? "ON (voice)" : "OFF (UART text)");
    console::Print(" wifi:  go 'wifi <ssid> <password>' de luu WiFi, 'wifi' de xem trang thai");
    console::Print(" go 'help' de xem lenh, 'media off' de chat bang text");
    console::Print("================================");

    if (!app->IsMediaEnabled()) {
        console::Print("media OFF -> go 'AI: <cau hoi>' roi Enter de chat bang text");
    }
}
