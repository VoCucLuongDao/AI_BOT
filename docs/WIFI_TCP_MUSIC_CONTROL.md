# Điều khiển loa Bluetooth qua Wi-Fi/TCP

ESP32-S3 (AI_BOT) vừa kết nối Wi-Fi router ở chế độ STA để dùng AI server, vừa
mở SoftAP `AI_BOT` để ESP32-WROOM kết nối. Lệnh điều khiển loa và trạng thái
được trao đổi qua TCP; firmware không dùng ESP-NOW.

## Mạng giữa hai board

| Thiết lập | Giá trị |
|---|---|
| SoftAP trên S3 | SSID `AI_BOT` |
| Mật khẩu | `123456789` |
| Địa chỉ S3 trên AP | `192.168.4.1` |
| TCP port | `3333` (lệnh, trạng thái, heartbeat, `OPUS_START`/`OPUS_END`) |
| UDP port | `3334` (chỉ `OPUS_DATA` — datagram `[seq u16 LE][frame Opus]`, đích = IP peer TCP của WROOM) |
| WROOM | Tự kết nối AP S3 bằng DHCP, mở TCP tới `192.168.4.1:3333` và bind UDP `:3334` |

**Mọi hằng số giao thức nằm ở một file duy nhất**: `shared/bt_link_protocol.h`
(magic `0xB7`, `BT_LINK_PROTOCOL_VERSION = 3`, độ dài text/chunk, port, AP
SSID/password/IP, kênh, số client, mã lệnh, mã trạng thái, layout
`bt_link_packet_t`, prefix UDP). `scripts/sync_protocol.py` sinh ra hai bản
giống hệt nhau:

```powershell
python scripts/sync_protocol.py          # sinh/cap nhat ca hai ban
python scripts/sync_protocol.py --check  # chi kiem tra da dong bo chua
```

- `src/link/bt_link_protocol.h` (S3, do script sinh — **không sửa tay**)
- `../AI_BOT_speaker_transfer/src/bt/bt_link_protocol.h` (WROOM, do script sinh)

`src/link/bt_link.h` và `src/bt/bt_link.h` chỉ `#include` file sinh ra đó.
Không còn hằng số nào bị khai báo trùng ở `config.h` hay hai `bt_link.h`.

SoftAP do **`WifiStation` sở hữu** (`WifiStation::StartSoftAp(ssid, password,
channel, max_connection)` + `IsSoftApStarted()` trong
`components/esp-wifi-connect/`): nó tạo netif AP, OR thêm `WIFI_MODE_AP`, tắt
PMF. `BtLink::StartAccessPoint()` chỉ gọi lại hàm này — chỉ **một** nơi gọi
`esp_wifi_set_mode()`/`esp_wifi_set_config()`, tránh hai module giành driver.
S3 dùng WPA2-PSK. AP chia sẻ radio với STA nên chạy cùng kênh Wi-Fi router;
WROOM tự theo kênh AP, không cần cấu hình kênh thủ công.

S3 khởi động AP khi driver Wi-Fi STA được bật. Việc mất kết nối router không
tắt AP nội bộ. Nếu router đổi kênh, WROOM sẽ tự nối lại TCP sau khi Wi-Fi AP
đổi kênh. Khi mất link, kiểm tra log Wi-Fi trên cả hai board và đợi reconnect.

> **Nạp cả hai board cùng lúc.** Protocol v3 đổi wire format (thêm byte mã
> trạng thái, thêm `seq` vào datagram UDP), nên S3 v3 + WROOM v2 (hoặc ngược
> lại) sẽ **không parse được** — link im lặng hoặc báo lỗi lung tung. Script
> sinh header ghi `BT_LINK_PROTOCOL_VERSION`; cả hai firmware kiểm tra magic +
> version khi nhận khung TCP và từ chối log rõ ràng nếu lệch.

## Luồng lệnh

```text
Web/API S3 -> BtLink -> TCP :3333 -> WROOM -> Bluetooth A2DP (lenh/control)
S3 encode Opus -> UDP :3334 (OPUS_DATA) -> WROOM -> Bluetooth A2DP (audio realtime)
WROOM (console rieng) --------> WROOM -> Bluetooth A2DP
WROOM console <- TCP status <- WROOM (hien tren web, role "wroom")
```

- Hai firmware dùng chung header sinh tự động `bt_link_protocol.h` (xem trên):
  S3 là TCP server `:3333` trên SoftAP `AI_BOT`, WROOM là client. Lệnh/trạng
  thái và `OPUS_START`/`OPUS_END` đi TCP có khung `bt_link_packet_t`;
  `OPUS_DATA` đi UDP dạng `[seq u16 LE][frame Opus]` ngay khi S3 đã biết IP
  của WROOM (học từ TCP peer). Nếu chưa có UDP, S3 tự fallback gửi
  `OPUS_DATA` trong khung TCP (đường TCP reset lại baseline `seq`).
- Lệnh/trạng thái dùng `seq`: **0 = broadcast nền** (heartbeat, `opus:`,
  `a2dp:`, `link:connected`), **khác 0 = phản hồi cho đúng lệnh**. S3 chỉ
  đánh dấu "đã trả lời" khi `seq` trùng lệnh đang chờ, nên status định kỳ
  không còn tắt retry / báo nhầm "đã có phản hồi".
- **STATUS payload = `[code u8][text NUL]`** (`bt_link_status_code_t` 0..12:
  `LINK_CONNECTED`, `LINK_BUSY`, `LINK_IDLE`, `OPUS_STARTED`,
  `OPUS_STOPPED`, `A2DP_CONNECTED`, `A2DP_DISCONNECTED`, `STREAM_PAUSED`,
  `STREAM_RESUMED`, `STATS`, `ERROR`, ...). S3 `HandleStatus()` **switch trên
  code** (logic điều khiển), còn `text` chỉ để hiển thị trên web console.
  Nhờ vậy đổi câu chữ tiếng Việt/ngôn ngữ khác không làm hỏng state machine
  như khi phải so prefix chuỗi.
- TCP cho phép tối đa 60 giây không có heartbeat khi WROOM báo `LINK_BUSY`,
  vì lệnh kết nối A2DP có thể thử lại nhiều lần; khi không bận, timeout là
  15 giây.
- UDP `seq` tăng dần mỗi frame. WROOM so với frame trước: thiếu → tăng
  `s_opus_lost`, chèn tối đa `BT_LINK_UDP_MAX_PLC` (5) frame PLC
  (`opus_decode(NULL, 0)`) để không bị "giật"; đến trễ/trùng → tăng
  `s_opus_reorder`. Dòng `stats` in `%lu mat/%lu plc` để chẩn đoán Wi-Fi.
- Nguồn Opus: (a) voice AI được **forward nguyên gói** từ server
  (`SelectableAudioCodec::ForwardCompressedPacket`), (b) mic INMP441 và
  (c) nhạc/radio/local PCM được **encode 24 kHz mono** trong
  `S3PcmStreamer` (`PushPcm` từ `AudioCodec::Write`). Cả hai dùng chung
  decoder/ring bên WROOM; khi voice AI bắt đầu, sink PCM tự nhường
  stream và gửi lại `OPUS_START` sau khi TTS kết thúc.
- Web S3 (`POST /api/wroom`) gửi lệnh tới WROOM; nút menu trên UI tương ứng `cm00`..`cm04`.
- Lệnh `AI: <câu hỏi>` vẫn chỉ đi vào AI; các lệnh loa Bluetooth không đi vào
  luồng AI.
- WROOM ở chế độ production (`DEBUG_MODE=0`) phát Opus stream từ S3 như
  thường. Nút **Test device** trên web phát file `data/sample.mp3` từ SPIFFS
  của WROOM một lần qua loa A2DP đã kết nối; trong lúc test, firmware đóng
  *cổng đọc nguồn* của A2DP data callback (`bt_a2dp_set_source_gate(false)`)
  để thay nguồn mà **không** suspend AVDTP (EW90 ngắt kết nối khi nhận SUSPEND),
  rồi khôi phục bộ đệm sau khi phát xong. Nạp file bằng
  `tools\upload_fs.ps1` trong project WROOM trước lần test đầu tiên.
  Volume là software gain trong `a2d_data_cb` (loa này bỏ qua mọi cơ chế AVRCP
  volume).

## Nhạc đang phát khi bắt đầu lượt thoại

`Application::SetDeviceState()` rời `idle` (wake word / text query) sẽ gọi
`PauseMusicForVoice()` + `StopOtherMedia(kMusic)`, và `ResumeMusicAfterVoice()`
khi quay lại `idle`:

| Nguồn | Hành vi | Lý do |
|---|---|---|
| Nhạc (file/URL hữu hạn) | **Pause** rồi resume đúng chỗ | `AudioStreamPlayer::PauseStream()` chỉ chặn task phát; nguồn vẫn buffer nên resume không mất dữ liệu |
| Radio / stream live | **Stop** | Resume một stream live sau hàng chục giây sẽ phát audio cũ (trễ) |

`ResumeMusicAfterVoice()` gọi `ResumeStream()` (tự kiểm tra `is_playing_`), nên
nếu user đã stop hoặc bài đã hết trong lúc nói chuyện thì không bị bật lại nhầm.

## Menu console trên WROOM (`cm00`..`cm04`) — gui tu web S3

| Mã | Tác dụng |
|---|---|
| `cm00` | In menu + danh sách lệnh |
| `cm01` | Quét Bluetooth: xoá danh sách cũ → quét (~13–40 s) → lưu NVS |
| `cm02 1\|2` | `1` = dừng Opus stream (giữ kết nối A2DP), `2` = dừng stream + ngắt A2DP |
| `cm03` | Trạng thái: A2DP, Opus stream, Wi-Fi/TCP, heap |
| `cm04 [0-100]` | Âm lượng (software gain trên WROOM, lưu NVS) |

## Lệnh chữ forward sang WROOM

| Lệnh | Tác dụng |
|---|---|
| `status` | Trạng thái hệ thống trên WROOM (gồm Wi-Fi/TCP/BT) |
| `devices`, `list` | Danh sách thiết bị BT đã lưu trên WROOM |
| `connect <n\|tên>` | Kết nối A2DP tới thiết bị BT |
| `scan` | Quét BT (tương đương `cm01` trong submenu setting) |
| `stop` | Dừng phát / ngắt kết nối trên WROOM |
| `disconnect` | Ngắt kết nối BT |
| `volume`/`vol` | Đặt âm lượng (software gain trên WROOM) |
| `ping` | Kiểm tra TCP bằng lệnh `ping` trên WROOM |

Menu hiển thị lựa chọn dạng `0) [cm00]`, nhưng phải gửi mã `cmNN`, không gửi
số menu độc lập. `cm05` trở lên không hợp lệ trên WROOM (âm lượng là `cm04`).

## Kiểm tra kết nối

1. Nạp firmware mới cho cả S3 và WROOM.
2. Khởi động S3; kiểm tra log có `SoftAP AI_BOT san sang` và `TCP server san
   sang tai 192.168.4.1:3333`.
3. Khởi động WROOM; UART WROOM cần báo đã kết nối Wi-Fi AP và TCP link tới S3.
4. UART S3 sẽ in trạng thái `[WROOM] ket noi TCP qua Wi-Fi AP AI_BOT`, sau đó
   tự gửi `cm00` (in menu S3).
5. Gửi `cm03` để xem trạng thái; `cm01` để quét Bluetooth; `cm02 1` để dừng
   stream. Mic test/voice/nhạc dùng chung đường Opus sang WROOM, không cần
   lệnh riêng.

Nếu không kết nối được:

- Chạy `python scripts/sync_protocol.py --check` — nếu báo lệch, chạy lại
  không có `--check` rồi nạp **cả hai** firmware (protocol v3 không tương
  thích ngược).
- Kiểm tra WROOM nhận IP từ AP `AI_BOT`; TCP server của S3 dùng IP
  `192.168.4.1`, port `3333`.
- Kiểm tra log `WROOM TCP connected` trên UART0 S3 và `TCP link toi S3 da ket
  noi` trên UART WROOM.
- AP của S3 có thể dùng Wi-Fi router cùng lúc; không cấu hình WROOM kết nối
  router hoặc nhập lệnh `channel`.

## Build

```powershell
# S3
Set-Location D:\git\AI_BOT
pio run

# WROOM
Set-Location D:\git\AI_BOT_speaker_transfer
pio run
```
