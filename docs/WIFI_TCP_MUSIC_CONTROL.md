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
| TCP port | `3333` (lệnh, trạng thái, heartbeat, credit PCM) |
| UDP port | `3334` (chỉ gói `PCM_DATA`; địa chỉ đích = IP peer TCP của WROOM) |
| WROOM | Tự kết nối AP S3 bằng DHCP, mở TCP tới `192.168.4.1:3333` và bind UDP `:3334` |

Thông tin AP được khai báo trong `src/bt_link.h` của S3 và
`src/bt_link.h` của WROOM; nếu thay đổi SSID hoặc mật khẩu, cập nhật cả hai
firmware rồi nạp lại cả hai board. S3 dùng WPA2-PSK. AP chia sẻ radio với STA,
nên hoạt động cùng kênh Wi-Fi router; WROOM tự theo kênh AP, không cần cấu hình
kênh thủ công.

S3 khởi động AP khi driver Wi-Fi STA được bật. Việc mất kết nối router không
tắt AP nội bộ. Nếu router đổi kênh, WROOM sẽ tự nối lại TCP sau khi Wi-Fi AP
đổi kênh. Khi mất link, kiểm tra log Wi-Fi trên cả hai board và đợi reconnect.

## Luồng lệnh

```text
UART S3 -> BtLink -> TCP :3333 -> WROOM -> Bluetooth A2DP   (lenh/control)
S3 decode -> UDP :3334 -> PCM_DATA -> WROOM -> Bluetooth A2DP (audio realtime)
UART WROOM ---------------------> WROOM -> Bluetooth A2DP
UART WROOM <- console_printf <- TCP status <- WROOM
```

- Hai firmware dùng chung header `src/link/bt_link.h`: S3 là TCP server
  `:3333` trên SoftAP `AI_BOT`, WROOM là client. Gói command/status đi TCP;
  audio Opus stream đi dạng `OPUS_START`/`OPUS_DATA`/`OPUS_END` trên cùng
  kết nối TCP.
- S3 tự gửi `cm00` sau khi nhận trạng thái kết nối đầu tiên từ WROOM.
- Lệnh `AI: <câu hỏi>` vẫn chỉ đi vào AI; các lệnh loa Bluetooth không đi vào
  luồng AI.
- WROOM ở chế độ production (`DEBUG_MODE=0`): không phát MP3 local, chỉ phát
  Opus stream từ S3 giải mã ra PCM rồi đẩy A2DP. Volume là software gain
  trong `a2d_data_cb` (loa này bỏ qua mọi cơ chế AVRCP volume).

## Menu console trên S3 (`cm00`..`cm05`)

| Mã | Tác dụng |
|---|---|
| `cm00` | In menu + danh sách lệnh |
| `cm01` | Setting: WiFi wizard (scan/nhập SSID+password/lưu) hoặc quét Bluetooth trên WROOM |
| `cm02` | Test: chọn 1 trong 3 — (1) mic→lọc→Opus→WROOM→loa BT, (2) AI qua UART text, (3) hệ thống mic→AI server→WROOM→loa BT |
| `cm03` | Ngắt kết nối: `1`=Bluetooth, `2`=WiFi STA (SoftAP+link WROOM giữ nguyên), `3`=cả hai |
| `cm04` | Trạng thái kết nối + thông tin hệ thống (WiFi STA, SoftAP, WROOM, mic stream, audio path) |
| `cm05 [0-100]` | Âm lượng → forward `cm04 <n>` sang WROOM (software gain, lưu NVS) |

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
số menu độc lập. `cm06` trở lên không còn hợp lệ trên cả hai phía.

## Kiểm tra kết nối

1. Nạp firmware mới cho cả S3 và WROOM.
2. Khởi động S3; kiểm tra log có `SoftAP AI_BOT san sang` và `TCP server san
   sang tai 192.168.4.1:3333`.
3. Khởi động WROOM; UART WROOM cần báo đã kết nối Wi-Fi AP và TCP link tới S3.
4. UART S3 sẽ in trạng thái `[WROOM] ket noi TCP qua Wi-Fi AP AI_BOT`, sau đó
   tự gửi `cm00` (in menu S3).
5. Gửi `cm04` để xem trạng thái; `cm01` → chọn quét Bluetooth; `cm02` → chọn
   test mic để kiểm tra đường audio tới loa.

Nếu không kết nối được:

- Đảm bảo hai header `bt_link.h` có cùng SSID/mật khẩu và đã nạp cả hai firmware.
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
