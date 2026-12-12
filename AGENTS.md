# AI_BOT — Project Rules

Firmware loa AI headless cho **ESP32-S3 N16R8** (PlatformIO + ESP-IDF >= 5.4).
S3 thu âm (INMP441) → Opus → AI server (WebSocket/MQTT); audio trả về forward
qua **SPI full-duplex** sang ESP32-WROOM phát loa Bluetooth A2DP. Không có LCD;
cấu hình qua web console `http://192.168.4.1`.

## Tài liệu chuẩn (đọc trước khi sửa)

Bộ tài liệu trong `docs/` là nguồn đúng — đọc file liên quan trước khi động vào
module tương ứng:

| Cần làm | Đọc |
|---|---|
| Hiểu kiến trúc, task, memory | `docs/KIEN_TRUC.md` |
| Debug hành vi / state machine | `docs/LUONG_HOAT_DONG.md` |
| Sửa chân, đấu dây, phần cứng | `docs/PHAN_CUNG.md` |
| Sửa WS/MQTT, OTA, wire protocol S3↔WROOM, REST API, MCP | `docs/GIAO_THUC.md` |
| Build, flash, monitor, thêm tính năng, lỗi thường gặp | `docs/PHAT_TRIEN.md` |

Không dùng lại các file tài liệu cũ trong git HEAD (`AUDIO_FLOW.md`,
`HOAT_DONG.md`, `WEB_CONSOLE.md`, …) — chúng mô tả bản ES8311/LVGL đã bị xoá.

## Quy ước bắt buộc

- Build env duy nhất: `pio run -e esp32-s3-n16r8-idf`. Không sửa tay
  `sdkconfig.esp32-s3-n16r8-idf` (file sinh) hay `managed_components/`.
- Đổi `sdkconfig.defaults` → xoá `sdkconfig.esp32-s3-n16r8-idf` rồi build lại.
- Đổi `bt_link_protocol.h` → phải nạp lại **cả hai board** (S3 + WROOM).
- Code style: 4 space, `ESP_LOGx` với TAG, comment tiếng Việt không dấu.
- Gọi `Application::Schedule()` khi chạm state machine từ task khác.
- Không gọi `esp_wifi_set_mode/set_config` ngoài `WifiStation::StartSoftAp`.
- Không thêm hai nguồn PCM cùng lúc vào `S3PcmStreamer`.
- Không bật AMPDU TX/RX (đã tắt để tránh crash WiFi khi stream PCM).
- Giữ `CONFIG_SPIRAM_SPEED_40M` (80 MHz gây cache error).
- Khi đổi REST/JSON → cập nhật `src/web/index.html` + `docs/GIAO_THUC.md`.
  Khi đổi chân → `docs/PHAN_CUNG.md`. Khi đổi flow/state →
  `docs/LUONG_HOAT_DONG.md`.

## Trước khi kết thúc task

- Build sạch: `pio run -e esp32-s3-n16r8-idf`.
- Checklist đầy đủ: `docs/PHAT_TRIEN.md` mục 8.
- Nếu `scripts/` vẫn thiếu thì chỉ ảnh hưởng sinh lại assets — không chặn
  build/nạp firmware (xem `docs/PHAT_TRIEN.md` mục 2.1).
