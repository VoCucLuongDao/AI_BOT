---
name: debug-voice-pipeline
description: Debug luồng audio/voice của AI_BOT — mic INMP441, wake word "Sofia", Opus, AI server, loa WROOM/MAX98357. Dùng khi user báo "không nghe", "không trả lời", "loa im", "radio không phát".
triggers:
  - user
  - model
allowed-tools:
  - read
  - grep
  - glob
  - exec
permissions:
  allow:
    - Exec(pio device monitor)
    - Exec(git status)
---

Debug pipeline audio. Trước tiên đọc `docs/LUONG_HOAT_DONG.md` (state machine,
voice uplink/downlink) và `docs/GIAO_THUC.md` (giao thức server). Ba đường âm
thanh cần phân biệt — xem `docs/README.md` mục 4.

## Quy trình chẩn đoán

1. **Xác định đường nào hỏng** bằng log UART (`pio device monitor`) và web
   console `http://192.168.4.1` → panel trạng thái (`/api/state`).
2. **Mic/wake word**: TAG `AudioService`, `SelectableAudioCodec`, esp-sr.
   "Sofia không thức" → thường do mic tắt trong NVS: `POST /api/mic
   {"enabled":true}`. Wake word chọn lúc compile
   (`CONFIG_SR_WN_WN9_SOPHIA_TTS`) — đổi model phải xoá sdkconfig build lại.
3. **Server**: TAG `WS`, `MQTT`, `Application`. Kiểm tra state `connecting` /
   `idle` / lỗi auth. Xem `docs/GIAO_THUC.md` cho message JSON.
4. **Downlink**: server trả lời nhưng loa im → kiểm tra link SPI (`BtLink` log,
   `/api/state` có `a2dp`/`tcp` connected), READY pin, dây SPI
   (SCK15↔34, MOSI16↔35, MISO17↔32, CS18↔33 — xem `docs/PHAN_CUNG.md`).
   Kiểm tra decoder có được reset khi về `idle` (`ResetDecoder()`).
5. **Nhạc/radio**: `src/features/music/` — nhạc/radio là PCM nội bộ qua
   `S3PcmStreamer::PushPcm`, khác đường voice (forward Opus nguyên trạng qua
   `ForwardCompressedPacket`). Đừng trộn hai đường.
6. **MAX98357 dự phòng**: `POST /api/audio {"output":"spk"}`; cần SD_MODE
   GPIO1 cao.

## Lỗi thường gặp (rút gọn — đầy đủ ở docs/PHAT_TRIEN.md mục 7)

| Triệu chứng | Kiểm tra đầu tiên |
|---|---|
| Sofia không thức | `/api/mic` enabled, dây INMP441 L/R |
| Trả lời nhưng loa im | link SPI + `/api/state`, READY, dây |
| WROOM im hoàn toàn | nạp lại cả hai board cùng `bt_link_protocol.h` |
| Radio im sau hội thoại | `SetDeviceState(idle)` → `ResetDecoder()` |
| Mic test không nghe lại | output đang là WROOM → chuyển `spk` |

## Không làm

- Không thêm hai nguồn PCM đồng thời vào `S3PcmStreamer`.
- Không gọi `esp_wifi_set_mode/set_config` ngoài `WifiStation::StartSoftAp`.
- Không sửa `bt_link_protocol.h` mà không báo user phải nạp lại WROOM.
