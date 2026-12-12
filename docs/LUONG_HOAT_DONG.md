# Luồng hoạt động

Tài liệu mô tả **các flow thực tế** của firmware, bám theo code trong `src/`.
Dùng để debug hành vi trên board thật hoặc trước khi sửa state machine.

---

## 1. Khởi động (boot → idle)

```mermaid
sequenceDiagram
    participant ROM as Bootloader
    participant MAIN as app_main
    participant APP as Application
    participant AS as AudioService
    participant NET as WifiBoard
    participant WEB as web_server
    participant AI as ai_server task

    ROM->>MAIN: app_main()
    MAIN->>MAIN: esp_event_loop_create_default()
    MAIN->>MAIN: nvs_flash_init() (erase nếu lỗi)
    MAIN->>APP: GetInstance().Start()
    APP->>APP: SetDeviceState(starting)
    APP->>APP: đọc NVS mic/enabled
    APP->>AS: Initialize(codec) + Start()
    APP->>APP: tạo main_event_loop (prio 3)
    APP->>NET: StartNetwork() → WifiStation::Start()
    APP->>WEB: web_console::Init()
    APP->>WEB: web_server::Start()
    WEB->>WEB: BtLink::Start() (AP cho web UI + SPI full-duplex tới WROOM)
    WEB->>WEB: mDNS ai_bot.local + DNS nội bộ
    APP->>APP: InitMusic() / InitRadio()
    APP->>AI: tạo task ai_server
    APP->>APP: SetDeviceState(idle)
    AI->>NET: chờ STA có IP
    AI->>AI: CheckAssetsVersion()
    AI->>AI: CheckNewVersion(ota)
    AI->>AI: chọn MQTT/WebSocket, Start()
    AI->>APP: idle + phát success sound
```

Điểm cần nhớ:

- Web server và BtLink chạy **trước** khi có WiFi STA.
- Không có WiFi → máy vẫn `idle`, vẫn dùng web qua AP và WROOM qua SPI.
- `CheckNewVersion` chờ tối đa ~2 phút cho STA; thất bại thì bỏ qua, không chặn.

---

## 2. State machine

Các state nằm trong `DeviceState` (`src/device_state.h`), chuỗi tên ở
`STATE_STRINGS[]` trong `application.cc`.

```mermaid
stateDiagram-v2
    [*] --> starting
    starting --> idle
    idle --> connecting: wake word / nút BOOT / text query
    connecting --> listening: mở audio channel OK
    connecting --> idle: lỗi kết nối
    listening --> speaking: server bắt đầu TTS
    listening --> idle: VAD stop / người dùng dừng
    speaking --> listening: hết TTS, auto-listen
    speaking --> idle: hết TTS, manual stop
    speaking --> listening: barge-in (wake word)
    idle --> activating: chưa kích hoạt
    activating --> idle: có activation / bỏ qua
    idle --> upgrading: OTA/assets
    upgrading --> idle
    idle --> audio_testing: test loa/mic
    audio_testing --> idle
    idle --> wifi_configuring: cấu hình WiFi (legacy)
    wifi_configuring --> audio_testing
    any --> fatal_error: lỗi protocol
    fatal_error --> idle: dismiss
```

### 2.1 Bảng chuyển state chính

| Từ | Sự kiện | Đến | Ghi chú |
|---|---|---|---|
| `idle` | wake word "Sofia" | `connecting` → `listening` | `OnWakeWordDetected()` |
| `idle` | click nút BOOT | `connecting`/`listening` | `ToggleChatState()` |
| `idle` | text từ web | `connecting` → `speaking` | `SendTextQuery()` |
| `listening` | server gửi `tts start` | `speaking` | `OnIncomingJson` |
| `speaking` | `tts stop`, auto-stop | `listening` | tiếp tục hội thoại |
| `speaking` | `tts stop`, manual | `idle` | đóng channel |
| `speaking` | wake word / nút | `listening` | `AbortSpeaking()` |
| bất kỳ | lỗi mạng | `idle` + alert | `MAIN_EVENT_ERROR` |
| `idle` | có bản OTA/assets | `upgrading` | `CheckNewVersion` |

### 2.2 Việc xảy ra khi vào/ra `idle`

`SetDeviceState()` làm thêm:

- **Rời idle** → `PauseMusicForVoice()` + `StopOtherMedia(kMusic)`.
- **Về idle** → `audio_service_.ResetDecoder()`, `ResumeMusicAfterVoice()`,
  reset output sample rate về giá trị gốc.
- Bật/tắt wake word theo `mic_enabled_ && !mic_test_enabled_`.
- Cập nhật LED (`led->OnStateChanged()`).

> Thiếu bước reset decoder khi về idle sẽ làm radio/nhạc "kẹt" sau một lượt
> hỏi đáp: AI báo "đã mở VOV1" nhưng loa im.

---

## 3. Voice uplink — mic → server

```mermaid
flowchart LR
    MIC["INMP441<br/>I2S 24 kHz"] --> IN["audio_input task<br/>band-pass + AGC + noise gate"]
    IN -->|"PCM 24 kHz"| RS["resample 24→16 kHz"]
    RS --> AFE["AFE processor<br/>NS + VAD"]
    AFE -->|"frame 60 ms = 960 mẫu"| EQ[["encode queue ≤ 2"]]
    EQ --> OC["opus_codec task<br/>Opus 16 kHz mono c0"]
    OC --> SQ[["send queue ≤ 40 (~2,4 s)"]]
    SQ --> MEL["main_event_loop<br/>MAIN_EVENT_SEND_AUDIO"]
    MEL -->|"WS binary / MQTT+UDP"| SRV["AI server"]
```

Chi tiết theo trạng thái:

1. **Idle** — `EnableWakeWordDetection(true)`, `EnableVoiceProcessing(false)`.
   `audio_input` chỉ đẩy mẫu cho wake word (AFE wakenet "Sophia").
2. **Wake word khớp** — callback đặt `MAIN_EVENT_WAKE_WORD_DETECTED`.
   `OnWakeWordDetected()`:
   - `audio_service_.EncodeWakeWord()` (nếu `CONFIG_SEND_WAKE_WORD_DATA`);
   - mở audio channel nếu chưa mở;
   - gửi các gói wake word đã encode (nghỉ 2 ms mỗi 8 gói để tránh nghẽn);
   - `SendWakeWordDetected()` + `SetListeningMode()`.
3. **Listening** — `EnableVoiceProcessing(true)`; AFE chạy NS/VAD; PCM đã
   resample 16 kHz được encode và đẩy vào send queue.
4. **Server VAD stop** — server gửi `tts start`, máy sang `speaking`.

> Mic mặc định **tắt** ở lần đầu (NVS `mic/enabled=false`). Nếu tắt, wake word
> và mic test không chạy; web console hiện cảnh báo. Bật bằng nút **Mic ON**
> hoặc `POST /api/mic`.

---

## 4. Voice downlink — server → loa

```mermaid
flowchart LR
    SRV["AI server<br/>Opus 24 kHz"] -->|"WS binary / MQTT+UDP"| PR["Protocol"]
    PR --> DQ[["decode queue ≤ 40"]]
    DQ --> DEC["opus_codec task<br/>decode"]
    DEC --> PQ[["playback queue ≤ 2"]]
    PQ --> OUT["audio_output task"]
    OUT --> CODEC["SelectableAudioCodec"]
    CODEC -->|"output=spk"| MAX["MAX98357 → loa I2S"]
    CODEC -->|"output=wroom, forward Opus"| LINK["BtLink SPI full-duplex"]
    LINK --> WROOM["WROOM decode → A2DP"]
```

Hai nhánh output:

- **MAX98357**: decode Opus → PCM 24 kHz → I2S TX → amp.
- **WROOM**: khi `device_state == speaking`, gói Opus từ server được
  `S3PcmStreamer::ForwardCompressedPacket` gửi thẳng sang WROOM (không decode
  rồi encode lại). WROOM giải mã và phát Bluetooth.

Điều kiện phát: `codec->IsOutputReady()` và `device_state == speaking`.
Với WROOM, `IsOutputReady()` = A2DP connected **và** link SPI connected.

---

## 5. Kênh S3 ↔ WROOM (Bluetooth qua một bus SPI full-duplex)

```mermaid
sequenceDiagram
    participant S3 as ESP32-S3
    participant AP as SoftAP AI_BOT
    participant W as ESP32-WROOM
    participant BT as Loa Bluetooth

    S3->>AP: StartSoftAp(AI_BOT, 123456789) (web UI điện thoại)
    W-->>S3: STATUS LINK_CONNECTED (MISO 524 B)
    W-->>S3: STATUS A2DP_CONNECTED / STREAMING
    S3->>W: COMMAND "play"/"pause"/"next"/... (MOSI 524 B)
    W-->>S3: STATUS LINK_BUSY (ACK sớm, MISO)
    W-->>S3: STATUS COMMAND_DONE (MISO)
    loop mỗi ~20 ms khi bus rảnh
        S3->>W: HEARTBEAT (MOSI 524 B, poll STATUS)
        W-->>S3: STATUS hoặc HEARTBEAT filler (MISO 524 B)
    end
    S3->>W: OPUS_START (channels, sample_rate) [SPI 524 B]
    loop mỗi frame Opus
        S3->>W: OPUS_DATA [seq u16][Opus] [SPI 524 B]
        W-->>S3: STATUS nếu có / HEARTBEAT filler [MISO 524 B]
    end
    S3->>W: OPUS_END
    W->>BT: A2DP stream
```

Quy tắc quan trọng:

- WROOM `spi_link_task` chạy **tuần tự**: arm → chờ xong → giữ READY thấp
  400 µs (S3 poll, cần thấy READY=0) → xử lý frame → arm lại; dùng
  `done->trans_len`. Bản "arm sớm" dùng chung một struct `trans` làm S3 log
  `SPI MISO frame khong hop le` / `READY khong ha sau transaction` → mất
  frame 1-4 s → tai nghe TWS nghe lúc trái lúc phải + giật.
- WROOM `opus_stream_write_udp` (chạy trong task SPI) **không giữ mutex Opus
  vô hạn**: chờ tối đa 20 ms, bận thì bỏ frame (seq vẫn liên tục, WROOM
  PLC). Trước đây chờ `portMAX_DELAY` trong khi decode task giữ mutex →
  `spi gap 1320/3854 ms` → ring PCM tràn/thiếu → giật. Ring PCM WROOM 8 →
  **16 KB** (~186 ms), prebuffer 4 KB; decode task chỉ delay 1 tick khi
  ring đầy (thay 3 tick); `opus_stream_start` chờ mutex tối đa 200 ms.
- **Khi audio đang chạy** (có `OPUS_DATA` trong 200 ms qua), `bt_bus` KHÔNG gửi
  `HEARTBEAT`: chính transaction `OPUS_DATA` poll MISO và duy trì liveness.
  Trước đây HEARTBEAT tranh mutex/READY với `OPUS_DATA` (mutex 15 ms, READY
  15 ms) -> S3 drop frame (`spi drop 67/15 s`) -> WROOM underrun/PLC -> tiếng
  ngắt quãng, tai nghe TWS lệch kênh nghe như "một bên tai rồi đổi qua lại".
  READY timeout cho `OPUS_DATA` nay 25 ms. WROOM copy frame RX ra `s_proc_frame`
  rồi arm lại DMA ngay (`spi_slave_queue_trans` + `spi_slave_get_trans_result`)
  trước khi `handle_link_frame` chạy để READY thấp ngắn.
- **Chỉ một nguồn Opus tại một thời điểm.** Voice AI forward Opus; nhạc/radio/
  mic test dùng `PushPcm`; `SetVoiceActive(true)` làm sink PCM im lặng.
- Khi chuyển từ voice sang media, `SetDeviceState(idle)` gọi
  `ResetDecoder()` và `ResumeMusicAfterVoice()`.
- `OPUS_DATA` có seq 16-bit; WROOM chèn PLC cho gap 1..5 frame, resync nếu lớn
  hơn. S3 chờ READY trước mỗi khung SPI; timeout thì drop frame và tăng
  `PcmUdpDropCount`, không hủy stream.
- Link mất sau 20 s không có frame hợp lệ trên SPI: S3 clear A2DP/busy và
  tăng `ConnectionEpoch` khi WROOM sống lại để gửi lại `OPUS_START`.
- `OPUS_END` không cắt stream: WROOM phát hết ring rồi giữ A2DP **STREAMING
  liên tục** (data callback đọc toàn số 0). Không suspend khi idle hay khi mất
  link, vì loa (vd EW90) tự ngắt A2DP nếu kết nối vài giây mà stream chưa START
  (`reason=1` rồi page timeout `0x104`). Khi tự kết nối lại, WROOM bật stream
  ngay, không đợi `OPUS_START` từ S3.
- Lệnh `connect` (quét + page Bluetooth) có thể mất ~55 s; S3 giữ cờ busy tới
  120 s để không retry chồng.
- Khi vòng auto-reconnect đang page (state CONNECTING), lệnh `scan` /
  `connect` của người dùng **huỷ auto-reconnect**
  (`bt_a2dp_cancel_auto_reconnect`) rồi chờ page hiện tại kết thúc (≤ ~11 s,
  không ép disconnect khi BTC_AV OPEN để tránh crash) rồi tiếp tục — trước
  đây bị từ chối ngay nên loa rớt kết nối là không thể nối lại.
- WROOM `opus_stream_start()` **không stop/realloc lại decoder + ring khi
  tham số trùng** (channels/rate đang chạy): chỉ reset counters + ring.
  Trước đây mỗi `OPUS_START` (S3 gửi lại khi gap > 500 ms / RequestRestart /
  reconnect) đều free + alloc lại 18 KB + 8 KB → phân mảnh heap internal
  đến mức block lớn nhất còn 32 B (`THIEU block 768 B cho SBC`) → SBC encoder
  malloc fail → panic LoadProhibited, WROOM reset ("BLE bị đá ra").
- Watchdog `check_stream_watchdog` so sánh **`s_feed_cb_calls`** (tổng số
  lần `a2d_data_cb` được gọi) — trước đó so sánh `s_feed_cb_active` (biến
  đếm đang-chạy, luôn về 0 giữa 2 callback) → watchdog tưởng "không có data
  cb" nên ép disconnect A2DP sai sau 5 s (log `a2dp: stream ket, dang noi
  lai` lặp lại = "thường xuyên đứt kết nối BLE").
- `AudioService::CheckAndUpdateAudioPowerState()` **không tắt output** khi
  đường WROOM đang stream (`S3PcmStreamer::IsActive()` / `IsVoiceActive()`):
  mic test / radio / voice forward Opus không đi qua `AudioService::Write`
  nên `last_output_time_` không được cập nhật → sau 15 s codec bị disable,
  `S3PcmStream` hết dữ liệu giữa lúc phát (`PCM -> WROOM xong: 12 goi`).
- Watchdog stream kẹt: nếu STREAMING mà `a2d_data_cb` không được gọi 5 s
  (ACL rớt ngầm, TxAaQ đầy 12, `req 0/enc 0`, ring PCM tràn `ringday` tăng
  → VOV giật lag sau ~10 phút) thì WROOM ép disconnect để BT stack đóng
  ACL và auto-reconnect nối lại (`a2dp: stream ket, dang noi lai`).
- Toàn bộ đường tiếng của bot là **mono** (Opus 24 kHz 1 kênh), nên WROOM
  nhân đôi L=R khi đọc ring. Trước khi đưa cho SBC, `a2d_data_cb` còn **ép
  dual-mono** (trung bình L/R nếu lệch) và cắt `n` về bội số 4 byte: một
  sample lệch (hoặc nguồn trái kênh) sẽ làm SBC mã hoá 2 kênh lệch pha →
  loa stereo nghe như tiếng "chạy" từ tai trái sang tai phải. Log WROOM in
  `L/R lech <n> (max <d>)` để biết lớp bảo vệ này có phải can thiệp.

---

## 6. Mic test (nghe tại chỗ)

```mermaid
flowchart LR
    UI["Web UI<br/>Mic test"] --> API["POST /api/mic/test"]
    API --> APP["Application::SetMicTestEnabled(true)"]
    APP --> P1["PauseMusicForVoice()"]
    APP --> P2["StopOtherMedia(kMusic)"]
    APP --> P3["tắt wake word + voice processing"]
    APP --> P4["audio_service_.EnableMicTest(true)"]
    P4 --> MIC["INMP441"] --> CODEC["codec output"]
    CODEC -->|"spk"| SPK["MAX98357"]
    CODEC -->|"wroom"| ST["S3PcmStreamer::StartMic()"] --> WROOM["WROOM → BT"]
```

- Chỉ cho phép khi `device_state == idle`.
- Khi tắt test: bật lại mic/wake word, `ResumeMusicAfterVoice()`.
- Nếu output = WROOM, `S3PcmStreamer::FlushPcm()` trước/sau để tránh lẫn
  stream.

---

## 7. Nhạc & radio

```mermaid
flowchart TD
    U["Người dùng / LLM"] --> T{"Nguồn lệnh"}
    T -->|"MCP self.music.play_song"| M["Application::PlayMusic()"]
    T -->|"MCP self.radio.play_station"| R["Application::PlayRadio()"]

    M --> M1{"NVS wifi/music_url?"}
    M1 -->|"có"| MS["GET music_url/stream_pcm"]
    M1 -->|"trống"| DZ["Deezer search (preview 30 s)"]
    MS --> P["AudioStreamPlayer"]
    DZ --> P
    R --> P

    P -->|"HTTP stream"| DEC["decode MP3/AAC/FLAC"]
    DEC --> PCM["PCM 24 kHz mono"]
    PCM --> S3S["S3PcmStreamer::PushPcm"]
    S3S --> W["WROOM → Bluetooth"]
    PCM -->|"output=spk"| I2S["MAX98357"]
```

Hành vi khi có lượt thoại:

| Media | Khi vào Listening/Speaking | Khi về Idle |
|---|---|---|
| Nhạc (hữu hạn) | `PauseStream()` | `ResumeStream()` nếu chưa bị stop |
| Radio (live) | `Stop()` | không resume |
| Mic test | dừng | — |

`StopOtherMedia(except)` là nơi duy nhất dọn media, tránh hai nguồn cùng đẩy
PCM vào `S3PcmStreamer` (gây trộn tiếng/giật).

---

## 8. OTA & kích hoạt

```mermaid
sequenceDiagram
    participant APP as Application
    participant OTA as Ota
    participant SRV as OTA server
    participant AS as Assets

    APP->>AS: CheckAssetsVersion()
    alt có download_url
        APP->>AS: Download + Apply (upgrading)
    end
    APP->>OTA: CheckVersion(CONFIG_OTA_URL)
    OTA->>SRV: POST /ota/ (headers Device-Id, Client-Id, ...)
    SRV-->>OTA: JSON: version, websocket/mqtt, activation, assets
    alt có firmware mới
        OTA->>SRV: tải app → ghi ota_1 → reboot
    end
    alt chưa kích hoạt
        APP->>APP: activating + hiện activation code
    end
    APP->>APP: chọn MQTT/WebSocket, Start()
```

- OTA URL lấy từ NVS `wifi/ota_url`, mặc định `CONFIG_OTA_URL`.
- Retry tối đa 10 lần, backoff 10 s ×2; mất WiFi thì chờ reconnect ~60 s.
- `/ota` và `/assets` được attach vào httpd `:80` của web server (không mở
  cổng riêng).

---

## 9. Web console

```mermaid
sequenceDiagram
    participant B as Browser
    participant WS as web_server :80
    participant APP as Application
    participant LINK as BtLink

    B->>WS: GET /
    WS-->>B: index.html
    B->>WS: GET /api/events (SSE)
    WS-->>B: state/chat/log realtime
    B->>WS: POST /api/chat {text}
    WS->>APP: SendTextQuery(text)
    B->>WS: POST /api/audio {input, output}
    WS->>APP: codec->SetAudioType()
    B->>WS: POST /api/wroom {cmd}
    WS->>LINK: send command → WROOM
    B->>WS: POST /api/wifi/try {ssid,password}
    WS->>APP: WifiStation::TryConnect()
```

- UI cập nhật chính bằng SSE; `GET /api/state` poll 10 s làm fallback.
- Mọi route `/api/*` hiện **không chặn theo AP** (`GuardApOnly` trả `ESP_OK`),
  nên truy cập được cả qua IP STA/mDNS `ai_bot.local`.
- AP giới hạn 4 client (WROOM + điện thoại/PC).

---

## 10. Chế độ lỗi & phục hồi

| Tình huống | Hành vi |
|---|---|
| Chưa có WiFi | `idle`, web qua AP vẫn chạy, `ai_server` chờ |
| Mất WiFi giữa phiên | protocol báo lỗi → `MAIN_EVENT_ERROR` → `idle` + alert |
| Server đóng audio channel | `OnAudioChannelClosed` → về `idle`, reset text query |
| WROOM mất link SPI hoặc A2DP | `IsOutputReady()` false → không đẩy Opus; web hiện trạng thái |
| Loa Bluetooth báo `reason=1`, page timeout `0x104` | WROOM giữ A2DP STREAMING im lặng (không suspend) và tự page lại (nhanh 300 s, sau đó 60 s/lần); stream được bật lại ngay sau khi kết nối |
| Mic tắt | wake word/mic test không chạy; chat text vẫn hoạt động |
| Heap cạn | `web_console` có heap watchdog; log heap mỗi 10 s |
| Lỗi task watchdog | kiểm tra task nặng: `opus_codec`, HTTP stream, `bt_bus` |
