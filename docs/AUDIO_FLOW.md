# Luồng xử lý: Micro → AI → Loa

Tài liệu mô tả **chính xác theo code** đường đi của một câu nói: từ mẫu PCM đầu
tiên đọc từ micro, qua xử lý/ mã hoá/ gửi server, đến khi tiếng trả lời phát ra
loa. Trạng thái build hiện tại: **không bật AEC** (cả device lẫn server), VAD do
server quyết định.

---

## 1. Tổng quan trong một hình

```mermaid
flowchart LR
    MIC(("MIC<br/>ES8311")) -->|"I2S0 DMA<br/>24 kHz mono"| IN["audio_input<br/>task (prio 8, core 0)"]
    IN -->|"resample 24k → 16k"| AFE["AFE<br/>NS + VAD (+AEC nếu bật)<br/>audio_communication (prio 3)"]
    AFE -->|"frame 60 ms = 960 mẫu"| EQ[["encode queue<br/>max 2"]]
    EQ -->|"Opus encode"| OC["opus_codec<br/>task (prio 2)"]
    OC -->|"Opus ~40-120 B/frame"| SQ[["send queue<br/>max 40 (~2,4 s)"]]
    SQ -->|"PopPacketFromSendQueue"| MEL["main_event_loop<br/>(prio 3)"]
    MEL -->|"WebSocket binary / MQTT"| SRV["Server<br/>ASR → LLM → TTS"]

    SRV -->|"Opus 24 kHz"| DQ[["decode queue<br/>max 40"]]
    DQ -->|"Opus decode + resample"| OC
    OC --> PQ[["playback queue<br/>max 2"]]
    PQ --> OUT["audio_output<br/>task (prio 4)"]
    OUT -->|"I2S0 DMA 24 kHz"| PA["ES8311 → PA GPIO1"]
    PA --> SPK(("Loa"))
```

---

## 2. Thông số thực tế

| Thông số | Giá trị | Nguồn |
|---|---|---|
| Codec | ES8311, I2S0, I2C0 addr 0x18 | `boards/.../config.h` |
| Sample rate vào/ra codec | **24 000 Hz**, mono, không có kênh reference | `AUDIO_INPUT/OUTPUT_SAMPLE_RATE` |
| Encoder Opus | 16 000 Hz, mono, complexity 0 | `audio_service.cc:38-39` |
| Frame | **60 ms** (960 mẫu @16 kHz) | `OPUS_FRAME_DURATION_MS` |
| encode queue | tối đa 2 task PCM | `MAX_ENCODE_TASKS_IN_QUEUE` |
| send queue | tối đa 40 packet ≈ **2,4 s** audio | `MAX_SEND_PACKETS_IN_QUEUE` |
| decode queue | tối đa 40 packet | `MAX_DECODE_PACKETS_IN_QUEUE` |
| playback queue | tối đa 2 task PCM | `MAX_PLAYBACK_TASKS_IN_QUEUE` |
| AEC | **tắt** (`aec_mode_ = kAecOff`) | `sdkconfig.defaults` |
| Wake word | AFE wakenet, gửi kèm dữ liệu lên server | `CONFIG_USE_AFE_WAKE_WORD`, `CONFIG_SEND_WAKE_WORD_DATA` |
| Từ đánh thức đang dùng | **"Sofia"** — model `wn9_sophia_tts` (`CONFIG_SR_WN_WN9_SOPHIA_TTS`) | `sdkconfig.defaults` (chọn lúc **compile**) |

---

## 3. Bước 0 — Idle: chờ đánh thức

Thiết bị ở `kDeviceStateIdle`, `EnableWakeWordDetection(true)` +
`EnableVoiceProcessing(false)`.

- `audio_input` đọc micro, **chỉ đưa dữ liệu cho wake word** (`wake_word_->Feed`).
- Task `audio_detection` của AFE chạy wakenet; khi khớp từ khoá:
  `AfeWakeWord::AudioDetectionTask()` → callback `on_wake_word_detected` →
  `xEventGroupSetBits(MAIN_EVENT_WAKE_WORD_DETECTED)`.
- `main_event_loop` gọi `Application::OnWakeWordDetected()`.

Từ đánh thức là **"Sofia"** (`CONFIG_SR_WN_WN9_SOPHIA_TTS=y`, model
`wn9_sophia_tts`, metadata ghi `Sophia`). Model được chọn **lúc compile**:
đổi `sdkconfig.defaults` thì phải xoá `sdkconfig.esp32-s3-n16r8-idf` và build
lại toàn bộ. Sau khi boot, log `AfeWakeWord` in ra đúng câu cần nói:

```
Wake word can noi: 'Sophia'
AFE: input='M' model='wn9_sophia_tts' wakenet=1 ns=0 vad=1 agc=0(...)
Wakenet threshold -> 0.550 (rc=1, 1=OK/-1=unsupported)
Audio detection task started, feed size: 512 fetch size: 512
```

### Chẩn đoán wake word (khi nói "Sofia" mà không thức)

`afe_wake_word.cc` có 3 log chẩn đoán, bật/tắt bằng macro
`WAKE_WORD_DIAG_INTERVAL_US` (mặc định 5 s, đặt 0 để tắt):

| Log | Ý nghĩa / cách đọc |
| --- | --- |
| `AFE in: N frames/5s size=512 rms=.. peak=..` | Mức mic **trước** AFE. `rms` < 10 = mic/I2S không có tín hiệu; nói bình thường phải ~200–3000. `N` phải ~**155** (31,25 frame × 5 s); ~84 ⇒ đang mất ~46 % mẫu (xem mục 5.1) |
| `AFE feed size mismatch: got X, expect 512` | Resampler 24 k → 16 k trả sai số sample → AFE lệch khung, **không bao giờ** detect |
| `AFE fetch: .. volume=-.. dB vad=.. wake=0 ..` | `volume` = mức trên cửa sổ receptive field của wakenet (~1.5 s, **trước AGC**). Nói "Sofia" mà < -50 dB thì wakenet mù |
| `AFE wake state=-1/1 ..` | `-1` = channel verified (suýt trúng), `1` = DETECTED |

Nếu `rms`/`volume` bình thường mà `wake=0` mãi: hạ ngưỡng
`WAKE_WORD_DETECT_THRESHOLD` (đầu `afe_wake_word.cc`, mặc định **0.55**;
model tự khai 0.647/0.649 trong `_MODEL_INFO_`, đặt `0` = giữ nguyên).

Lưu ý: đường mic có band-pass **200 Hz – 4 kHz** (4 bậc) + noise gate
(`kNgOpen`/`kNgFloor`) trong `selectable_audio_codec.cc`. Âm /s/ của "Sofia"
nằm ở 4–8 kHz nên bị cắt ~20 dB — nếu nghi ngờ, tạm nâng `mic_lp_`/`mic_lp2_`
lên 6 kHz để thử.

Wake word chỉ chạy khi **mic bật** (`Bat mic`) và state là `idle` (hoặc
`speaking` với AFE). Dừng "Test mic" **không** tắt mic nữa.

Hai đường vào khác:
- **Nhấn nút BOOT** → `ToggleChatState()` → `StartListening()`.
- **Text qua web** → `POST /api/chat` → `SendTextQuery()` gửi gói Xiaozhi
  `listen/detect` với `mode: manual`; không bật mic hoặc gửi `listen/start`.

---

## 4. Bước 1 — Mở kênh (Connecting)

```mermaid
sequenceDiagram
    participant APP as Application
    participant P as Protocol
    participant S as Server

    APP->>APP: SetDeviceState(Connecting)
    APP->>P: OpenAudioChannel()
    P->>S: WebSocket connect + headers<br/>(Authorization, Protocol-Version, Device-Id)
    P->>S: {"type":"hello", audio_params:{16k, opus, 60ms}, features:{mcp,aec}}
    S-->>P: {"type":"hello", session_id, audio_params:{sample_rate:24000, frame_duration:60}}
    P-->>APP: OnAudioChannelOpened
    APP->>APP: SetListeningMode(AutoStop)<br/>= SendStartListening("auto") + state Listening
```

Chi tiết quan trọng:
- `OnAudioChannelOpened` tắt power-save và **cảnh báo nếu sample rate của server
  khác sample rate loa** (`Server sample rate ... does not match device output`).
- Vì `aec_mode_ == kAecOff`, `SetListeningMode()` dùng `kListeningModeAutoStop` →
  thiết bị nói server "tôi nghe đây, hãy tự cắt khi hết tiếng".

---

## 5. Bước 2 — Thu âm và đẩy lên server (Listening)

### 5.1 `audio_input` (prio 8, core 0, stack 6 KB PSRAM)

```
AudioInputTask()
  └─ ReadAudioData(data, 16000, samples):
       ├─ nếu input đang tắt → codec_->EnableInput(true)
       ├─ codec_->InputData()  → I2S0 DMA → PCM 24 kHz mono
       └─ input_resampler_ 24 kHz → 16 kHz
  └─ audio_processor_->Feed(data)
```

- `GetFeedSize()` của AFE quyết định mỗi lần đọc bao nhiêu mẫu (theo model).
- **Số byte đọc I2S phải đúng của lần gọi hiện tại** (`need`), không dùng
  dung lượng scratch (`rx_scratch_size_`). Scratch chỉ **tăng** (mic test cần
  1440 mẫu @24 kHz = 11520 B, wake word/ASR chỉ cần 768 mẫu = 6144 B); nếu
  `i2s_channel_read()` đọc theo dung lượng thì sau khi chạy "Test mic" mọi
  lần đọc sau đều block 60 ms, lấy 1440 frame rồi **vứt 672 frame** → mic chỉ
  còn ~54 % mẫu, audio bị khoét lỗ 28 ms mỗi 60 ms. Triệu chứng: log chẩn
  đoán `AFE in: ~84 frames/5s` (đúng phải ~155) và wake word gần như không
  bao giờ khớp. Xem mục 3 — chẩn đoán wake word.
- Tiết kiệm điện: timer `audio_power_timer` 1 s kiểm tra, nếu **quá 15 s**
  (`AUDIO_POWER_TIMEOUT_MS`) không có dữ liệu vào/ra thì gọi
  `codec_->EnableInput(false)` / `EnableOutput(false)` và dừng timer.
  `ReadAudioData()` / `AudioOutputTask()` tự bật lại khi cần; sau khi bật input
  còn chờ `audio_input_need_warmup_` 120 ms để DMA ổn định.

### 5.2 `audio_communication` (prio 3) — AFE

```
AudioProcessorTask()
  └─ fetch_with_delay()  →  res->data (đã qua NS, VAD, AEC nếu bật)
       ├─ VAD đổi trạng thái → callback on_vad_change  (hiện chỉ đổi LED)
       └─ gom đủ 960 mẫu (60 ms) → output_callback
```

`output_callback` chính là `PushTaskToEncodeQueue(kAudioTaskTypeEncodeToSendQueue)`.

**Backpressure:** `PushTaskToEncodeQueue` **block** nếu encode queue đã có 2 task —
tức là nếu server chậm, áp lực sẽ dội ngược về AFE/mic thay vì tràn RAM.

### 5.3 `opus_codec` (prio 2, stack 25 KB PSRAM) — encode

```
OpusCodecTask()
  ├─ encode: PCM 960 mẫu → Opus packet (16 kHz, 60 ms)
  │    └─ audio_send_queue_.push_back()  (max 40)
  │    └─ callbacks_.on_send_queue_available()
  └─ decode: (xem bước 4)
```

### 5.4 `main_event_loop` (prio 3) — gửi qua mạng

```
on_send_queue_available → xEventGroupSetBits(MAIN_EVENT_SEND_AUDIO)
MainEventLoop:
  while (packet = PopPacketFromSendQueue())
      if (!protocol_->SendAudio(packet)) break;
```

- `WebsocketProtocol::SendAudio()`: binary frame, tuỳ `version`:
  - v1: Opus thô
  - v2: `BinaryProtocol2{version,type=0,reserved,timestamp,payload_size,payload}`
  - v3: `BinaryProtocol3{type=0,reserved,payload_size,payload}`
- `MqttProtocol` gửi qua topic UDP/JSON tương ứng.
- Nếu socket chết → `SendAudio` trả false → dừng vòng lặp, chờ sự kiện lỗi.

### 5.5 Tắt mic khi server bắt đầu nói

Khi nhận `{"type":"tts","state":"start"}` → `SetDeviceState(Speaking)`:
`EnableVoiceProcessing(false)` + `EnableWakeWordDetection(IsAfeWakeWord())`.
Mic dừng stream, chỉ còn AFE wake word (để có thể nói xen ngang).

---

## 6. Bước 3 — Server làm gì (ngoài thiết bị)

```
Opus 16k ─► ASR ─► (stt json) ─► LLM ─► (llm:emotion) ─► TTS ─► Opus 24k
```

Thiết bị nhận xen kẽ:
- `{"type":"stt","text":...}` → hiện câu người dùng trên LCD.
- `{"type":"llm","emotion":"happy"}` → đổi biểu cảm/emoji.
- `{"type":"tts","state":"start"}` → chuyển `Speaking`.
- `{"type":"tts","state":"sentence_start","text":...}` → hiện phụ đề từng câu.
- Opus binary → phát.
- `{"type":"tts","state":"stop"}` → kết thúc lượt.

---

## 7. Bước 4 — Nhận và phát tiếng trả lời (Speaking)

### 7.1 Vào decode queue

```cpp
protocol_->OnIncomingAudio([this](std::unique_ptr<AudioStreamPacket> packet) {
    if (device_state_ == kDeviceStateSpeaking) {     // ← cửa lọc duy nhất
        audio_service_.PushPacketToDecodeQueue(std::move(packet));
    }
});
```

- Chỉ nhận khi **đang Speaking** → tránh trộn tiếng server với mic.
- Queue đầy (40 packet ≈ 2,4 s) → packet bị **bỏ** (`wait` mặc định = `false`
  trong `AudioService::PushPacketToDecodeQueue`), không chặn luồng mạng.

### 7.2 `opus_codec` (prio 2) — decode

```
if (decode queue có packet && playback queue < 2):
    SetDecodeSampleRate(packet->sample_rate, packet->frame_duration)   // thích ứng 16k/24k
    opus_decoder_->Decode() → PCM
    if (decoder_rate != codec->output_sample_rate())
        output_resampler_.Process(...)                                  // vd 16k → 24k
    playback_queue_.push_back(task)
```

- `SetDecodeSampleRate` **tạo lại decoder** nếu server đổi sample rate/frame giữa
  chừng (ví dụ 24 kHz cho nhạc, 16 kHz cho TTS).
- Lỗi decode → log `Failed to decode audio`, bỏ packet.

### 7.3 `audio_output` (prio 4, stack 3 KB)

```
AudioOutputTask()
  ├─ chờ playback queue có dữ liệu (condition_variable)
  ├─ nếu loa đang tắt → codec_->EnableOutput(true)
  ├─ codec_->OutputData(pcm) → I2S0 DMA → ES8311 → PA (GPIO1) → loa
  └─ last_output_time_ = now   (dùng cho power-save)
```

- Chỉ **một** task ghi I2S TX → không cần lock audio phần cứng.
- `codec_->OutputData()` ghi blocking theo DMA, nên nhịp phát đúng 24 kHz.

---

## 8. Bước 5 — Kết thúc lượt

| Sự kiện | Kết quả |
|---|---|
| `tts stop` + `listening_mode_ == AutoStop` (build này) | → `Listening` (mic mở lại, chờ câu tiếp) |
| `tts stop` + `ManualStop` | → `Idle` (tắt mic, bật wake word) |
| Người dùng nhấn nút | `StopListening()` → gửi `listen/stop` → `Idle` |
| Wake word khi đang nói | `AbortSpeaking()` → gửi `abort` → nghe tiếp |
| Server đóng socket | `OnAudioChannelClosed` → bật power-save → `Idle` |
| ~60 s không có tiếng | Server tự đóng kênh |
| Timeout 120 s không nhận gì | `Protocol::IsTimeout()` → lỗi mạng → `Idle` + alert |

---

## 9. Toàn cảnh theo thời gian

```mermaid
sequenceDiagram
    autonumber
    participant U as Người dùng
    participant IN as audio_input
    participant AFE as AFE task
    participant OC as opus_codec
    participant APP as main_event_loop
    participant S as Server
    participant OUT as audio_output

    U->>IN: "hi ESP" (hoặc nhấn nút)
    Note over IN: wake word path
    IN->>AFE: PCM 16k
    AFE-->>APP: wake word detected (event)
    APP->>S: listen/detect + OpenAudioChannel
    APP->>S: listen/start (mode=auto)

    loop mỗi 60 ms
        IN->>AFE: 960 mẫu (sau NS/VAD)
        AFE->>OC: encode queue
        OC->>APP: send queue
        APP->>S: Opus packet
    end

    S-->>APP: stt + tts start
    APP->>APP: state = Speaking (mic off)
    loop mỗi packet TTS
        S-->>APP: Opus 24k
        APP->>OC: decode queue
        OC->>OUT: playback queue
        OUT->>U: tiếng nói qua loa
    end
    S-->>APP: tts stop
    APP->>APP: state = Listening / Idle
```

---

## 10. Task & queue (bảng tra)

| Task | Prio | Core | Stack | Nhiệm vụ |
|---|---|---|---|---|
| `audio_input` | 8 | 0 | 6 KB (PSRAM) | đọc I2S RX, resample, feed AFE/wake word |
| `audio_communication` | 3 | – | 3 KB | AFE fetch: NS/VAD/AEC → frame 60 ms |
| `opus_codec` | 2 | – | 25 KB (PSRAM) | encode (lên) + decode (xuống) |
| `audio_output` | 4 | – | 3 KB | ghi I2S TX |
| `main_event_loop` | 3 | – | 5 KB | gửi audio, xử lý JSON, đổi state |

| Queue | Kiểu | Giới hạn | Ý nghĩa |
|---|---|---|---|
| `audio_encode_queue_` | PCM 960 mẫu | 2 | chống dồn khi encode chậm |
| `audio_send_queue_` | Opus packet | 40 (~2,4 s) | Opus nhỏ nên giữ được buffer dài |
| `audio_decode_queue_` | Opus packet | 40 | đệm khi mạng xuống chậm |
| `audio_playback_queue_` | PCM | 2 | đệm ngay trước khi ra loa |

---

## 11. Điểm dễ gặp lỗi

| Hiện tượng | Nguyên nhân thường gặp | Xem ở |
|---|---|---|
| Có log "Server sample rate ... does not match" | server trả 16 kHz nhưng loa 24 kHz → phải resample, dễ méo tiếng | `OnAudioChannelOpened` |
| Nghe được, không có tiếng trả lời | không ở `Speaking` khi packet tới (state sai) | `OnIncomingAudio` |
| Tiếng bị ngắt quãng | send/decode queue đầy, mạng chậm | các `MAX_*_IN_QUEUE` |
| Loa rè khi vừa nói vừa nghe | AEC đang tắt → dùng `kListeningModeAutoStop` thay vì `realtime` | `SetListeningMode` |
| Wake word không ăn khi đang nói | chỉ AFE wake word được bật trong `Speaking` | `SetDeviceState` |
| Nói "Sofia" không thức | xem log `AFE in`/`AFE fetch` (mục 3): mức mic, size khung, ngưỡng | `afe_wake_word.cc` |
| Wake word chỉ thức **1 lần** rồi thôi | mic mất mẫu do `i2s_channel_read` đọc theo dung lượng scratch (mục 5.1) → `AFE in` chỉ ~84 frames/5s thay vì ~155 | `selectable_audio_codec.cc` `Read()` |
| `AFE wake state=1` + `Wake word detected: Sophia` nhưng 50-100 ms sau có `Server error: {"type":"error","message":"Error occurred while processing message"}` rồi `goodbye` → về `idle` | header 16 B của gói UDP gửi lên bị hỏng: `mbedtls_aes_crypt_ctr` dùng chính buffer header làm counter block nên nó **cộng dồn** vào header trong lúc mã hoá → server lấy header đó làm IV ⇒ giải mã ra rác, Opus/ASR lỗi. Counter phải là **bản sao riêng** (`uint8_t counter[16]`), header gửi đi phải `memcpy` trước khi mã hoá | `mqtt_protocol.cc` `SendAudio()` |
| Mic "câm" sau khi đổi trạng thái | `EnableVoiceProcessing`/`EnableWakeWordDetection` sai cặp | `audio_service.cc:520-560` |
| Radio/nhạc giật từng đợt, log `FIFO nhac day: drop 1024 byte` rồi `PCM -> WROOM xong` (task PCM tự thoát) | **3 nguyên nhân**: (1) task `heap_watch` walk heap **PSRAM 8 MB** mỗi 5 s giữ heap lock → cấp phát của player/TCP bị chặn; (2) `PushPcm` chỉ chờ tối đa **250 ms** rồi **drop**: player giải mã nhanh hơn thời gian thực (buffer HTTP 32-48 KB) nên FIFO luôn đầy → rơi hàng chục giây audio. Nay: bỏ walk PSRAM + `PushPcm` **block tới khi có chỗ** (pace thật, chặn an toàn 5 s, bỏ cuộc khi stop/voice); (3) **`vTaskDelay(0)`**: `CONFIG_FREERTOS_HZ=100` nên `pdMS_TO_TICKS(1..9) = 0` → mọi vòng chờ ngắn (`PushPcm`, vòng "chưa có frame" của task stream, `pdMS_TO_TICKS(2)` khi gửi wake word) thành busy-loop 100% CPU ⇒ task stream prio 10 + task phát prio 6 chiếm trọn core 1. Nay dùng `kShortSleepTicks = 1` (10 ms) cho mọi chỗ chờ ngắn | `web_console.cc`, `s3_pcm_streamer.cc` `PushPcm`/`RunPcmStream`, `application.cc` |
| **Không gọi được AI ("Sofia") khi đang phát tin tức/nhạc** + log `W AFE: Ringbuffer of AFE(FEED) is full` ~30 dòng/s, `AFE fetch: 4 frames/8500ms ringfree=0.2` | task wake word (prio 3) và task SE nội bộ của AFE (prio 1) bị **đói CPU**: trong lúc phát, `stream_play` (prio 6) và `s3_mic_stream` (prio 10) quay 100% core 1 vì `vTaskDelay(0)` ở trên ⇒ AFE không kịp `fetch` ⇒ ring 32 ms tràn, wakenet không thấy audio. Sửa `vTaskDelay(0)` là hết; log `AFE fetch` phải trở lại ~30 frames/s, `AFE in` ~31 feeds/s | `s3_pcm_streamer.cc`, `application.cc` |
| `task_wdt: IDLE1 (CPU 1) ... CPU 1: stream_play` lặp mỗi 5 s | cùng gốc `vTaskDelay(0)`: task stream (prio 10) không nhường CPU nên IDLE1 không chạy. Backtrace trỏ vào `PushPcm`/`vTaskDelay` là dấu hiệu của `vTaskDelay(0)`; kiểm tra `CONFIG_FREERTOS_HZ` trước khi dùng `pdMS_TO_TICKS` cho khoảng < 10 ms | `s3_pcm_streamer.cc` |
| Panic `Guru Meditation ... (Cache error) MMU entry fault`, backtrace `tlsf_walk_pool`/`multi_heap_check` | chính là lần walk heap PSRAM ở trên gặp block metadata hỏng (hoặc địa chỉ rác) → panic trong lúc kiểm tra chứ không phải lúc ghi. Bỏ walk PSRAM là hết panic do watchdog | `web_console.cc` |
| `W S3PcmStream: Encoder state o PSRAM`, `free sram` tụt 18-23 KB khi phát radio | `AudioStreamPlayer::OutputPcmFrame`/`OutputPcmDirect` cấp 2-3 `std::vector` **mỗi frame ~21 ms** rồi free ngay (~300 KB/s churn) → phân mảnh DRAM. Nay dùng `mono_scratch_`/`amp_scratch_`/`out_scratch_` và `AudioCodec::OutputData(const int16_t*, int)` (không qua vector). Từ 12/2026 đường nhạc/radio **cố ý** đặt encoder state ở PSRAM (`Encoder state o PSRAM (… B) - uu tien internal RAM`, mức `I`, không phải cảnh báo): state ~44 KB không thể nằm chung internal với decoder ~18 KB | `audio_stream_player.cc/.h`, `audio_codec.h`, `s3_pcm_streamer.cc` |
| **Mọi kênh stream (VOV1/VOV2/Hà Nội/tin nhanh…) đều KHÔNG có tiếng**, log `S3PcmStream: Khong du RAM cho buffer Opus PCM` (ngay sau `Stack task stream: 32768 byte o PSRAM 32KB`) + `FIFO nhac day: drop 1254 byte (lan …)` lặp mãi, `free sram` ~26 KB và `minimal sram` **159 B** | `RunPcmStream()` cấp `OpusEncoder` (state **~44 KB**) từ **internal RAM trước**; internal lúc đó chỉ còn ~44 KB (decoder AAC/MP3 đã giữ ~18 KB) nên encoder chiếm gần hết (free → 159 B) và 2 buffer nhỏ ngay sau đó (`frame` 960 B, `out` 512 B, chỉ cấp internal) **fail** → task stream `return` ngay frame đầu. `PushPcm` vẫn đẩy vào FIFO 24 KB (không ai hút) nên `drop` lặp vô hạn = im tiếng hoàn toàn. Nay: encoder của đường nhạc/radio **ưu tiên PSRAM** (`CreateEncoder(..., prefer_psram=true)`, log `Encoder state o PSRAM (… B) - uu tien internal RAM`), `frame`/`out` internal → **fallback PSRAM**, và log lỗi kèm `int/psram free+largest` khi vẫn fail | `s3_pcm_streamer.cc` `CreateEncoder`/`RunPcmStream` |
| Trễ ~2 s | send queue đã đầy 40 packet (mất/buffer) | `MAX_SEND_PACKETS_IN_QUEUE` |

---

## 12. Muốn thay đổi gì thì sửa ở đâu

| Muốn | Sửa |
|---|---|
| Đổi frame 60 ms → 20 ms (độ trễ thấp hơn) | `OPUS_FRAME_DURATION_MS` (phải khớp server) |
| Bật AEC trên thiết bị | `CONFIG_USE_DEVICE_AEC=y` + codec phải có kênh reference (board này **không có**) |
| Bật VAD phía server | `CONFIG_USE_SERVER_AEC=y`, timestamp sẽ được đính vào packet v2 |
| Nghe/xuống 16 kHz | đổi `AUDIO_INPUT/OUTPUT_SAMPLE_RATE` = 16000 (bớt resample) |
| Tăng khả năng bắt âm xa (mic INMP441) | `input_gain_` trong `SelectableAudioCodec` (dB, mặc định **15**) và ngưỡng noise gate `kNgOpen`/`kNgClose`/`kNgFloor` cùng file; có soft limiter chống méo khi gần mic |
| Loa Bluetooth (WROOM) to hơn | `A2DP_OUTPUT_BOOST_PCT` trong `bt_a2dp.c` (mặc định **200** = +6 dB, kèm peak limiter) và `VOLUME_DEFAULT_PCT` = **100** |
| Loa I2S nội bộ (MAX98357) to hơn | `output_volume_` (0-100) hoặc MCP `self.audio_speaker.set_volume` |
| Tăng buffer chống mạng chậm | `MAX_SEND_PACKETS_IN_QUEUE`, `MAX_DECODE_PACKETS_IN_QUEUE` |
| Đổi độ nhạy VAD | `AfeAudioProcessor::Initialize()`: `vad_mode`, `vad_min_noise_ms` |
| Tắt NS cho nhẹ CPU | `afe_config->ns_init = false` |
