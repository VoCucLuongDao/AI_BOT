# Test: phat nhac qua ESP32-WROOM -> Bluetooth

WROOM chi ho tro **2 nguon phat**:

1. **MP3 local** — file `.mp3` co san trong SPIFFS cua WROOM, WROOM tu giai ma
   (Helix MP3) -> resample 44.1 kHz stereo -> A2DP.
2. **Opus stream tu S3** — ESP32-S3 giai ma file MP3 trong SPIFFS `/music`,
   resample 48 kHz stereo, encode Opus ~96 kbps (~12 KB/s), gui TCP sang
   WROOM; WROOM decode Opus -> resample 44.1 kHz -> A2DP. Voice AI tu server
   cung di duong nay (forward nguyen goi Opus, ~2-4 KB/s).

Da bo: MP3 passthrough (S3 gui nguyen byte MP3) va PCM tho/UDP.

## Giao thuc (chi con Opus)

| Goi | Kenh | Noi dung |
|-----|------|----------|
| `OPUS_START` (type 10) | TCP :3333 | `[0]=channels, [1..2]=sample_rate LE` |
| `OPUS_DATA` (type 11) | TCP :3333 | 1 frame Opus moi goi (<=512 byte) |
| `OPUS_END` (type 12) | TCP :3333 | Het stream; WROOM phat not ring roi dung |
| `PCM_STOP` (type 6) | TCP :3333 | Dung khan cap (ten cu, dung cho moi stream) |

- Tat ca di **TCP** — khong con UDP.
- Voice: S3 gui lai OPUS_START neu nghi qua 500 ms -> WROOM reset decoder
  cho moi cau tra loi.
- Type 3-5, 7-9 (PCM tho / MP3 passthrough) da bi WROOM bo qua.

## Chuan bi

1. **File tren WROOM**: nap filesystem SPIFFS cua WROOM (tool upload_fs) voi
   file `.mp3`.
2. **File tren S3**: copy MP3 vao SPIFFS partition `music` (mount `/music`),
   partition 1 MB -> file < ~800 KB (~30-40 s @192 kbps).
3. Flash firmware moi cho **ca hai** board:
   - `D:\git\AI_BOT` (S3): `pio run --target upload`
   - `D:\git\AI_BOT_speaker_transfer` (WROOM): `pio run --target upload`

## Cach chay (UART console cua S3)

```
cm01            # quet Bluetooth (neu chua co danh sach)
cm02            # chon thiet bi -> cho ket noi -> chon nguon
```

Menu nguon phat:

```
1) File MP3 tren WROOM (SPIFFS)                                <- local
2) File MP3 trong SPIFFS tren ESP32-S3 (S3 giai ma -> Opus)    <- Opus
```

- Chon `1`: S3 hoi so bai trong danh sach file cua WROOM.
- Chon `2`: S3 liet ke file `/music`, chon so -> S3 stream Opus.

Tren UART WROOM: `cm02 <ten thiet bi> [ten bai]` phat MP3 local truc tiep.

## Theo doi log

**S3** (tag `S3PcmStream`):

```
S3PcmStream: Opus xong: N goi, M byte, K decode call
```

**WROOM** (tag `WROOM_LINK` / `mp3`):

```
WROOM_LINK: Bat dau nhan Opus tu S3 (48000 Hz, 2 kenh, heap ...)
mp3: Ring PCM ... byte (heap ...)
mp3: Opus stream tu S3 ket thuc
opus_decode loi ...   <- neu goi loi (khong nen xay ra tren TCP)
```

## Danh gia do muot

- Nghe: khong re, khong tut, khong nhanh/cham tieng.
- Neu giat: xem `Ring PCM day, drop` tren WROOM -> duong WiFi yeu;
  co the giam `kOpusBitrate` trong `s3_pcm_streamer.cc`.
- `feed:` log trong bt_a2dp.c in `ring rong` count -> underrun = PCM den
  khong kip.

## Luu y

- Opus stream can ~12 KB/s (music) / ~2-4 KB/s (voice) — nhe hon nhieu so
  voi PCM tho (176 KB/s) hay MP3 passthrough (~16-24 KB/s).
- Pause/resume hoat dong cho stream Opus: WROOM van decode Opus de giu dong
  bo decoder nhung bo PCM (A2DP phat im lang).
- Frame cuoi <20 ms duoc pad zero -> am thanh tron.
