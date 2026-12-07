# Test: phat audio qua ESP32-WROOM -> Bluetooth

WROOM chi phat **Opus stream tu ESP32-S3**. Khong con MP3 local/SPIFFS, khong
con PCM tho. Ba nguon tren S3 dung chung mot duong:

1. **Voice AI** — server tra Opus, S3 **forward nguyen goi** sang WROOM
   (`SelectableAudioCodec::ForwardCompressedPacket`, ~2-4 KB/s).
2. **Mic test INMP441** — `AudioService::AudioInputTask()` doc mic qua
   `ReadAudioData()`; `AudioCodec::Write` dua PCM vao `S3PcmStreamer::PushPcm`,
   band-pass + gain, encode Opus 32 kbps.
3. **Nhac/radio/local PCM** — `AudioCodec::Write` (output_type=`wroom`) day PCM
   vao `S3PcmStreamer::PushPcm`: resample ve 24 kHz mono, encode Opus 32 kbps.
   FIFO day thi `PushPcm` block de audio player chay dung nhip thoi gian thuc.

Khi voice AI bat dau, sink PCM tu nhuong stream (`SetVoiceActive`); khi TTS
ket thuc, `EndCompressedStream()` gui `OPUS_END` va sink PCM gui lai
`OPUS_START` o frame ke tiep.

## Giao thuc (chi con Opus)

| Goi | Kenh | Noi dung |
|-----|------|----------|
| `OPUS_START` (type 10) | TCP :3333 | `[0]=channels, [1..2]=sample_rate LE` |
| `OPUS_DATA` (type 11) | UDP :3334 | `[seq u16 LE][1 frame Opus]`, <=512 byte |
| `OPUS_DATA` (fallback) | TCP :3333 | Cung frame Opus, trong khung `bt_link_packet_t` |
| `OPUS_END` (type 12) | TCP :3333 | Het stream; WROOM phat not ring/hang doi, A2DP VAN giu STREAMING (im lang) - khong tu suspend |
| `PCM_STOP` (type 6) | TCP :3333 | Dung khan cap (ten cu, dung cho moi stream) |

- `OPUS_DATA` di UDP khi S3 da biet IP WROOM (hoc tu TCP peer); mat datagram
  chi gay glitch ngan, khong stall ca stream.
- **UDP co `seq` + PLC**: S3 tang `seq` moi frame (reset khi `OPUS_START` va
  khi doi peer UDP). WROOM so `seq` voi frame truoc: thieu N frame -> tang
  `mat`, chen toi da `BT_LINK_UDP_MAX_PLC` (5) frame PLC bang
  `opus_decode(NULL, 0)` de lap khoang trong thay vi im lang/giat; frame den
  tre hoac trung -> tang `reorder` va bo qua. Datagram > `BT_LINK_UDP_MAX_LEN`
  hoac khong phai tu `192.168.4.1` bi drop + log.
- Voice: S3 gui lai `OPUS_START` neu nghi qua 500 ms hoac TCP epoch doi ->
  WROOM reset decoder cho moi cau tra loi.
- WROOM bo qua datagram UDP khong phai tu IP S3 (`192.168.4.1`).
- Type 3-5, 7-9 (PCM tho / MP3 passthrough) da bi WROOM bo qua.

## Chuan bi

1. Flash firmware moi cho **ca hai** board:
   - `D:\git\AI_BOT` (S3): `pio run --target upload`
   - `D:\git\AI_BOT_speaker_transfer` (WROOM): `pio run --target upload`
2. Tren web S3 (`http://192.168.4.1`) chon `output_type = wroom`, va
   `input_type = mic` neu muon test mic.

## Cach chay

- **Ket noi loa**: gui `cm01` (quet) roi `connect <n|ten>` tu web S3 hoac UART
  WROOM; hoac bam nut tuong ung tren web.
- **Voice AI**: bat mic tren web S3 va noi; text chat van hoat dong dong thoi.
- **Mic test**: nut test mic tren web S3; am thanh di truc tiep toi output da chon,
  khong qua AI. Chon "Khong xuat am thanh" de chi xem waveform mic.
- **Nhac/radio**: phat tu web/MCP; PCM tu dong duoc encode Opus sang WROOM.
- **Dung**: `stop` (giu ket noi A2DP) hoac `cm02 2` / `disconnect`.

## Theo doi log

**S3** (tag `S3PcmStream`):

```
S3PcmStream: PCM -> WROOM: 24000 Hz mono, 32 kbps, complexity 3
S3PcmStream: PCM -> WROOM xong: N goi
S3PcmStream: Da gui OPUS_END sang WROOM      (tag SelectableAudioCodec)
```

**WROOM** (tag `WROOM_LINK` / `audio_stream`):

```
WROOM_LINK: Bat dau nhan Opus tu S3 (24000 Hz, 1 kenh, heap ...)
audio_stream: S3 bao het Opus stream
audio_stream: Opus decode loi ...   <- neu goi loi (khong nen xay ra)
```

Dong `stats` (gui bang `status`, payload `[code][text]`) in
`ring rong / mat / plc`: `mat` va `plc` tang la mat goi UDP (Wi-Fi yeu),
`ring rong` tang la PCM den khong kip (A2DP underrun).

## Danh gia do muot

- Nghe: khong re, khong tut, khong nhanh/cham tieng.
- Neu giat: xem log drop tren WROOM -> duong WiFi yeu; co the giam
  `kPcmBitrate` trong `s3_pcm_streamer.cc`.
- `feed:` log trong `bt_a2dp.c` in `ring rong` count -> underrun = PCM den
  khong kip.
- Nhac/radio bi tat tieng trong luc TTS (voice uu tien); sau khi TTS xong
  stream tu khoi dong lai.

## Luu y

- Opus stream can ~3-4 KB/s (music 32 kbps) / ~2-4 KB/s (voice) — nhe hon
  nhieu so voi PCM tho (176 KB/s) hay MP3 passthrough (~16-24 KB/s).
- WROOM reserve Opus decoder state truoc khi Bluetooth chiem heap. Bai test
  MP3 local giai phong state va PCM scratch nay; luc khoi phuc, decoder state
  va scratch duoc cap phat truoc ring/pending queue/task de giam phan manh heap.
- Opus decoder worker dung stack 12 KB; PCM ring la 12 KB va pending queue toi
  da 16 frame (fallback 8) de can bang bo dem audio voi block 4 KB cua A2DP.
- Pause/resume hoat dong cho stream Opus: WROOM van decode Opus de giu dong
  bo decoder nhung bo PCM (A2DP phat im lang).
- Frame cuoi <20 ms duoc pad zero -> am thanh tron.
