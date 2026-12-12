# Giao thức & API

Tài liệu mô tả các "hợp đồng" giao tiếp của firmware: với AI server, với WROOM,
với web UI, và các khoá cấu hình lưu trong NVS. Khi sửa một phía, phải cập nhật
phía còn lại và tài liệu này.

---

## 1. Tổng quan các kênh

| Kênh | Giao thức | Cổng | Dùng cho |
|---|---|---|---|
| AI server — WebSocket | WSS/WS + JSON + binary Opus | theo OTA | hội thoại, TTS, MCP |
| AI server — MQTT | MQTT + UDP AES-CTR | 8883 / UDP | hội thoại khi chọn MQTT |
| OTA | HTTPS/HTTP POST JSON | 443/80 | cấu hình server, firmware, activation |
| S3 ↔ WROOM | SPI full-duplex (Opus + lệnh/status/heartbeat) | không cổng mạng | lệnh, status, Opus |
| Web UI | HTTP REST + SSE | 80 | cấu hình, chat, điều khiển |
| mDNS/DNS nội bộ | mDNS + DNS | 5353 / 53 | `ai_bot.local` |

---

## 2. Giao thức AI server

### 2.1 Chọn transport

`Application::StartAiServer()`:

```text
OTA response có "mqtt"      → MqttProtocol
OTA response có "websocket" → WebsocketProtocol
không có cả hai             → MqttProtocol (mặc định)
```

Transport được lưu vào NVS namespace `mqtt` hoặc `websocket`.

### 2.2 WebSocket

**Kết nối**

- URL: NVS `websocket/url` (ví dụ `wss://api.tenclass.net/xiaozhi/v1/`).
- Header:
  - `Protocol-Version: <2|3>` (NVS `websocket/version`, mặc định trong code)
  - `Device-Id: <MAC>`
  - `Client-Id: <UUID>`
  - `Accept-Language: vi-VN`
  - `Authorization: Bearer <token>` nếu có `websocket/token`.

**Hello client → server**

```json
{
  "type": "hello",
  "version": 3,
  "transport": "websocket",
  "features": { "mcp": true, "aec": true },
  "audio_params": {
    "format": "opus",
    "sample_rate": 16000,
    "channels": 1,
    "frame_duration": 60
  }
}
```

**Hello server → client** (timeout 10 s)

```json
{
  "type": "hello",
  "transport": "websocket",
  "session_id": "...",
  "audio_params": { "sample_rate": 24000, "frame_duration": 60 }
}
```

**Khung nhị phân Opus** (`SendAudio` / `OnData`):

| Version | Layout |
|---|---|
| 2 | `version u16 BE`, `type u16 BE` (0=Opus), `reserved u32`, `timestamp u32 BE`, `payload_size u32 BE`, payload |
| 3 | `type u8`, `reserved u8`, `payload_size u16 BE`, payload |
| khác | payload Opus trần |

### 2.3 MQTT

**Cấu hình** (NVS namespace `mqtt`, do OTA ghi):

| Key | Ý nghĩa |
|---|---|
| `endpoint` | `host:port` (mặc định port 8883) |
| `client_id`, `username`, `password` | xác thực broker |
| `publish_topic` | topic gửi JSON lên server |
| `keepalive` | giây (mặc định 240) |

- Reconnect sau **60 s** (`MQTT_RECONNECT_INTERVAL_MS`).
- Nhận `hello`, `goodbye`, và các message JSON khác trên topic subscribe.

**Hello client → server**

```json
{
  "type": "hello",
  "version": 3,
  "transport": "udp",
  "features": { "mcp": true },
  "audio_params": { "format": "opus", "sample_rate": 16000,
                    "channels": 1, "frame_duration": 60 }
}
```

**Hello server → client** phải có object `udp`:

```json
{
  "session_id": "...",
  "transport": "udp",
  "audio_params": { "sample_rate": 24000, "frame_duration": 60 },
  "udp": { "server": "1.2.3.4", "port": 12345,
           "key": "<hex 16B>", "nonce": "<hex 16B>" }
}
```

**Gói UDP audio** (mã hoá AES-128-CTR):

```text
| type u8 = 0x01 | flags u8 | payload_len u16 | ssrc u32 | timestamp u32 | seq u32 |
| ciphertext (Opus) |
```

- 16 byte đầu là **nonce/counter**; `key` là khoá AES-128.
- Firmware kiểm tra `type == 0x01`, cảnh báo nếu `seq` lệch nhưng vẫn giải mã.

### 2.4 JSON điều khiển (hai chiều)

**Client → server** (`protocol.cc`):

| JSON | Khi nào |
|---|---|
| `{"type":"listen","state":"start","mode":"auto\|manual\|realtime"}` | bắt đầu nghe |
| `{"type":"listen","state":"stop"}` | dừng nghe |
| `{"type":"listen","state":"detect","text":"Sofia"}` | wake word |
| `{"type":"listen","state":"detect","mode":"manual","text":"..."}` | chat text |
| `{"type":"abort"}` (+ `reason:"wake_word_detected"`) | ngắt TTS |
| `{"type":"mcp","payload":{...}}` | trả kết quả tool |
| `{"type":"goodbye"}` | đóng phiên (MQTT) |

**Server → client** (`OnIncomingJson` trong `application.cc`):

| `type` | Xử lý |
|---|---|
| `tts` + `state:start/stop/sentence_start` | chuyển Speaking/Listening, hiện text |
| `stt` + `text` | hiện câu người dùng |
| `llm` + `emotion` | đổi biểu cảm (no-op khi headless) |
| `mcp` + `payload` | chạy JSON-RPC tool |
| `system` + `command:reboot` | reboot |
| `alert` + `status/message/emotion` | hiện cảnh báo |
| `custom` + `payload` | chỉ khi `CONFIG_RECEIVE_CUSTOM_MESSAGE` |
| `error` | log nguyên JSON + web console |

---

## 3. OTA (HTTP)

### 3.1 Request

`POST <ota_url>` (mặc định `https://api.tenclass.net/xiaozhi/ota/`) với:

| Header | Giá trị |
|---|---|
| `Activation-Version` | `2` nếu có serial, ngược lại `1` |
| `Device-Id` | MAC WiFi STA |
| `Client-Id` | UUID board |
| `Serial-Number` | nếu có |
| `User-Agent` | `BOARD_NAME/version` |
| `Accept-Language` | `vi-VN` |
| `Content-Type` | `application/json` |

Body = `Board::GetSystemInfoJson()`: version, flash size, heap, MAC, UUID,
chip info, app info, partition table, display, board (type/name/ssid/rssi/ip).

### 3.2 Response

```json
{
  "activation": { "code": "...", "message": "...", "challenge": "...",
                  "timeout_ms": 30000 },
  "mqtt":      { "endpoint": "...", "client_id": "...", "username": "...",
                 "password": "...", "publish_topic": "..." },
  "websocket": { "url": "wss://...", "token": "..." },
  "server_time": { "timestamp": 1763450769828, "timezone_offset": 420 },
  "firmware": { "version": "2.0.5.06", "url": "https://...", "force": 0 }
}
```

- `mqtt` / `websocket` được ghi nguyên vào NVS cùng tên key.
- `server_time` đặt đồng hồ hệ thống (đã cộng timezone).
- `firmware.url` khác rỗng + version mới hơn → `StartUpgrade()` ghi OTA slot.
- **Lưu ý:** khi `url == CONFIG_OTA_URL` (dùng đúng OTA cloud mặc định),
  firmware **bỏ qua** nhánh `firmware` — chỉ áp dụng `mqtt`/`websocket`/
  `activation`/`server_time`. Muốn kiểm tra firmware từ server riêng, đổi
  `wifi/ota_url` sang URL khác.

### 3.3 Route OTA nội bộ

`OtaServer::Attach(httpd)` đăng ký trên cùng httpd `:80`:

| Route | Chức năng |
|---|---|
| `GET /ota` | trang upload firmware |
| `POST /ota` | nhận file `.bin`, ghi OTA |
| `GET /assets` | trang upload assets |
| `POST /assets` | ghi assets partition |

---

## 4. Wire protocol S3 ↔ WROOM (v5: SPI full-duplex)

**Canonical:** `src/link/bt_link_protocol.h`. Bản copy bên firmware WROOM
(`src/bt/bt_link_protocol.h`) phải giống hệt; **hai board phải nạp cùng
version**. WROOM không còn dùng Wi-Fi.

### 4.1 Chân & tốc độ

| Thông số | Giá trị |
|---|---|
| SPI | S3 master `SPI2_HOST` ↔ WROOM slave `SPI2_HOST`, mode 1, 5 MHz (~0,84 ms cho 1 transaction 524 B) |
| SPI SCK / MOSI / MISO / CS | S3: 15 / 16 / 17 / 18 — WROOM: 34 / 35 / 32 / 33 |
| SPI READY | WROOM output GPIO25 → S3 input GPIO8 (flow-control) |
| SoftAP S3 (chỉ cho web UI điện thoại) | SSID `AI_BOT`, pass `123456789`, IP `192.168.4.1`, kênh 1, tối đa 4 client |

**Không còn UART link giữa hai board.** Mọi thứ đi trên một bus SPI:
mỗi transaction trao đổi **một frame 524 byte MOSI (S3→WROOM) và một frame
524 byte MISO (WROOM→S3) cùng lúc**. UART1 GPIO16/17 trên WROOM là console
local (115200), không phải link.

WROOM chuẩn bị sẵn frame MISO (STATUS trong hàng đợi, hoặc HEARTBEAT nếu
hàng đợi rỗng) rồi arm DMA full-duplex (`spi_slave_transmit`); `post_setup_cb`
kéo READY cao, `post_trans_cb` kéo thấp khi xong. S3 chờ READY (GPIO ngắt cạnh
lên + kiểm tra mức) trước mỗi lần truyền, rồi đọc luôn frame MISO trả về.

### 4.2 Khung chung

```c
#define BT_LINK_MAGIC   0xB7
#define BT_LINK_VERSION 5
#define BT_LINK_TEXT_LEN       192
#define BT_LINK_PCM_CHUNK_LEN  512
#define BT_LINK_HEADER_LEN     6
#define BT_LINK_CRC_LEN        2
#define BT_LINK_DATA_MAX_LEN   516
#define BT_LINK_FRAME_LEN      524   // 6 + 516 + 2, chia hết 4

// [magic u8][version u8][type u8][seq u8][length u16 LE][data...][crc16 u16 LE]
```

- `crc16` = CRC-16/CCITT-FALSE (poly `0x1021`, init `0xFFFF`) trên
  `6 + length` byte đầu.
- Cả hai chiều SPI luôn truyền đủ **524 byte** mỗi frame (zero-pad sau CRC).
- `seq` = 0 broadcast, khác 0 là id lệnh/phản hồi.

### 4.3 Message types

| Giá trị | Tên | Đường | Ý nghĩa / payload |
|---|---|---|---|
| 1 | `COMMAND` | MOSI S3→WROOM | lệnh text NUL-terminated (≤192 B) |
| 2 | `STATUS` | MISO WROOM→S3 | `[code u8][text NUL]` |
| 6 | `PCM_STOP` | MOSI S3→WROOM | rỗng — dừng khẩn cấp mọi stream |
| 10 | `OPUS_START` | MOSI S3→WROOM | `[channels u8][sample_rate u16 LE]` (3 B) |
| 11 | `OPUS_DATA` | MOSI S3→WROOM | `[seq u16 LE][Opus frame ≤512]` (≤514 B) |
| 12 | `OPUS_END` | MOSI S3→WROOM | rỗng — hết stream, WROOM phát nốt rồi treo A2DP ~10 s |
| 13 | `HEARTBEAT` | hai chiều | rỗng — keepalive / idle filler |

Khi S3 không có frame điều khiển/audio nào cần gửi, task `bt_bus` gửi
`HEARTBEAT` khoảng 20 ms/lần để poll MISO lấy STATUS (độ trễ điều khiển
≤ ~20 ms). Khi audio chạy, chính các transaction `OPUS_DATA` đã poll STATUS
và duy trì liveness nên không cần HEARTBEAT riêng. WROOM luôn trả MISO hợp lệ:
STATUS nếu có trong hàng đợi, ngược lại `HEARTBEAT`.

### 4.4 Status codes (`STATUS` payload: `[code u8][text NUL]`)

| Code | Tên | Ý nghĩa |
|---|---|---|
| 0 | `INFO` | text tự do (`"link:hb"` là heartbeat WROOM→S3, không đẩy web console) |
| 1 | `LINK_CONNECTED` | WROOM vừa khởi tạo phiên link SPI |
| 2 | `LINK_BUSY` | đã nhận lệnh, đang xử lý (ACK sớm) |
| 3 | `LINK_IDLE` | xử lý xong |
| 4 | `OPUS_STATS` | thống kê Opus/A2DP định kỳ (10 s) |
| 5 | `OPUS_A2DP_READY` | A2DP thực sự streaming, S3 được bơm data |
| 6 | `OPUS_START_FAILED` | lỗi cấp phát decoder/ring |
| 7/8 | `A2DP_CONNECTED` / `DISCONNECTED` | kết nối loa Bluetooth |
| 9 | `A2DP_STREAMING` | A2DP vào trạng thái stream |
| 10/11 | `STREAM_PAUSE` / `STREAM_RESUME` | người dùng pause/resume trên WROOM |
| 12 | `COMMAND_DONE` | trả lời cuối cho lệnh (echo seq) |

### 4.5 Liveness & phát hiện mất link

- Mọi frame MISO hợp lệ (STATUS hoặc HEARTBEAT) cập nhật mốc sống của WROOM
  trên S3; mọi frame MOSI hợp lệ (COMMAND/HEARTBEAT/OPUS_*) cập nhật mốc sống
  của S3 trên WROOM.
- S3 poll MISO bằng `HEARTBEAT` mỗi ~20 ms khi bus rảnh; WROOM vẫn gửi
  `STATUS_INFO "link:hb"` mỗi 5 s để console biết link còn sống.
- S3 coi WROOM mất sau **20 s** không có frame hợp lệ; WROOM tự dừng stream
  nếu không nhận frame MOSI trong 20 s. Watchdog WROOM restart nếu link chết
  quá 90 s.
- S3 tăng `ConnectionEpoch` khi WROOM sống lại để codec gửi lại `OPUS_START`.
- `OPUS_DATA` có seq 16-bit: WROOM chèn **PLC** cho gap 1..5 frame, gap lớn
  hơn thì resync. S3 đếm frame không gửi được vào `PcmUdpDropCount` (giữ tên
  cũ; timeout mutex/READY hoặc lỗi SPI thì drop frame, không hủy stream).
- WROOM có hàng đợi STATUS riêng cho MISO; task SPI không block chờ hàng đợi
  rỗng mà thay slot cũ nhất khi đầy để không tự treo consumer của chính nó.

### 4.6 Lệnh text S3 → WROOM

Lệnh là chuỗi ASCII, gửi qua `COMMAND` trên MOSI SPI:

| Lệnh | Chức năng |
|---|---|
| `scan` | quét thiết bị Bluetooth (~13 s) |
| `connect <name\|index>` | kết nối A2DP |
| `disconnect` | ngắt A2DP |
| `stop` / `off` | dừng phát |
| `cm01`, `cm02`, `cm03` | lệnh điều khiển/kiểm tra của WROOM |
| `test-mp3` | test phát MP3 qua WROOM |
| số | **không cho phép** (chỉ lệnh chữ) |

---

## 5. Web REST API

Base: `http://192.168.4.1` hoặc `http://ai_bot.local`. Mọi response JSON đều
có `"ok": true|false`; lỗi có `"error": "..."`.

| Method | Route | Body / Query | Chức năng |
|---|---|---|---|
| GET | `/` | — | web UI |
| GET | `/api/state` | — | snapshot trạng thái + chat |
| GET | `/api/events` | — | **SSE** realtime |
| POST | `/api/chat` | `{text}` | gửi câu hỏi dạng text |
| POST | `/api/mic` | `{enabled:bool}` | bật/tắt mic |
| POST | `/api/mic/test` | `{enabled:bool}` | test mic (chỉ khi idle) |
| GET | `/api/mic/signal` | — | 128 mẫu waveform |
| POST | `/api/wifi/scan` | — | quét AP |
| POST | `/api/wifi` | `{ssid,password}` | lưu WiFi + reboot |
| POST | `/api/wifi/try` | `{ssid,password?,save?,use_saved?}` | thử kết nối |
| POST | `/api/wifi/disconnect` | — | ngắt STA (không auto reconnect) |
| POST | `/api/wifi/remove` | `{ssid}` | xoá 1 SSID đã lưu |
| POST | `/api/wifi/clear` | — | xoá tất cả + reboot |
| POST | `/api/server` | `{ota_url?,music_url?}` | đổi server + reboot |
| POST | `/api/ble/connect` | `{name,arg?}` | kết nối loa Bluetooth |
| POST | `/api/ble/scan` | — | quét Bluetooth |
| POST | `/api/ble/list` | — | danh sách thiết bị đã lưu |
| POST | `/api/ble/disconnect` | — | ngắt A2DP |
| POST | `/api/ble/remove` | `{name}` | xoá thiết bị |
| POST | `/api/ble/clear` | — | xoá tất cả |
| POST | `/api/audio` | `{input?,output?}` | đổi đường audio |
| POST | `/api/wroom` | `{cmd}` | gửi lệnh text tới WROOM |
| POST | `/api/reboot` | — | reboot |
| GET/POST | `/ota`, `/assets` | — | OTA firmware/assets |

Giá trị audio hợp lệ:

- `input`: `mic` / `inmp441` / `uart` / `es8311` (alias cũ).
- `output`: `wroom` / `bluetooth` / `bt` / `spk` / `max98357` / `uart` / `es8311`.

> `GuardApOnly()` hiện trả `ESP_OK` cho mọi request (không chặn theo AP), nên
> web dùng được từ cả AP lẫn STA/mDNS. Không có authentication.

### 5.1 SSE `/api/events`

- Server đẩy các sự kiện: trạng thái máy, chat mới, log, tiến trình.
- UI dùng `EventSource`; nếu bị chặn thì fallback poll `/api/state` mỗi 10 s.

---

## 6. MCP tools

JSON-RPC qua `{"type":"mcp","payload":...}`. Tool do `McpServer` và các module
đăng ký:

| Tool | Tham số | Chức năng |
|---|---|---|
| `self.get_device_status` | — | trạng thái máy, pin, mạng, audio, media |
| `self.audio_speaker.set_volume` | `volume` | đặt âm lượng |
| `self.music.play_song` | `song`, `artist?` | phát nhạc online |
| `self.music.set_display_mode` | `mode` | đổi chế độ hiển thị (no-op headless) |
| `self.radio.play_station` | `station` | phát đài |
| `self.radio.get_stations` | — | danh sách đài |

Có thể thêm tool trong `Board::InitializeTools()` (board-specific) hoặc
`McpFeatureTools::Register*` (media).

---

## 7. Khoá cấu hình NVS

| Namespace | Key | Kiểu | Ý nghĩa |
|---|---|---|---|
| `board` | `uuid` | string | UUID v4 sinh lần đầu |
| `audio` | `input_type` | int | `AudioInputType` |
| `audio` | `output_type` | int | `AudioOutputType` |
| `audio` | `output_volume` | int | âm lượng 0–100 |
| `mic` | `enabled` | bool | bật mic/wake word |
| `media` | `enabled` | bool | legacy, đọc nếu `mic/enabled` chưa có |
| `wifi` | `ota_url` | string | override OTA URL |
| `wifi` | `music_url` | string | server nhạc riêng |
| `mqtt` | `endpoint`, `client_id`, `username`, `password`, `publish_topic`, `keepalive` | — | do OTA ghi |
| `websocket` | `url`, `token`, `version` | — | do OTA ghi |
| `assets` | `download_url` | string | URL assets mới |
| `display` | `brightness`, `theme` | — | legacy (headless) |

WiFi đã lưu nằm trong `SsidManager` (NVS), không phải key đơn.

---

## 8. Quy tắc tương thích

1. **Đổi `bt_link_protocol.h` → nạp lại cả S3 và WROOM.** Version byte khác
   sẽ bị từ chối, không parse nhầm.
2. **Đổi layout UDP của MQTT** → cập nhật cả server; nonce 16 byte và
   `payload_len`/`timestamp`/`seq` nằm trong counter.
3. **Đổi schema OTA** → cập nhật server; firmware chỉ đọc các key đã liệt kê.
4. **Đổi REST** → cập nhật `src/web/index.html` (UI một file).
5. **Đổi MCP tool name** → cập nhật prompt/server; LLM gọi theo tên.
