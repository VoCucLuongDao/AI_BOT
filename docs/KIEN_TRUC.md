# Kiến trúc & thiết kế firmware

Tài liệu mô tả **thiết kế hiện tại** của AI_BOT: các lớp, module, task, cách
dùng bộ nhớ và những quyết định thiết kế quan trọng. Đọc kèm
[`LUONG_HOAT_DONG.md`](LUONG_HOAT_DONG.md) để thấy các thành phần chạy theo
thời gian.

---

## 1. Mục tiêu thiết kế

| Mục tiêu | Cách hiện thực |
|---|---|
| Loa AI tiếng Việt, không màn hình | `NoDisplay`, web console thay UART/LCD |
| Tách board xử lý và board công suất | S3 làm "brain", WROOM làm "amp + Bluetooth" |
| Một codec audio duy nhất, đổi đường ra/ vào lúc chạy | `SelectableAudioCodec` + NVS `audio/*` |
| Chịu được WiFi chập chờn, mất router | AP nội bộ luôn bật; AI bootstrap chạy task riêng |
| Tận dụng phần cứng tối thiểu | INMP441 (I2S0 RX) + MAX98357 (I2S1 TX) trên hai bus riêng |
| OTA + cấu hình không cần nạp lại | OTA HTTPS + `/ota`, `/assets` trên httpd :80 |

---

## 2. Sơ đồ phân tầng

```mermaid
flowchart TD
    MAIN["main.cc :: app_main()"]
    APP["Application (singleton)<br/>application.cc"]
    PROTO["Protocol<br/>websocket_protocol / mqtt_protocol"]
    AS["AudioService<br/>audio_service.cc"]
    AFE["AudioProcessor + WakeWord<br/>afe_audio_processor / afe_wake_word"]
    CODEC["SelectableAudioCodec<br/>I2S INMP441 / MAX98357 / WROOM"]
    STREAM["S3PcmStreamer<br/>PCM/Opus → WROOM"]
    LINK["BtLink<br/>bt_link.cc"]
    MCP["McpServer<br/>JSON-RPC"]
    WEB["web_server + web_console<br/>REST/SSE"]
    MEDIA["Esp32Music / Esp32Radio<br/>AudioStreamPlayer"]
    BOARD["Board (WifiBoard)<br/>boards/common"]
    OTA["Ota + OtaServer"]
    NET["WifiStation / EspNetwork"]
    HW["ESP-IDF drivers<br/>I2S, I2C, SPI, GPIO, Wi-Fi"]

    MAIN --> APP
    APP --> PROTO
    APP --> AS
    APP --> MCP
    APP --> WEB
    APP --> MEDIA
    APP --> OTA
    APP --> BOARD
    AS --> AFE
    AS --> CODEC
    AS --> STREAM
    STREAM --> LINK
    WEB --> LINK
    CODEC --> HW
    BOARD --> NET
    NET --> HW
    PROTO --> NET
```

---

## 3. Trách nhiệm từng module

### 3.1 `Application` — bộ điều phối trung tâm

File: `src/application.h`, `src/application.cc`.

- Sở hữu **state machine** (`DeviceState`) và `main_event_loop`.
- Sở hữu `AudioService`, `Protocol`, `McpServer` (singleton), `Esp32Music`,
  `Esp32Radio`.
- Khởi động web console, web server, BtLink (qua `web_server::Start()`).
- Bootstrap AI server trong task riêng (`AiServerConnectTask`) để thiết bị
  vẫn dùng được phần local khi chưa có WiFi.
- Chuyển tiếp sự kiện server → state máy: `tts`, `stt`, `llm`, `mcp`,
  `system`, `alert`, `custom`, `error`.

### 3.2 `Protocol` — kênh tới AI server

File: `src/protocols/protocol.h`, `websocket_protocol.*`, `mqtt_protocol.*`.

- Chọn transport theo cấu hình OTA: nếu response có `mqtt` → `MqttProtocol`;
  nếu có `websocket` → `WebsocketProtocol`; mặc định MQTT.
- `Protocol` là abstraction: mở/đóng audio channel, gửi Opus, nhận Opus,
  gửi wake word, abort, gửi text.
- WebSocket mang cả JSON control và binary Opus trên một kết nối.
- MQTT tách control (MQTT) và audio (UDP + AES), phù hợp mạng chặn WebSocket.

### 3.3 `AudioService` — pipeline âm thanh

File: `src/audio/audio_service.h/.cc`.

- Tạo task `audio_input`, `audio_output`, `opus_codec`.
- Encoder: **16 kHz mono**, complexity 0, frame **60 ms**.
- Decoder: sample rate = `codec->output_sample_rate()` (24 kHz).
- Queue: encode tối đa 2, playback 2, send/decode `2400/60 = 40` gói (~2,4 s).
- Quản lý 4 chế độ song song qua event group:
  `AS_EVENT_MIC_TEST_RUNNING`, `AS_EVENT_AUDIO_TESTING_RUNNING`,
  `AS_EVENT_WAKE_WORD_RUNNING`, `AS_EVENT_AUDIO_PROCESSOR_RUNNING`.
- Resampler 24 kHz → 16 kHz cho mic; resampler ngược cho output nếu server
  khác tần số codec.
- `PlaySound()` phát file OGG nhúng (popup/success/lỗi).

### 3.4 `SelectableAudioCodec` — một codec, nhiều đường

File: `src/audio/codecs/selectable_audio_codec.h/.cc`.

Đây là **trái tim phần cứng audio**. Thay vì nhiều class codec, chỉ có một
class với hai enum:

```cpp
enum class AudioInputType  { kUart, kInmp441 };
enum class AudioOutputType { kUart, kWroom, kMax98357, kNone };
```

- Giá trị mặc định lấy từ Kconfig (`CONFIG_AUDIO_INPUT_*`,
  `CONFIG_AUDIO_OUTPUT_*`), sau đó override bởi NVS `audio/input_type`,
  `audio/output_type`.
- Đổi lúc chạy qua `SetAudioInputType()` / `SetAudioOutputType()` (gọi từ
  `/api/audio`); giá trị được ghi lại NVS.
- `ApplyInputLocked()` / `ApplyOutputLocked()` cấu hình I2S, bật/tắt amp
  (`amp_sd`), và chọn sink.
- Với `kWroom`, `IsOutputReady()` phụ thuộc `BtLink::A2dpConnected()` **và**
  `BtLink::WroomTcpConnected()` (tên giữ nguyên; thực chất là WROOM còn sống
  trên link SPI).
- Mic được xử lý thêm: band-pass + **noise gate** có hysteresis
  (`kNgOpen 520/kNgClose 200/kNgFloor 0.04`) + **VAD + AGC chậm**:
  VAD dùng RMS block 5 ms, median `kSpeechMedianBlocks=11` (55 ms), onset
  `kSpeechOnsetBlocks=12`, hangover 50 block (250 ms), ngưỡng mở
  `max(noise_floor*3.2, 55)` / đóng `max(noise_floor*2.4, 32)`.
  AGC chỉ nâng gain khi `speech_active_` (đỉnh > `floor_ref =
  max(noise_floor*22, 900)`) lên tới `kAgcTarget 14000` (-7 dBFS), trần
  `kAgcMaxGain 20` (26 dB). Phòng yên (noise_floor ~15) → `speech 0`,
  `agc 0 dB`, `out rms 0-1` (đo thực 26/12: trước đó VAD bật nhầm liên tục,
  AGC phóng 13-26 dB, out rms 93-2152). Nói gần không bị limiter bóp.
  **Chú ý:** `speech_hist_[]` trong `.h` phải `>= kSpeechMedianBlocks`
  (đã sửa 9→11; lệch gây buffer overflow → panic LoadProhibited).
  Log 5 s/lần in `agc x…, dinh …` cạnh `in/out rms peak`, `nen`, `speech`,
  `open`, `clip`.

### 3.5 `S3PcmStreamer` — cầu PCM/Opus sang WROOM

File: `src/audio/s3_pcm_streamer.h/.cc`.

- Dùng **một** encoder/task cho hai nguồn: mic (`StartMic`) và PCM nội bộ
  (`PushPcm` từ nhạc/radio/âm thanh hệ thống).
- Resample về 24 kHz mono, encode Opus, đẩy sang WROOM.
- Voice AI đi đường khác: `ForwardCompressedPacket` chuyển tiếp gói Opus của
  server mà không encode lại.
- Tự gửi `OPUS_END` sau ~2 s không còn dữ liệu; `FlushPcm()` khi voice chiếm
  stream; `SetVoiceActive()` để sink PCM im lặng đúng lúc.
- FIFO nhạc/radio **160 KB** (~3,3 s) với high-water 40 KB, chờ tối đa 8 s
  (trước 96 KB / 12 KB / 5 s) để hấp thu burst HLS/shotcast VOV; FIFO mic
  vẫn 32 KB.
- `SetPaused()` / `SetDropOpusData()` phục vụ debug.

### 3.6 `BtLink` — kênh S3 ↔ WROOM

File: `src/link/bt_link.h/.cc`, wire format `src/link/bt_link_protocol.h`.

- S3 là SPI master (`SPI2_HOST`, mode 1, 5 MHz), mỗi transaction full-duplex
  trao đổi đồng thời **524 byte MOSI** (COMMAND/HEARTBEAT/OPUS_START/OPUS_DATA/
  OPUS_END/PCM_STOP) và **524 byte MISO** (STATUS hoặc HEARTBEAT filler), cùng
  CRC-16; WROOM báo sẵn sàng bằng chân READY (S3 GPIO8 ← WROOM GPIO25) + ISR
  cạnh lên.
- Không còn UART link giữa S3 và WROOM. Task `bt_bus` gửi HEARTBEAT poll MISO
  mỗi ~20 ms khi không có audio/lệnh khác; task `bt_link` xử lý hàng đợi lệnh,
  retry, timeout, cờ "busy"; mọi truy cập bus dùng chung `g_spi_mutex`.
- S3 vẫn phát SoftAP `AI_BOT` / `123456789` / `192.168.4.1` nhưng chỉ cho web
  UI điện thoại; WROOM không kết nối Wi-Fi.
- Liveness: mọi frame MISO/MOSI hợp lệ cập nhật mốc sống; quá 20 s không có
  frame → WROOM coi như mất, clear A2DP/busy, tăng `ConnectionEpoch` khi sống
  lại.
- Quản lý hàng đợi lệnh, retry, timeout, cờ "busy" khi WROOM đang bận.
- Cung cấp trạng thái A2DP cho codec và web UI.

### 3.7 `McpServer` — công cụ cho LLM

File: `src/mcp/mcp_server.*`, đăng ký tool ở
`src/features/mcp_server_features.cc` và `Board::InitializeTools()`.

- Nhận `{"type":"mcp","payload":{...}}` từ server, chạy JSON-RPC tool call.
- Tool chung: `self.get_device_status`, `self.audio_speaker.set_volume`.
- Tool media: `self.music.play_song`, `self.music.set_display_mode`,
  `self.radio.play_station`, `self.radio.get_stations`.

### 3.8 Web console & HTTP server

File: `src/web/web_console.*`, `src/web/web_server.*`, `src/web/index.html`.

- `web_console` giữ ring buffer 200 dòng chat/log, mirror ra `ESP_LOG`.
- `web_server` mở httpd `:80`, đăng ký `/`, `/api/*`, và attach route OTA
  (`/ota`, `/assets`) từ `OtaServer`.
- Khởi động `BtLink` và mDNS (`ai_bot.local`) + DNS nội bộ cho AP.
- UI một file HTML nhúng qua `EMBED_FILES`, cập nhật bằng SSE `/api/events`.

### 3.9 Media

File: `src/features/music/`.

- `AudioStreamPlayer` là base: tải HTTP/SD, buffer PSRAM, decode MP3/AAC/FLAC/
  WAV, down-mix mono, volume, pause/resume, FFT/display callback.
- `Esp32Music`: tìm bài qua server nhạc riêng hoặc **Deezer** (preview 30 s),
  lyric qua `LyricManager`.
- `Esp32Radio`: danh sách đài VOV/Hà Nội/KALI/RFI…, stream live, tự nối lại
  khi server đóng kết nối.

### 3.10 Board & phần cứng

File: `src/boards/common/`.

- `Board` là abstract; `WifiBoard` thêm mạng; `XiaozhiAIIoTEs3n28p` là board
  cụ thể (khai báo bằng `DECLARE_BOARD`).
- `config.h` chứa toàn bộ GPIO và tham số board.
- `board.cc` tạo UUID (lưu NVS `board/uuid`), quản lý pin, nút BOOT, LED,
  power save, pin/LED mặc định.
- `PowerManager` đọc pin qua ADC1 channel 8 (GPIO9), nhiệt độ chip.

---

## 4. Task & luồng chạy

| Task | Stack | Ưu tiên | Core | Vai trò | Nguồn |
|---|---|---|---|---|---|
| `main_event_loop` | 5 KB | 3 | any | Xử lý event group, state, send audio | `application.cc:466` |
| `ai_server` | 8 KB | 3 | any | Chờ STA có IP → OTA → protocol | `application.cc:505` |
| `audio_input` | 6 KB (static) | 8 | 0 | Đọc mic / wake word / test | `audio_service.cc:94` |
| `audio_output` | 3 KB | 4 | any | Ghi PCM ra codec | `audio_service.cc:113` |
| `opus_codec` | 25 KB | 2 | any | Encode/decode Opus | `audio_service.cc:163` |
| `bt_bus` | 6 KB | 3 | any | Poll SPI HEARTBEAT/STATUS, nhận MISO, liveness | `bt_link.cc:608` |
| `bt_link` | 4 KB | 2 | any | Xử lý hàng đợi lệnh/retry/timeout, gửi COMMAND qua SPI | `bt_link.cc:614` |
| `web_sse` | 6 KB | 4 | any | SSE stream cho web UI | `web_server.cc:1130` |
| `ai_bot_dns` | 4 KB | 2 | any | DNS nội bộ AP | `ai_bot_dns.cc:249` |
| LVGL/display | — | — | — | **Không tồn tại** (headless) | — |

> Số liệu stack/priority lấy trực tiếp từ `xTaskCreate*`. Khi thêm task mới,
> cân nhắc PSRAM cho stack lớn và ghim core để tránh tranh chấp WiFi/lwIP.

---

## 5. Bộ nhớ & flash

### 5.1 Partition (`partitions/16m.csv`)

| Partition | Offset | Size | Ghi chú |
|---|---|---|---|
| `nvs` | `0x9000` | `0x4000` | cấu hình WiFi/audio/mic/uuid |
| `otadata` | `0xd000` | `0x2000` | chọn ota_0/ota_1 |
| `phy_init` | `0xf000` | `0x1000` | RF calib |
| `ota_0` | `0x20000` | `0x3f0000` | app slot 0 |
| `ota_1` | — | `0x3f0000` | app slot 1 (OTA) |
| `assets` | `0x800000` | `8M` | SPIFFS assets (model wake word, web) |

> Bảng này đã được kiểm chứng: `gen_esp32part.py` sinh ra `partitions.bin`
> **giống hệt từng byte** với file trong `.pio/build/esp32-s3-n16r8-idf/`.
> `sdkconfig.defaults` và `platformio.ini` đều trỏ `partitions/16m.csv`.
> App dùng 2,79 MiB / 3,94 MiB slot (~71%), còn ~1,1 MiB cho OTA.
>
> Lưu ý: `assets` 8 MiB nhưng `Assets::InitializePartition()` mmap toàn bộ
> partition, cần đủ 128 trang MMU 64 KiB. `nvs` chỉ 16 KiB (nhỏ hơn mặc định
> 24 KiB) — đủ cho SSID/danh sách thiết bị BLE nhưng không dư dả.

### 5.2 PSRAM

- Octal PSRAM **40 MHz** (không phải 80 MHz) vì board marginal ở 80 MHz →
  cache error.
- Bật `SPIRAM_FETCH_INSTRUCTIONS`, `SPIRAM_RODATA`, `SPIRAM_ECC_ENABLE`
  để né errata IDFGH-17930.
- Buffer media (HTTP, decoder) cấp trong PSRAM; stack task nhỏ trong internal.

### 5.3 Cấu hình build

- `sdkconfig.defaults`: WiFi IRAM opt, AMPDU TX/RX **tắt**, lwIP core locking,
  task WDT 10 s, wake word Sophia, audio input INMP441, output WROOM.
- `sdkconfig.esp32-s3-n16r8-idf`: bản sinh ra; **phải xoá** sau khi sửa
  `sdkconfig.defaults`.
- `src/Kconfig.projbuild`: lựa chọn board, ngôn ngữ, audio, wake word, AEC.

---

## 6. Các quyết định thiết kế then chốt

### 6.1 Headless hoàn toàn

LCD ILI9341 + touch FT6236 + LVGL đã bị loại khỏi build (`LCD_DISPLAY_ENABLED 0`).
`GetDisplay()` trả `NoDisplay`; mọi lời gọi `display->...` là no-op an toàn.
Lý do: tiết kiệm ~2 MB PSRAM, bỏ task LVGL, tránh TWDT do SPI TX lỗi.
Người dùng tương tác qua web console.

### 6.2 APSTA: vừa STA vừa AP

- STA: kết nối router để lên AI server/OTA/nhạc.
- AP `AI_BOT`: để điện thoại kết nối trực tiếp mở web UI, **không phụ thuộc
  router**. AP vẫn sống khi router mất. WROOM không còn dùng Wi-Fi mà nối S3
  qua một bus SPI full-duplex.
- Chỉ một nơi gọi `esp_wifi_set_mode/set_config`: `WifiStation::StartSoftAp`
  (mở rộng bit AP, không ghi đè STA).

### 6.3 "AI bootstrap" tách khỏi khởi động

`Application::Start()` vào `idle` ngay, không chờ WiFi. Task `ai_server` chờ
STA có IP rồi mới chạy `CheckAssetsVersion` → `CheckNewVersion` → protocol.
Nhờ vậy máy vẫn dùng được local (BT/WROOM, web) khi chưa cấu hình WiFi.

### 6.4 Nhạc pause, radio stop

- Nhạc là stream hữu hạn: **pause** khi bắt đầu lượt thoại, **resume** khi về
  idle.
- Radio là stream live: **stop** khi có lượt thoại; resume sau vài chục giây
  sẽ phát lại audio cũ, không còn "trực tiếp".

### 6.5 Forward Opus thay vì transcode

Khi output là WROOM và voice AI đang nói, gói Opus từ server được chuyển tiếp
nguyên trạng. Chỉ nhạc/radio/mic test mới cần encode lại. Điều này giảm CPU và
tránh méo tiếng do decode → encode hai lần.

### 6.6 Web-first, không UART console

UART console cũ đã bị xoá. Mọi cấu hình (WiFi, AI server, mic, audio path,
WROOM command) đi qua HTTP API. Log vẫn mirror ra UART để `pio device monitor`.
