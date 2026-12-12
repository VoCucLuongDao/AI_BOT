# Chạy server AI / nhạc tại Việt Nam

Tài liệu này trả lời: *thiết bị đang lấy tin tức, nhạc, truyện từ đâu, và đổi
sang server đặt tại Việt Nam bằng cách nào* — không cần nạp lại firmware, chỉ
đổi 2 URL trong web UI (`http://192.168.4.1` → **CÀI ĐẶT HỆ THỐNG → AI server**).

## 1. Thiết bị lấy nội dung từ đâu

| Nội dung | Đường đi | Cấu hình |
|---|---|---|
| Hỏi đáp, **tin tức**, **kể truyện**, TTS | OTA → `mqtt`/`websocket` trong response → server AI (ASR + LLM + TTS + plugin nội dung) | NVS `wifi/ota_url`, mặc định `CONFIG_OTA_URL` = `https://api.tenclass.net/xiaozhi/ota/` (cloud xiaozhi, Trung Quốc) |
| Nhạc online (`self.music.play_song`, tag `[STREAM:MUSIC:...]`) | (1) `GET <music_url>/stream_pcm?song=&artist=` → JSON → stream `audio_url`; (2) nếu chưa cấu hình `music_url`: **Deezer** `https://api.deezer.com/search?q=` → `preview` MP3 | NVS `wifi/music_url`; để trống = Deezer (mục 3.2). `DEFAULT_MUSIC_URL` = `http://www.xiaozhishop.xyz:5005` đã chết, không dùng nữa |
| Radio | Bảng `radio_stations_` trong `src/features/music/esp32_radio.cc` | VOV1/VOV2/VOV Mekong + **Hà Nội FM 90/96** — đã là nguồn Việt Nam (xem `docs/RADIO.md`) |
| Mic test / PCM nội bộ | cục bộ, không qua server | — |

Điểm quan trọng: **tin tức và truyện không phải firmware tải** — chúng là câu
trả lời/TTS của server AI. Muốn nội dung Việt Nam thì đổi server AI (mục 2),
không phải sửa code phát audio. Nhạc là ngoại lệ: firmware gọi trực tiếp API
nhạc (mục 3).

## 2. Đổi server AI sang server self-hosted tại Việt Nam

1. Chạy `xiaozhi-esp32-server` (bản self-hosted) trên máy chủ trong nước, mở
   port OTA (mặc định **8003**). Cấu hình ASR/LLM/TTS tiếng Việt và plugin tin
   tức / kể truyện dùng nguồn Việt Nam ở phía server.
2. Trên web UI của thiết bị: **CÀI ĐẶT HỆ THỐNG → AI server**, nhập
   `http://<IP-hoặc-domain>:8003/xiaozhi/ota/` rồi **Lưu & Khởi động lại**.
3. Thiết bị gọi OTA URL đó ở mỗi lần khởi động; response trả về
   `mqtt`/`websocket` sẽ ghi đè cấu hình mặc định (`Ota::CheckVersion`).
   Để trống + Lưu = quay về server mặc định.

Điều kiện phía server: trả JSON OTA đúng schema (`mqtt` hoặc `websocket` +
`activation` nếu bật), và chấp nhận header `Device-Id` / `Client-Id` /
`Activation-Version` như firmware gửi. Dùng `http://` trong LAN là đủ; nếu
`https://` thì chứng chỉ phải hợp lệ với mbedTLS (cert tự ký sẽ fail như
`stream.vovmedia.vn`, xem `docs/RADIO.md` §1).

Sau khi đổi, toàn bộ hội thoại — kể cả câu hỏi tin tức và yêu cầu kể truyện —
do server Việt Nam xử lý; firmware không còn liên hệ `api.tenclass.net`.

## 3. Đổi server nhạc

Firmware gọi:

```text
GET <music_url>/stream_pcm?song=<urlencoded>&artist=<urlencoded>
Accept: application/json
```

và đọc JSON:

| Field | Bắt buộc | Ý nghĩa |
|---|---|---|
| `audio_url` | **có** | URL phát được (MP3; tuyệt đối, hoặc path tương đối so với `music_url`) |
| `artist`, `title` | không | hiển thị metadata |
| `lyric_url` | không | lyric (chế độ lyrics) |
| `duration` | không | giây |

Cách đổi: web UI **AI server → Server nhạc**, nhập `http://<IP>:<port>` (không
cần `/stream_pcm`), Lưu & Khởi động lại. Hoặc ghi NVS `wifi/music_url`. Để
trống = dùng `DEFAULT_MUSIC_URL`.

Lưu ý:

- Server phải trả **đúng path và đúng JSON** ở trên; firmware không có cơ chế
  khác để tìm bài. Nếu API của bạn khác định dạng, viết một adapter nhỏ
  (Python/Node) chuyển sang định dạng này rồi trỏ `music_url` vào adapter.
- `audio_url` trả MP3 44.1 kHz hay 48 kHz đều được: `S3PcmStreamer::PushPcm()`
  resample polyphase 16 tap/256 pha về 24 kHz mono trước khi encode Opus cho
  WROOM (trước đây chỉ có SILK nên 48 kHz fail và phát nhanh ~2×).
- Âm thanh vẫn đi qua WROOM (A2DP) như mọi nguồn khác; nhạc tự pause khi có
  lượt hội thoại và resume sau đó (`SetDeviceState`).

### 3.1. Vì sao không có sẵn "server nhạc Việt" mặc định?

Đã khảo sát 12/2026:

- **Zing MP3 / NhacCuaTui**: không có API công khai ổn định — request phải ký
  (`sig`/`ctime`), cần cookie + geo Việt Nam, các thư viện reverse-engineer
  (`zingmp3-api`, `nhaccuatui-api`...) đổi/hỏng liên tục và không phù hợp để
  nhúng thẳng vào firmware.
- **Kênh nhạc Zing** (Zing Bolero, CHẠM RADIO, XONE FM) và **VOV3** chỉ phát
  HLS (`.m3u8`) — player hiện tại chỉ đọc một HTTP body liên tục.
- **Đài Hà Nội FM 90/96** thì phát MP3 320k plain HTTP và **đã có sẵn** trong
  bảng radio (mục 1, `docs/RADIO.md` §2.1) — đây là nguồn nhạc Việt công khai
  dùng được ngay mà không cần server riêng.

Vì vậy: nhạc theo tên bài → cần một server/adapter `/stream_pcm` (mục 3); nghe
nhạc liên tục → dùng radio Hà Nội/VOV.

### 3.2. Nguồn nhạc MIỄN PHÍ mặc định: Deezer (từ 12/2026)

Từ bản `v03-audio-fix`, khi **chưa** cấu hình `music_url`, câu "phát một bài
nhạc" **không còn** chuyển sang đài FM nữa. Firmware tự tìm bài trên **Deezer
public API** (`src/features/music/free_music.cc`):

```text
GET https://api.deezer.com/search?q=<từ khoá>&limit=5
-> data[i].preview = https://cdnt-preview.dzcdn.net/...mp3   (MP3 128 kbps)
```

- Không cần API key, không cần đăng ký, không cần server — chỉ cần WiFi.
- Tag `[STREAM:MUSIC:Nhac bat ky]` / `"nhạc"` / `"ngẫu nhiên"` ⇒ chọn ngẫu
  nhiên một chủ đề (`nhac viet hay nhat`, `nhac tre viet nam`, `nhac vang bat
  hu`, `nhac bolero hay nhat`, `nhac chill viet`, `nhac tru tinh viet nam`) rồi
  lấy ngẫu nhiên 1 trong 5 kết quả ⇒ mỗi lần hỏi ra một bài khác.
- `[STREAM:MUSIC:Lạc Trôi]` ⇒ tìm đúng tên bài; không thấy thì vẫn phát một bài
  bất kỳ (log `khong tim thay ... -> phat bai bat ky`).
- **Giới hạn: mỗi bài chỉ 30 giây** (API miễn phí của Deezer chỉ trả preview).
  Trả hết 30 s là hết bài — muốn bài đầy đủ phải dùng `music_url` (mục 3).
- Đã loại các nguồn khác: `archive.org` và `Audius` trả **302 redirect** sang
  CDN (HttpClient của esp-ml307 không theo redirect); `Jamendo` cần `client_id`;
  `Zing/NhacCuaTui` cần `sig` + geo.

Thứ tự ưu tiên trong `Application::PlayMusic()`:

1. `music_url` đã cấu hình **và** `/stream_pcm` trả JSON hợp lệ → phát bài đầy đủ
   từ server của bạn. (`DEFAULT_MUSIC_URL` = `xiaozhishop.xyz:5005` đã chết nên
   **không** gọi khi `music_url` để trống — tránh treo 15-30 s.)
2. Deezer (mục này) — 30 giây/bài.

Log tương ứng: `FreeMusic: Deezer search: ...`, `FreeMusic: Chon: '...'`,
`PlayMusic: Deezer 30s '... - ...'`, rồi `HTTP connected, status=200` của
`AudioStreamPlayer`.


## 4. Kiểm tra nhanh

| Kiểm tra | Kỳ vọng |
|---|---|
| `GET /api/state` | `server.ota_url`, `server.music_url` đúng giá trị đã lưu (rỗng = mặc định) |
| Log khởi động | `Ota: Check version URL: ...` trỏ server mới |
| Log khi phát nhạc | `Esp32Music: API URL: http://.../stream_pcm?...` |
| Log radio/nhạc 48 kHz | không còn `Failed to initialize resampler`; nhạc/radio đúng tốc độ |
| Nếu thiếu RAM | `Khong du RAM cho resampler ...` chỉ in **1 lần cho mỗi sample rate** rồi thôi |
