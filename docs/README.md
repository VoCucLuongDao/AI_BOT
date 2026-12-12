# AI_BOT — Tài liệu thiết kế & phát triển

Bộ tài liệu này mô tả **firmware hiện tại trong repo** (không phải bản upstream
xiaozhi-esp32 gốc). Mọi sơ đồ, tên file và con số đều đối chiếu với code trong
`src/` tại thời điểm viết.

> **Đọc nhanh:** thiết bị là một **loa AI headless** dùng ESP32-S3 N16R8.
> S3 thu âm bằng INMP441, mã hoá Opus, gửi lên server AI (WebSocket hoặc MQTT).
> Âm thanh trả về được **chuyển tiếp sang một ESP32-WROOM** qua **một bus SPI
> full-duplex duy nhất** (Opus + lệnh/status/heartbeat), WROOM giải mã và phát
> ra loa Bluetooth A2DP. WROOM không dùng Wi-Fi; S3 vẫn phát SoftAP cho web UI.
> Không có LCD/LVGL; cấu hình và chat nằm trên **web console** tại
> `http://192.168.4.1`.

---

## 1. Thông tin nền

| Hạng mục | Giá trị | Nguồn |
|---|---|---|
| MCU chính | ESP32-S3, 16 MB flash, 8 MB PSRAM octal | `platformio.ini`, `sdkconfig.defaults` |
| Board | Xiaozhi AI IoT Vietnam ES3N28P (logic board) | `src/boards/common/board.cc` |
| Môi trường build | PlatformIO `esp32-s3-n16r8-idf`, framework `espidf` | `platformio.ini` |
| Project / phiên bản | `xiaozhi_vn` / `2.0.5.06` | `CMakeLists.txt` |
| Ngôn ngữ mặc định | `vi-VN` | `src/Kconfig.projbuild`, `sdkconfig…` |
| Từ đánh thức | **"Sofia"** (`wn9_sophia_tts`) | `CONFIG_SR_WN_WN9_SOPHIA_TTS` |
| Mic | INMP441 (I2S) | `src/boards/common/config.h` |
| Loa mặc định | ESP32-WROOM qua Bluetooth A2DP (dự phòng: MAX98357) | `CONFIG_AUDIO_OUTPUT_ESP32_WROOM_BT` |
| Hiển thị | **Không có** — `GetDisplay()` trả `NoDisplay` | `config.h: LCD_DISPLAY_ENABLED 0` |
| OTA mặc định | `https://api.tenclass.net/xiaozhi/ota/` | `CONFIG_OTA_URL` |

---

## 2. Bản đồ tài liệu

| File | Nội dung | Khi nào đọc |
|---|---|---|
| [`KIEN_TRUC.md`](KIEN_TRUC.md) | Thiết kế tổng thể, phân tầng module, task/thread, bộ nhớ, cấu hình build, các quyết định thiết kế then chốt | Muốn hiểu firmware được ghép từ những khối nào |
| [`LUONG_HOAT_DONG.md`](LUONG_HOAT_DONG.md) | Flow khởi động, state machine, voice uplink/downlink, WROOM BT, mic test, nhạc/radio, OTA, web | Debug một hành vi cụ thể |
| [`PHAN_CUNG.md`](PHAN_CUNG.md) | Sơ đồ chân, bảng nối INMP441 / MAX98357 / I2C / LCD / nút / LED / pin, cảnh báo xung đột chân | Cắm dây, kiểm tra phần cứng |
| [`GIAO_THUC.md`](GIAO_THUC.md) | Giao thức AI server (WS/MQTT), OTA HTTP, wire protocol S3↔WROOM, REST API web, MCP tools, khoá NVS | Viết server, sửa protocol, gọi API |
| [`PHAT_TRIEN.md`](PHAT_TRIEN.md) | Build/flash/monitor, tái sinh sdkconfig, các file script đang thiếu, quy ước thêm tính năng, lỗi thường gặp | Bắt đầu code hoặc build |

---

## 3. Sơ đồ tổng quát

```mermaid
flowchart LR
    subgraph S3["ESP32-S3 N16R8 — AI_BOT"]
        APP["Application<br/>state machine"]
        AUD["AudioService<br/>Opus / AFE / queue"]
        CODEC["SelectableAudioCodec<br/>INMP441 + MAX98357"]
        LINK["BtLink<br/>SPI full-duplex (v5)"]
        WEB["Web console :80<br/>REST + SSE"]
        MCP["McpServer<br/>JSON-RPC tools"]
        APP <--> AUD
        AUD <--> CODEC
        APP <--> LINK
        APP <--> WEB
        APP <--> MCP
    end

    MIC(("INMP441<br/>I2S0 RX GPIO5/6/7")) --> CODEC
    CODEC -->|"MAX98357 I2S1 TX GPIO38/39/40 (tuỳ chọn)"| SPK1(("Loa I2S"))
    CODEC <-->|"Opus 24 kHz"| LINK
    LINK <-->|"SPI mode 1, 5 MHz full-duplex (524 B/chiều)"| WROOM["ESP32-WROOM<br/>A2DP sink"]
    WROOM -->|"Bluetooth A2DP"| SPK2(("Loa Bluetooth"))

    APP <-->|"WebSocket: Opus + JSON<br/>hoặc MQTT + UDP"| SRV["AI server<br/>ASR → LLM → TTS"]
    APP -->|"HTTPS OTA"| OTA["api.tenclass.net"]
    PHONE["Điện thoại / PC"] -->|"http://192.168.4.1"| WEB
```

---

## 4. Ba đường âm thanh cần phân biệt

Firmware có **ba nguồn phát** khác nhau, cùng đổ về một codec:

1. **Voice AI** — mic → Opus → server; server trả Opus → giải mã → codec.
   Khi output là WROOM, gói Opus của server được **forward nguyên trạng**
   (không encode lại) qua `S3PcmStreamer::ForwardCompressedPacket`.
2. **Nhạc / radio / mic test** — PCM nội bộ → `S3PcmStreamer::PushPcm`
   (hoặc `StartMic`) → encode Opus 24 kHz → WROOM.
3. **Âm thanh hệ thống** (popup, success, lỗi) — `AudioService::PlaySound`
   → codec như voice.

Chi tiết từng đường nằm trong [`LUONG_HOAT_DONG.md`](LUONG_HOAT_DONG.md).

---

## 5. Quy ước đọc tài liệu

- Đường dẫn tính từ gốc repo `D:\git\AI_BOT`.
- "WROOM" = firmware/board thứ hai (`AI_BOT_speaker_transfer`) nhận audio và
  lệnh/status qua chung một bus SPI full-duplex rồi phát Bluetooth. S3
  **không** nói Bluetooth trực tiếp với loa.
- "AP" = SoftAP `AI_BOT` do S3 phát; "STA" = kết nối của S3 tới router để lên
  Internet/AI server. Hai chế độ chạy **đồng thời** (`WIFI_MODE_APSTA`).
- Các từ khoá `kDeviceState*`, `kAudioTaskType*`, `BT_LINK_*` là tên symbol
  thật trong code, có thể grep trực tiếp.

> Tài liệu cũ trong `git HEAD` (`AUDIO_FLOW.md`, `HOAT_DONG.md`, …) mô tả bản
> ES8311/LVGL và các script đã bị xoá. Bộ tài liệu này thay thế chúng.
