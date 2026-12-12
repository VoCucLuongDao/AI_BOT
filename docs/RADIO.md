# Radio Internet (VOV) — nguồn stream, lỗi TLS và giới hạn HLS

Tài liệu này ghi lại tình trạng các endpoint radio VOV tại thời điểm 06/2026,
để lần sau không phải dò lại từ đầu khi một kênh "tự nhiên" im tiếng.

Code liên quan:

- `src/features/music/esp32_radio.cc` — bảng `radio_stations_` + `GuessDecoderType()`
- `src/features/music/audio_stream_player.cc` — `SourceDataLoop()` (HTTP),
  `InitDecoder()`, `PlayLoopCompressed()`, `OutputPcmDirect()`

## 1. Vì sao `https://stream.vovmedia.vn/vov-1` chết

Chuỗi lỗi khi hỏi thẳng host đó:

```
$ openssl s_client -connect stream.vovmedia.vn:443
TLSV1_ALERT_INTERNAL_ERROR            (mbedtls: -0x7780)
```

- Cổng 80 trả `HTTP/1.0 308 Permanent Redirect` (Caddy) sang HTTPS.
- Cổng 443 hoàn tất TCP nhưng **không có TLS handshake**: front trả fatal
  alert, tương đương Cloudflare `526 Invalid SSL certificate` (cert của origin
  hết hạn / không hợp lệ). Lỗi này xảy ra với **mọi** client, không riêng ESP32
  — thử bằng Python `ssl`, `curl`, trình duyệt đều fail.
- Vì vậy triệu chứng trong log firmware rất "vô can":
  `AudioStreamPlayer: Failed to connect: https://stream.vovmedia.vn/vov-1`
  (thực chất là handshake fail, không phải lỗi mạng của board).

## 2. Endpoint thật vẫn sống: SHOUTcast DNAS ở cổng riêng

Origin SHOUTcast (`113.164.229.226`, cùng IP với `stream.vovmedia.vn`) vẫn
phát bình thường ở các cổng riêng, **plain HTTP**, `Content-Type: audio/aacp`,
`icy-sr: 48000`, `Accept-Ranges: none`:

| Cổng | `icy-name` | `icy-br` | Dùng cho |
|------|------------|----------|----------|
| 8001 | `VOV1_LTSX` | 46 kbps | VOV1 |
| 8003 | `TNVN_VOV2` | 40 kbps | VOV2 |
| 8059 | `TNVN_MEKONG` | 46 kbps | VOV Mekong FM |
| 8005/8007/8009/8023/8025/8031/8033/8037/8039/8061 | `VOV1_TNVN1` | 40–48 kbps | relay VOV1 — **không** phải kênh khác |
| 8015, 8035 | — | — | `401 Unauthorized` |

Đặc điểm quan trọng:

- SHOUTcast **bỏ qua path**: `/vov-1`, `/vov-2`… chỉ là tên cho dễ đọc, cùng
  một cổng luôn phát cùng một kênh.
- Không có `Content-Length`, không có `icy-metaint` hữu ích (metadata rỗng) —
  đây là stream sống vô hạn, `SourceDataLoop()` đọc mãi cho tới khi bị stop.
- Stream **AAC+ (HE-AAC)**: core AAC-LC ở 24 kHz + SBR nâng lên 48 kHz, nên
  decoder phải bật `aac_plus_enable` (xem §4).

URL đang dùng trong code:

```text
VOV1        http://stream.vovmedia.vn:8001/vov-1
VOV2        http://stream.vovmedia.vn:8003/vov-2
VOV_MEKONG  http://stream.vovmedia.vn:8059/vovmekong
```

`HttpClient::ParseUrl()` của `esp-ml307` hiểu `host:port` và tự chọn TCP thường
khi scheme là `http`, nên không cần thêm cấu hình gì.

### 2.1. Đài Hà Nội FM 90 / FM 96 (MP3, dùng được ngay)

VOV3 (kênh nhạc của VOV) chỉ còn HLS nên player hiện tại không phát được. Hai
kênh Hà Nội dưới đây vẫn phát **MP3 320 kbps qua Icecast 2.4.4, plain HTTP**,
đã kiểm tra 12/2026 (`curl -s -m 5 -D - -o NUL <url>` → `200`, `Content-Type:
audio/mpeg`):

```text
HANOI90  http://14.162.146.90:8000/HANOI90   (Hà Nội FM 90 - Âm nhạc)
HANOI96  http://222.252.21.96:8000/HANOI96   (Hà Nội FM 96 - Âm nhạc)
```

- Server **chỉ chèn metadata khi client xin** `Icy-MetaData: 1`; firmware không
  gửi header này nên stream sạch, `SourceDataLoop()` đọc MP3 trực tiếp. Nếu
  server bật `icy-metaint` thì phải strip metadata trước khi đưa vào decoder.
- URL là IP relay lấy từ `radio-browser.info` (country `VN`, codec `MP3`,
  `hls=0`), có thể đổi bất cứ lúc nào. Khi chết: tra lại trong
  `https://de1.api.radio-browser.info/json/stations/bycountrycodeexact/VN`
  rồi cập nhật bảng `radio_stations_`.
- `GuessDecoderType()` nhận diện hai URL này là MP3 qua chuỗi `hanoi90`/
  `hanoi96` (URL không có đuôi `.mp3`, nếu không sẽ rơi vào default AAC).
- Nhạc theo **tên bài** (search) vẫn phải qua server nhạc `/stream_pcm` — xem
  `docs/SERVER_VN.md`. Zing MP3/NhacCuaTui không có API công khai ổn định
  (phải ký request, cookie, geo VN; các repo reverse-engineer đều dễ chết) và
  các kênh nhạc Zing (Zing Bolero, CHẠM RADIO, XONE FM) chỉ phát HLS.

### 2.2. Nguồn nhẹ thay cho VOV3 (12/2026) — 320 kbps KHÔNG đủ băng thông

Log S3 12/2026 (`STREAM:NEWS VOV3` → `HANOI90`) cho thấy 320 kbps **không**
phát nổi khi máy vừa kéo HTTP (STA) vừa đẩy Opus lên WROOM (SoftAP): đo được
~26 KB/s trong khi 320 kbps cần 40 KB/s → `ringday`/`mat`/`plc` tăng (tiếng
rè), rồi Icecast cắt client chậm → `HTTP stream ended` → im.

Vì vậy `DispatchStreamCommand()` map `VOV3` sang **`KALI_SAIGON`** (AAC+/HE-AAC
32 kbps) và thêm các nguồn Việt đã đo lại bằng `curl` (12/12/2026, đều trả
`200/206`, `audio/mpeg|audio/aacp`, plain HTTP):

```text
KALI_SAIGON  http://ice5.securenetsystems.net:80/KALI                     (AAC+ 32k, nhạc Việt)
RFI_VN       http://rfienvietnamien64k.ice.infomaniak.ch/rfienvietnamien-64.mp3   (MP3 64k)
REPLAY_NEWS  http://replaynewsve.ice.infomaniak.ch/replaynewsve-128.mp3   (MP3 128k, bản tin 5')
HANOI_COMMUNITY http://ha-noi-community-radio.radiocult.fm/stream         (MP3 160k)
```

`GuessDecoderType()` nhận `radiocult.fm` là MP3 (URL không có đuôi `.mp3`).

### 2.3. Đài trực tuyến tự nối lại

`SourceDataLoop()` trước đây coi EOF (`Read()==0`) là **hết bài** → player kết
thúc (`Radio playback finished`) và im vĩnh viễn. Giờ `AudioStreamPlayer::
IsLiveStream()` (radio override `true`) quyết định: đài trực tuyến thì nối lại
mãi (1,5 s → 3 s → 5 s), file nhạc (Deezer/`/stream_pcm`) vẫn kết thúc bình
thường khi hết dữ liệu.


## 3. VOV3 / VOV5 / VOV GT / VOV4: chỉ còn HLS

Các kênh còn lại trong bảng (`VOV3`, `VOV5`, `VOV_GT_HN`, `VOV_GT_HCM`,
`VOV4_*`, `VOV5_ENGLISH`) hiện **không** có endpoint SHOUTcast tương ứng. Chúng
chỉ tồn tại dưới dạng HLS:

| Nguồn | Nội dung | Ghi chú |
|-------|----------|---------|
| `https://audio-lss.vov.vn/live/vovN.m3u8` | master playlist của web VOV Media | trỏ tiếp sang `100ycdn.com` kèm token `wsSession`; segment là **MPEG-TS** `vovN/<ts>.ts`, ~2 s/segment |
| `https://str.vov.gov.vn/vovlive/<ten>.sdp_aac/playlist.m3u8` | Wowza | `chunklist_w*.m3u8` → segment **ADTS `.aac` ~10 s, ~258 kbps**, mỗi segment mở đầu bằng tag ID3v2 (`49 44 33`) |

Các `<ten>` còn sống: `vov1vov5Vietnamese`, `vov2`, `vov3`, `vov5`,
`vovGTHN`, `vovGTHCM`, `vovgtMeKong`. Không tồn tại: `vov1`, `vov4*`, `vov6`,
`vovsonata`.

Player hiện tại **không hỗ trợ HLS** (`SourceDataLoop()` chỉ đọc một HTTP body
liên tục). Vì vậy các entry đó vẫn nằm trong bảng nhưng sẽ fail ở bước connect.
Muốn bật cần thêm một vòng đọc playlist tối thiểu:

1. `GET playlist.m3u8` → nếu có `#EXT-X-STREAM-INF` thì đọc thêm một cấp.
2. `GET chunklist` → lấy danh sách segment + `#EXT-X-MEDIA-SEQUENCE`.
3. Tải từng segment, **bỏ ID3v2 ở đầu** (`ID3` + syncsafe size, cộng footer
   nếu có), rồi đẩy ADTS thô vào `PushToBuffer()` — decoder hiện tại ăn ADTS
   trực tiếp.
4. Lặp lại theo `#EXT-X-TARGETDURATION`; bỏ qua segment cũ, không tua lại.

Nếu chọn `audio-lss.vov.vn` thì còn phải demux MPEG-TS để lấy elementary
stream AAC → phức tạp hơn nhiều so với `str.vov.gov.vn`.

## 4. AAC+ / HE-AAC: bắt buộc bật SBR

`esp_aac_dec` mặc định `aac_plus_enable = false`. Với stream HE-AAC, SBR bị bỏ
qua → giải mã ra 24 kHz và **nghe như bị tua chậm / giọng trầm**. Trong
`AudioStreamPlayer::InitDecoder()`:

```cpp
esp_aac_dec_cfg_t aac_cfg = ESP_AAC_DEC_CONFIG_DEFAULT();
aac_cfg.aac_plus_enable = true;          // chi cho AudioDecoderType::AAC
cfg.dec_cfg  = &aac_cfg;
cfg.cfg_size = sizeof(aac_cfg);
```

An toàn với AAC-LC (decoder chỉ dùng SBR khi bitstream có extension). Hệ quả là
`dec_info_.sample_rate` = **48000**; `OutputPcmDirect()` gọi
`SetOutputSampleRate(48000)` và `S3PcmStreamer::PushPcm()` tự resample
48 kHz → 24 kHz trước khi encode Opus cho WROOM (`kOutRate = 24000`), nên đường
ra loa không bị đổi tốc độ.

Resampler đó là **polyphase 16 tap / 256 pha** tự tính trong
`s3_pcm_streamer.cc` (bảng hệ số 8 KB PSRAM, chỉ dựng lại khi đổi sample rate).
Không dùng `OpusResampler` (SILK) được: nhánh decoder của SILK chỉ nhận input
8/12/16 kHz (nên 48000 → 24000 luôn fail), và SILK không hỗ trợ 44100. Bản cũ
gọi `Configure()` lại mỗi packet khi fail nên log `Failed to initialize
resampler` ~130 lần/s và nhạc/radio phát nhanh ~2× (48k bị coi là 24k).


Frame HE-AAC có thể là 2048 sample (không phải 1024), nên `dec_out_vec_` phải
được grow khi decoder trả `ESP_AUDIO_ERR_BUFF_NOT_ENOUGH` — `PlayLoopCompressed()`
đã làm việc này.

## 5. Checklist khi một kênh im tiếng

| Log | Ý nghĩa |
|-----|---------|
| `Esp32Radio: PlayUrl: ...` | đã nhận lệnh, URL in ra ngay sau đó |
| `AudioStreamPlayer: Failed to connect: <url>` | TCP/TLS fail — kiểm tra URL có còn sống (thử bằng PC trước) |
| `AudioStreamPlayer: HTTP connected, status=200` | kết nối OK |
| `Using decoder: AAC` / `MP3` | heuristic `GuessDecoderType()` |
| `Setting codec sample rate: 48000 Hz` | decode ra 48 kHz (HE-AAC) — bình thường |
| `Decoder open failed: <n>` | sai loại decoder (AAC vs MP3) |
| `Played <n> bytes, buf=<m>` | đang chạy; `buf` tụt về 0 liên tục = mạng chậm/segment ngắn |
| `Read failed (n), reconnect i/N` | stream bị đứt, player tự nối lại |

Khi AI trả lời "Đang mở VOV1 … rồi nhé!" mà loa im: câu đó do **server** sinh
ra ngay khi gọi tool, firmware chưa chắc đã phát được — luôn đối chiếu log
`PlayUrl` / `HTTP connected` ở trên.
