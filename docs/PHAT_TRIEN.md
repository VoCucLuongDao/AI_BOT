# Phát triển, build & debug

Tài liệu dành cho người/agent tiếp tục phát triển firmware. Đọc mục **1–2**
trước khi build lần đầu: worktree hiện tại đang thiếu thư mục `scripts/`
(chỉ ảnh hưởng khi cần sinh lại assets/lang, không chặn build/nạp firmware).

---

## 1. Yêu cầu môi trường

| Thành phần | Ghi chú |
|---|---|
| PlatformIO Core / VS Code + extension Espressif | dùng `platformio.ini` |
| ESP-IDF **>= 5.4** | `src/idf_component.yml` yêu cầu |
| Python 3 | cho các script sinh assets/lang |
| Board | ESP32-S3 N16R8 (16 MB flash, 8 MB octal PSRAM) |
| Thiết bị phụ | ESP32-WROOM chạy firmware `AI_BOT_speaker_transfer` + loa Bluetooth |

Các component quản lý bởi IDF Component Manager nằm ở `managed_components/`
(không sửa tay): esp-opus-encoder, esp-ml307, esp-sr, esp_audio_codec, mdns,
led_strip, button, esp-dsp…

---

## 2. ⚠️ Trạng thái worktree — đọc trước khi build

Repo hiện đang **dirty** do quá trình tái cấu trúc. Các điểm cần biết:

### 2.1 Thư mục `scripts/` bị xoá

`src/CMakeLists.txt` vẫn tham chiếu:

- `scripts/gen_lang.py` — sinh `src/assets/lang_config.h` từ
  `assets/locales/<lang>/language.json`.
- `scripts/build_default_assets.py` — tạo `generated_assets.bin` cho partition
  `assets` (mặc định `CONFIG_FLASH_DEFAULT_ASSETS=y`).

Nếu build sạch (xoá `.pio/`) mà thiếu hai file này, CMake/Ninja có thể báo
"missing and no known rule to make it" khi target đó được kích hoạt (đổi
`language.json` hoặc yêu cầu nạp assets).

> **Đã kiểm chứng (13/12/2026):** `pio run -e esp32-s3-n16r8-idf` build **thành
> công** ngay cả khi thiếu `scripts/` — `generated_assets.bin` không thuộc
> target mặc định, và `pio run -t upload` của PlatformIO chỉ nạp
> `bootloader` + `partition-table` + `otadata` + `firmware.bin`, **không** nạp
> `assets`. Vì vậy thiếu script **không chặn việc nạp firmware**.
>
> Hệ quả: partition `assets` giữ nguyên nội dung cũ trên chip. Khi cần cập nhật
> web UI / model wake word / âm thanh chào, phải khôi phục
> `scripts/build_default_assets.py` rồi nạp riêng bằng esptool:
>
> ```powershell
> python scripts/build_default_assets.py `
>   --sdkconfig sdkconfig.esp32-s3-n16r8-idf `
>   --output .pio/build/esp32-s3-n16r8-idf/generated_assets.bin `
>   --esp_sr_model_path managed_components/espressif__esp-sr/model
> esptool.py --chip esp32s3 -p COMx -b 921600 write_flash 0x800000 `
>   .pio/build/esp32-s3-n16r8-idf/generated_assets.bin
> ```

**Khôi phục từ git:**

```powershell
git checkout HEAD -- scripts
```

`platformio.ini` hiện **đã bỏ** `extra_scripts = pre:scripts/pre_build.py`,
nên chỉ cần hai script trên cho CMake. `src/assets/lang_config.h` đang có sẵn
(bản sinh cũ) nên build tăng dần có thể chạy, nhưng đừng dựa vào nó.

### 2.2 Partition table — đã thống nhất về `partitions/16m.csv`

| Nơi khai báo | Giá trị |
|---|---|
| `platformio.ini` | `board_build.partitions = partitions/16m.csv` |
| `sdkconfig.defaults` | `CONFIG_PARTITION_TABLE_CUSTOM_FILENAME="partitions/16m.csv"` |

Bảng đã được parse bằng `gen_esp32part.py` của IDF 5.5: không chồng lấn, kết
thúc đúng `0x1000000` (16 MiB), `ota_1` tự suy ra `0x410000`. Dư 64 KiB ở
`0x10000–0x20000` là bình thường (hai slot app phải canh 64 KiB).

> `platformio.ini` **không thắng** `CONFIG_PARTITION_TABLE_CUSTOM_FILENAME`;
> `build.ninja` dùng giá trị trong sdkconfig. Nếu đổi một trong hai, phải đổi
> cả hai và xoá `sdkconfig.esp32-s3-n16r8-idf` để IDF sinh lại. Nếu thấy lại
> `partitions/v2/16m.csv` trong log build, đó là sdkconfig cũ còn sót.

### 2.3 `sdkconfig.esp32-s3-n16r8-idf` là file sinh, không nên commit

`.gitignore` đã bỏ dòng ignore file này nên nó hiện **untracked** (`??`). Đây là
file **sinh tự động** từ `sdkconfig.defaults`; đừng sửa tay và đừng commit. Quy
trình đúng khi đổi `sdkconfig.defaults`:

```powershell
Remove-Item sdkconfig.esp32-s3-n16r8-idf
pio run -e esp32-s3-n16r8-idf
```

### 2.4 `components/esp-wifi-connect` đã chuyển vào `src/wifi`

Các file `ssid_manager.*`, `wifi_station.*` giờ nằm ở `src/wifi/` và được
`src/CMakeLists.txt` biên dịch trực tiếp. Việc xoá `components/esp-wifi-connect`
là **có chủ đích**, không phải lỗi.

### 2.5 Tài liệu cũ đã được thay thế

Các file `docs/AUDIO_FLOW.md`, `HOAT_DONG.md`, `PCM_STREAM_TEST.md`, `RADIO.md`,
`SERVER_VN.md`, `WEB_CONSOLE.md`, `WIFI_TCP_MUSIC_CONTROL.md` trong git HEAD mô
tả bản ES8311/LVGL và các script đã xoá. **Đừng khôi phục chúng**; bộ tài liệu
hiện tại (`README.md`, `KIEN_TRUC.md`, `LUONG_HOAT_DONG.md`, `PHAN_CUNG.md`,
`GIAO_THUC.md`, `PHAT_TRIEN.md`) là nguồn đúng.

---

## 3. Build / flash / monitor

```powershell
# build
pio run -e esp32-s3-n16r8-idf

# nạp firmware
pio run -e esp32-s3-n16r8-idf -t upload

# monitor UART (115200, không toggle DTR/RTS)
pio device monitor -e esp32-s3-n16r8-idf

# build + nạp + monitor
pio run -e esp32-s3-n16r8-idf -t upload -t monitor
```

- `monitor_rts = 0`, `monitor_dtr = 0` trong `platformio.ini` để không reset
  board khi mở monitor.
- Upload 921600 baud; nếu lỗi, hạ xuống 460800.
- Nạp **cả S3 và WROOM** khi đổi `bt_link_protocol.h`.

### 3.1 Khi sửa `sdkconfig.defaults`

```powershell
Remove-Item sdkconfig.esp32-s3-n16r8-idf
pio run -e esp32-s3-n16r8-idf
```

Wake word được chọn **lúc compile** (`CONFIG_SR_WN_WN9_SOPHIA_TTS`). Đổi model
phải xoá sdkconfig và build lại toàn bộ.

### 3.2 Khi sửa locale / âm thanh nhúng

`platformio.ini` liệt kê thủ công các file `.ogg` của `vi-VN` và `common`, cùng
`src/web/index.html`. Nếu thêm/bớt file:

1. Cập nhật `board_build.embed_files` trong `platformio.ini`.
2. Cập nhật `src/CMakeLists.txt` nếu cần (nó glob theo thư mục).
3. Chạy lại `scripts/gen_lang.py` nếu đổi `language.json`.

---

## 4. Cấu trúc source

```text
src/
├─ main.cc                     app_main
├─ application.{h,cc}          state machine + điều phối
├─ audio/
│  ├─ audio_service.{h,cc}     queue + Opus + wake word
│  ├─ s3_pcm_streamer.{h,cc}   PCM/Opus → WROOM
│  ├─ codecs/selectable_audio_codec.*
│  ├─ processors/              AFE / NoAudioProcessor
│  └─ wake_words/              AFE / custom
├─ protocols/                  WebSocket / MQTT
├─ link/                       bt_link + wire protocol
├─ mcp/                        JSON-RPC server
├─ features/music/             nhạc, radio, lyric, stream player
├─ web/                        httpd, SSE, index.html
├─ boards/common/              board, config.h, wifi_board, power
├─ wifi/                       WifiStation, SsidManager
├─ ota/                        OTA cloud + OTA web
├─ mdns/                       mDNS + DNS nội bộ
├─ system/                     settings, system_info, state event
├─ assets/                     locale, web_browser, lang_config.h (generated)
└─ display/                    NoDisplay (headless)
```

---

## 5. Thêm / sửa tính năng — đúng chỗ

| Muốn… | Sửa ở |
|---|---|
| Thêm board mới | `src/boards/<board>/`, `DECLARE_BOARD`, `config.h`, Kconfig |
| Đổi chân | `src/boards/common/config.h` + `board.cc` |
| Thêm MCP tool | `McpFeatureTools::Register*` hoặc `Board::InitializeTools()` |
| Thêm REST route | `src/web/web_server.cc` (`kRoutes` + handler) |
| Thêm SSE event | `web_console::Notify/AiReply/UserText` |
| Thêm message server | `Application::StartAiServer()` → `OnIncomingJson` |
| Thêm lệnh WROOM | `BtLink::SendCommand()` + handler `/api/wroom` |
| Thêm nguồn nhạc/radio | `src/features/music/` (kế thừa `AudioStreamPlayer`) |
| Đổi wake word | `sdkconfig.defaults` + build lại |
| Đổi ngôn ngữ | `CONFIG_LANGUAGE_*` + `platformio.ini` embed list |
| Thêm tool/feature cần state | thêm state vào `DeviceState` + `STATE_STRINGS` + `SetDeviceState` |

### 5.1 Quy ước code

- Giữ nguyên style hiện tại: 4 space, comment tiếng Việt không dấu trong code
  (một số chỗ có dấu), `ESP_LOGx` với TAG.
- Việc chạm state machine phải đi qua `Application::Schedule()` nếu gọi từ task
  khác.
- Không gọi `esp_wifi_set_mode/set_config` ngoài `WifiStation::StartSoftAp`.
- Không thêm hai nguồn PCM cùng lúc vào `S3PcmStreamer`.
- Khi thêm task lớn: cân nhắc stack PSRAM (`xTaskCreateStaticPinnedToCore` +
  `heap_caps_malloc(MALLOC_CAP_SPIRAM)`), tránh làm cạn internal RAM.
- Không bật lại AMPDU TX/RX: đã tắt để tránh crash WiFi khi stream PCM.

---

## 6. Debug

### 6.1 Log UART

```powershell
pio device monitor -e esp32-s3-n16r8-idf
```

Các TAG hữu ích: `Application`, `AudioService`, `SelectableAudioCodec`,
`BtLink`, `WS`, `MQTT`, `McpFeatures`, `web_server`, `WifiStation`,
`ai_bot_mdns`, `ai_bot_dns`.

### 6.2 Web console

- Kết nối AP `AI_BOT` / `123456789` → `http://192.168.4.1`.
- Panel trạng thái: state, heap, PSRAM, uptime, AI ready, phiên bản, WiFi.
- Chat hiển thị cả log hệ thống; có nút mic, audio path, WiFi, BLE, WROOM.
- Nếu mDNS bị chặn, dùng IP AP; DNS nội bộ trả `ai_bot.local → 192.168.4.1`.

### 6.3 Heap & task

- `SystemInfo::PrintHeapStats()` mỗi 10 s (internal + PSRAM).
- `CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS=y`; có thể bật
  `PrintTaskCpuUsage`/`PrintTaskList` trong `MainEventLoop` khi cần.
- `web_console` có heap watchdog.

### 6.4 Kiểm tra nhanh audio

1. Mic: `POST /api/mic {"enabled":true}` → nói "Sofia".
2. Mic test: `POST /api/mic/test {"enabled":true}` → nghe lại qua loa.
3. Output:
   - WROOM: kiểm tra `/api/state` có `a2dp`/`tcp` (tên cũ = link SPI) connected.
   - MAX98357: `POST /api/audio {"output":"spk"}` (bus I2S1 độc lập, chạy song song mic).
4. Radio: `POST /api/wroom` không liên quan; gọi MCP `self.radio.play_station`.

---

## 7. Lỗi thường gặp

| Triệu chứng | Nguyên nhân thường gặp | Xử lý |
|---|---|---|
| "Sofia không thực" | Mic tắt trong NVS | `POST /api/mic {"enabled":true}` |
| AI trả lời nhưng loa im | WROOM chưa A2DP hoặc mất link SPI, hoặc stream bị kẹt | xem `/api/state`, `BtLink` log, kiểm tra dây SPI/READY, reset về idle |
| Radio/nhạc không phát sau hội thoại | decoder chưa reset | kiểm tra `SetDeviceState(idle)` có chạy `ResetDecoder()` |
| WROOM im hoàn toàn / không thấy link | lệch version protocol hoặc sai dây SPI | nạp lại cả hai board cùng header, kiểm tra SCK15↔34, MOSI16↔35, MISO17↔32, CS18↔33, READY 8↔25, GND chung |
| Build lỗi thiếu `gen_lang.py` | `scripts/` bị xoá | `git checkout HEAD -- scripts` |
| Build lỗi partition | sdkconfig trỏ `partitions/v2/16m.csv` | sửa về `partitions/16m.csv` |
| Cache error / panic sau boot | PSRAM 80 MHz | giữ `CONFIG_SPIRAM_SPEED_40M` |
| WiFi crash khi stream | AMPDU bật | giữ AMPDU TX/RX = n |
| Web không vào được | chưa nối AP / IP sai | dùng `192.168.4.1`, kiểm tra AP |
| Nút BOOT không tác dụng | GPIO0 bị kéo / strapping | kiểm tra phần cứng, nhấn đúng thao tác |
| MAX98357 không kêu | `SD_MODE` GPIO1 thấp, chưa chọn `spk` | đặt output `spk`, kiểm tra GPIO1 |
| Mic INMP441 nhiễu/không có tiếng | L/R floating, nguồn/WR sai | nối L/R cố định, kiểm tra 3V3/BCLK/WS |
| Mic còn nhiễu nền khi phòng yên | AGC kéo gain lên trần dù chỉ nghe nền | `kAgcVoiceFloor`, `kNgOpen/kNgClose` trong `selectable_audio_codec.cc` |
| Âm thanh ngắt quãng, tai nghe L/R đổi qua lại | `spi drop` do HEARTBEAT tranh `OPUS_DATA` (mutex/READY 15 ms) | `bt_link.cc`: `g_last_audio_us`, READY timeout 25 ms; WROOM arm lại DMA sớm |
| Loa rớt kết nối rồi không scan/connect lại được | auto-reconnect luôn ở CONNECTING, lệnh bị từ chối | `bt_a2dp_cancel_auto_reconnect` (WROOM) |
| Kết nối BLE đứt thường xuyên khi đang phát | watchdog stream kẹt so sánh biến đếm sai (`s_feed_cb_active` luôn 0); AudioService tắt output sau 15 s vì đường WROOM không cập nhật `last_output_time_` | WROOM: `s_feed_cb_calls`; S3: `CheckAndUpdateAudioPowerState` giữ output khi `S3PcmStreamer::IsActive()/IsVoiceActive()` |
| WROOM panic `LoadProhibited`, heap block 32 B | `opus_stream_start()` free+alloc lại decoder/ring mỗi `OPUS_START` | WROOM `opus_stream_start`: trùng tham số thì chỉ reset, không realloc |
| VOV phát ~10 phút giật lag | ACL rớt ngầm, TxAaQ đầy, ring PCM tràn (`ringday`) | watchdog stream kẹt trong `retry_timer_cb`; FIFO radio 160 KB |

---

## 8. Checklist trước khi commit

- [ ] Build sạch thành công (`Remove-Item .pio -Recurse` nếu cần).
- [ ] Không sửa tay `sdkconfig.esp32-s3-n16r8-idf` hay `managed_components/`.
- [ ] Nếu đổi protocol WROOM: cập nhật cả hai repo + nạp cả hai board.
- [ ] Nếu đổi REST/JSON: cập nhật `src/web/index.html` + `docs/GIAO_THUC.md`.
- [ ] Nếu đổi chân: cập nhật `docs/PHAN_CUNG.md`.
- [ ] Nếu đổi flow/state: cập nhật `docs/LUONG_HOAT_DONG.md`.
- [ ] Thử mic, voice, nhạc, radio, WiFi, WROOM trước khi merge.
