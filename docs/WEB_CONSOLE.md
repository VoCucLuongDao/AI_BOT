# Web Console — giao diện headless (tiếng Việt)

Thay thế hoàn toàn UART console cũ (`src/uart_console.cc`, `src/console/` đã xóa).
Toàn bộ cấu hình và giao tiếp nằm trên một trang web nhúng sẵn trong firmware.

## Truy cập

1. Bật thiết bị → ESP32-S3 phát SoftAP **`AI_BOT`** (pass `123456789`).
2. Điện thoại/PC kết nối AP đó → mở **http://192.168.4.1**.
   Cũng có thể vào bằng **http://ai_bot.local** (`http://aibot.local`): mDNS
   (`src/mdns/ai_bot_mdns.cc`) cộng thêm **DNS nội bộ trên cổng UDP 53**
   (`src/mdns/ai_bot_dns.cc`). DHCP của AP cấp `192.168.4.1` làm DNS server
   nên tên miền vẫn phân giải được cả khi máy khách tắt/không hỗ trợ mDNS
   (Windows firewall chặn UDP 5353, Chrome “secure DNS”, Android cũ).
   Nếu vẫn không vào được bằng tên: dùng IP, hoặc kiểm tra
   `nslookup ai_bot.local 192.168.4.1` (phải trả `192.168.4.1`).
3. Web truy cập được từ **cả AP và STA**: `GuardApOnly` hiện chỉ giữ tên
   (luôn trả `ESP_OK`, không auth) nên từ mạng router vẫn mở được
   `http://ai_bot.local` — mDNS trả A record theo IP của đúng interface nhận
   query (AP → 192.168.4.1, STA → IP router). AP cho phép tối đa 4 client:
   WROOM + các thiết bị xem web. Route `/ota`, `/assets` dùng chung httpd.

## Kiến trúc module (`src/web/`)

| File | Vai trò |
|---|---|
| `web_console.{h,cc}` | Ring buffer 200 dòng (mutex) + heap watchdog. API: `Notify`, `AiReply`, `UserText`, `Wroom`, `Snapshot`. Mọi dòng cũng mirror ra `ESP_LOG` nên `pio device monitor` vẫn xem được. |
| `web_server.{h,cc}` | httpd :80 + route `/` và `/api/*`. Gọi `BtLink::Start()` (SoftAP + TCP :3333) và `OtaServer::Attach()` để share chung httpd với OTA/assets. |
| `mdns/ai_bot_mdns.{h,cc}` | `mdns_init` + hostname `ai_bot` (`_http._tcp` port 80). Lỗi `mdns_service_add` chỉ WARN, hostname vẫn chạy. |
| `mdns/ai_bot_dns.{h,cc}` | DNS nội bộ UDP :53 của AP: `ai_bot.local` / `aibot.local` / tên không `.local` → IP AP (192.168.4.1), tên khác → NXDOMAIN. Cứu các máy khách không dùng được mDNS. |
| `index.html` | Single-file UI (vanilla JS, nhúng qua `EMBED_FILES`). Bố cục 2 cột đều nhau (chat | INPUT–OUTPUT–CAI DAT), panel TRANG THAI nằm dưới. Nguồn dữ liệu **chính là SSE `/api/events`**; `GET /api/state` chỉ poll **10 s/lần** làm fallback khi EventSource bị chặn/rớt (trước đây poll 2 s, vừa nặng httpd vừa làm nút đang bấm bị vẽ lại). |

`web_server::Start()` được gọi trong `Application::Start()` **sau**
`board.StartNetwork()` (lwIP/netif phải sẵn sàng trước `httpd_start` và `mdns_init`)
— web sẵn sàng ngay cả khi STA chưa có IP vì AP `AI_BOT` đã bật.

## Bố cục (lấp đầy màn hình, giữ nguyên tỷ lệ khi zoom)

```css
html,body{height:100%}
body{display:flex;flex-direction:column;height:100%;overflow:hidden;max-width:1600px;margin:0 auto}
.main-grid{grid-template-columns:minmax(0,1fr) minmax(0,1fr);flex:1 1 auto;min-height:0}
.right-col{grid-template-rows:max-content max-content minmax(200px,1fr);
           overflow-y:auto;overscroll-behavior:contain}
@media(max-height:820px){ ...thu gọn padding + waveform... }
@media(max-width:600px){ ...xếp dọc, trang cuộn... }
```

- `body` là **flex column cao đúng 100 % viewport, `overflow:hidden`** → trang
  **không bao giờ dài ra**; panel TRẠNG THÁI luôn nằm trong màn hình.
- Nội dung vượt chỗ còn lại (cửa sổ thấp, zoom lớn) thì **cột phải tự cuộn**
  (`overflow-y:auto`), không cắt nội dung và cũng không đẩy trang dài ra.
- `.main-grid{min-height:0}` cần cho grid co đúng trong flex; còn các card thì
  giữ `max-content` nên **không bị bóp nhỏ** dưới kích thước nội dung (đây là
  lỗi cũ làm `#audio-viz`/danh sách WiFi-BLE bị cắt cụt).
- Nội dung tối đa 1600 px, canh giữa → màn hình siêu rộng không bị kéo mờ.
- Hai cột **bằng nhau tuyệt đối** (`1fr 1fr`, không dùng `%` cứng) → tỷ lệ
  1:1 giữ nguyên khi zoom trình duyệt hay đổi kích thước cửa sổ.
  `minmax(0,1fr)` để nội dung dài (tên WiFi/BLE, log) không kéo lệch cột.
- Cột phải: INPUT/OUTPUT dùng `max-content` (cao đúng nội dung, không kéo dãn
  cho rỗng), card CAI DAT dùng `minmax(200px,1fr)` (nhận phần cao còn lại, tối
  thiểu 200 px để vẫn bấm được; panel bên trong tự cuộn).
- `@media(max-height:820px)` (1366×768 hoặc khi zoom): giảm padding card
  12→9 px, gap status 12→8 px, waveform 100→64 px → cột phải chỉ phải cuộn
  ~47 px thay vì ~90 px.
- `@media(max-height:520px)`: cửa sổ quá thấp để nhét đủ mọi thứ → trả lại
  thanh cuộn cho **cả trang** (`body{height:auto;overflow:auto}`) để không mất
  ô nhập chat.
- Chỉ xuống 1 cột khi viewport **thật sự** hẹp (≤ 600 px, tức điện thoại dọc);
  trước đây breakpoint là 1200 px nên chỉ cần zoom ~125 % trên desktop là
  layout nhảy sang 1 cột.
- Màn hình dọc (≤ 600 px): `html,body{height:auto}`, trang cao theo nội dung;
  card chat có chiều cao `65vh` (tối đa 560 px, tối thiểu 320 px), còn
  `#chat` cuộn bên trong card với momentum scrolling/overscroll containment.
  Tin nhắn mới chỉ tự cuộn xuống nếu người dùng đang ở gần cuối; nút **Xóa chat**
  xóa phần đang hiển thị trên trình duyệt, không xóa log trên firmware.
- Thanh cuộn theo theme tối (`scrollbar-color` + `::-webkit-scrollbar`) để
  không bị vệt trắng chói.

Đo bằng iframe (mock backend): **1366×768** trang cao đúng 768 px (không cuộn
trang), cột phải cuộn 47 px; **1920×1080 / 2560×1440** không thanh cuộn nào
(card CAI DAT 383/743 px); **400×611** xếp dọc, trang cuộn bình thường. Trang
chỉ dài ra khi cửa sổ thấp dưới 520 px (màn hình không đủ chỗ cho header +
status + ô nhập chat).

## INPUT / OUTPUT trên trang

| Vị trí | Điều khiển | Backend |
|---|---|---|
| INPUT | **Bat mic / Tat mic** | `POST /api/mic {enabled}` — bật/tắt mic voice (không tắt TTS, không ảnh hưởng text chat) |
| INPUT | **Test mic** | `POST /api/mic/test {enabled}` — loopback cục bộ, không gửi AI; nhạc pause, radio live dừng |
| INPUT | Waveform | `GET /api/mic/signal` mỗi 100 ms, chỉ khi `mic.enabled || mic.test` |
| OUTPUT | **BLE Device / Loa / Không xuất âm thanh** | `POST /api/audio {output}` (`ble`→`wroom`, `spk`, `none`) |
| OUTPUT | Danh sách BLE đã lưu | `ble.saved[]` trong `/api/state` |
| OUTPUT | Pause / Resume / Stop / Test device / Disconnect + Volume | `POST /api/wroom {cmd}` (`pause`, `resume`, `stop`, `test-mp3`, `disconnect`, `vol N`) |

- **Không còn nút "Media ON/OFF"**: backend cũ có `/api/media` (`SetMediaEnabled`) để mở
  toàn bộ đường âm thanh; bản hiện tại thay bằng `/api/mic` (chỉ mic) — text chat và TTS
  hoạt động độc lập với mic, nên bật/tắt mic không còn chặn chat như trước.
- Khối điều khiển WROOM **chỉ bật khi A2DP thật sự kết nối** (`bt.a2dp`) và output đang là
  BLE; nếu chưa có loa, `#wroom-note` hiện "Chua ket noi loa - chon thiet bi trong CAI DAT > BLE."
  và toàn bộ nút/volume bị `disabled`.
- Nút **Connect** gọi `bleconnect()`: nút của đúng thiết bị đó hiện **"Dang ket noi..."** và
  bị khoá, các nút Connect khác cũng khoá, cho tới khi `/api/state` báo `bt.a2dp=true`
  (thành công), WROOM báo `cm02-event:connect-failed` (`ble.pending=false`), hoặc hết
  `BLE_CONNECT_TIMEOUT_MS` = 75 s. Backend trả `ok` ngay khi đã gửi lệnh sang WROOM nên
  **không** được reset nút theo phản hồi HTTP (trước đây nút trở lại "Connect" tức thì).
  75 s = 4 lần page của WROOM (10 + 10 + 10 + 20 s) + 3 s nghỉ + AVDTP; bản 40 s trước
  đây báo "thất bại" đúng lúc lần page thứ 4 vừa kết nối xong (WROOM đã lên A2DP thật).
- Nút **Disconnect** trong OUTPUT đi qua `bledisconnect()`: khoá nút bằng
  `wroomDisconnectPending` (có **watchdog 12 s**, và `api()` có timeout 15 s nên fetch treo
  không giữ cờ mãi), chờ `bt.a2dp=false` tối đa 8 s rồi luôn mở khoá.
  Trước đây `lastBleSig` không chứa cờ này nên khi A2DP đã tắt, chữ ký dữ liệu không đổi →
  `renderBleSaved()` không chạy lại → nút Connect bị mờ vĩnh viễn cho tới khi tải lại trang.
- Khi TCP WROOM rớt (loa tắt nguồn/WROOM reboot), `BtLink` đặt lại `g_a2dp_connected=false`
  và xoá `a2dp_name` → `/api/state` báo `bt.a2dp=false`, danh sách hiện **Connect** thay vì
  một nút **Disconnect** cho link đã chết (bấm vào chỉ nhận 503).
- `syncAudio()` chỉ **phản ánh** `audio.output` từ `/api/state`; bấm nút mới POST, nên
  vòng poll/SSE không tạo vòng lặp cấu hình.

## API

| Route | Body | Tác dụng |
|---|---|---|
| `GET /` | — | Trang UI. Trả `ETag` = FNV-1a của `index.html` nhúng + `Cache-Control: no-cache`: trình duyệt luôn revalidate, firmware mới → hash đổi → tải trang mới (trước đây `immutable, max-age=86400` khiến browser giữ UI cũ cả ngày sau khi nạp bản sửa lỗi) |
| `GET /api/state` | — | Snapshot: `ok`, device_state, `ai_ready`, `uptime` (giây), `heap`/`psram` (KB), `wifi` (`connected`, `ssid`, `ip`, `rssi`, `saved[]`), ap, `mdns` (`hostname`), audio path, mic (`enabled`, `active`, `test`, `type`), bt (`a2dp`, `a2dp_name`), ble (`saved[]`), pcm_stream, chat (120 dòng cuối) |
| `GET /api/events` | — | **SSE stream** (text/event-stream): `event: state` = full state JSON khi state đổi hoặc mỗi 5s; `event: line` = từng dòng chat mới `{r,t,ts}`; comment `:ka` heartbeat 10s. Chạy trong task riêng (`web_sse`) qua `httpd_req_async_handler_begin/complete` vì httpd single-threaded — handler trả về ngay, không block API khác. |
| `POST /api/chat` | `{text}` | Gui text turn khi WiFi/AI san sang; mic co the bat, audio TTS van theo output da chon |
| `POST /api/mic` | `{enabled}` | Bat/tat microphone voice input; khong tat loa/TTS va khong anh huong text chat |
| `POST /api/mic/test` | `{enabled}` | Mic loopback cuc bo, khong gui len AI; nhac tam pause va radio live dung trong luc test |
| `GET /api/mic/signal` | — | Cac sample mic da qua band-pass/noise gate de ve waveform |
| `POST /api/wifi/scan` | `{}` | Quét AP (`Suspend`/`Resume` WifiStation, ~3s block) |
| `POST /api/wifi` | `{ssid,password}` | Lưu NVS + reboot |
| `POST /api/wifi/try` | `{ssid,password,save}` hoặc `{ssid,use_saved:true}` | `WifiStation::TryConnect` (~12s block, không reboot); `save:true` + connect OK → ghi `SsidManager` luôn. `use_saved:true` → lấy password của `ssid` trong `SsidManager` (404 nếu chưa lưu) để UI kết nối 1 chạm |
| `POST /api/wifi/disconnect` | `{}` | Ngắt STA (`Suspend()` + `esp_wifi_disconnect()`, đặt cờ `manual_disconnect` để không tự nối lại); AP vẫn chạy |
| `POST /api/wifi/remove` | `{ssid}` | Xoá 1 SSID khỏi `SsidManager` (404 nếu không có), không reboot |
| `POST /api/wifi/clear` | `{}` | Xóa WiFi đã lưu + reboot |
| `POST /api/ble/connect` | `{name,arg?}` | Gửi `connect <arg\|name>` sang WROOM; không cần mật khẩu. Khi WROOM báo `A2DP_CONNECTED` (kèm ` | peer=<tên>`), S3 lưu tên thiết bị vừa kết nối vào BLE list (NVS `ble`) — ưu tiên tên trong `pending`, nếu không có thì dùng tên WROOM báo (auto-reconnect / kết nối từ phía điện thoại) |
| `POST /api/ble/scan` | `{}` | Gửi `scan` sang WROOM (~13 s); kết quả WROOM in ra được UI bắt từ dòng chat `r:"wroom"` (`  N) [audio] <tên> <MAC> rssi <dBm>`). WROOM in `cm02-event:devices-ready` (hoặc `devices-empty`) khi quét xong → UI kết thúc trạng thái "Dang quet..." ngay; fallback timeout 55 s |
| `POST /api/ble/disconnect` | `{}` | Gửi `disconnect` sang WROOM (ngắt A2DP). UI khoá nút (`wroomDisconnectPending`) tới khi `/api/state` báo `bt.a2dp=false`, tối đa 8 s; watchdog 12 s + `api()` timeout 15 s đảm bảo nút luôn mở lại được |
| `POST /api/ble/remove` | `{name}` | Xóa khỏi BLE list |
| `POST /api/ble/clear` | `{}` | Xóa toàn bộ BLE list |
| `POST /api/audio` | `{input?,output?}` | `uart|mic|es8311` / `uart|wroom|spk|es8311`. UI chỉ gửi `output` (`ble`→`wroom`) khi bấm nút OUTPUT; giá trị trả về (`input`,`output`) được `syncAudio()` phản ánh lại UI, không POST vòng lặp |
| `POST /api/wroom` | `{cmd}` | Forward lệnh sang WROOM qua TCP :3333; tự `S3PcmStreamer::Stop()` khi cần; từ chối số đơn |
| `POST /api/reboot` | `{}` | Reboot |
| `GET /ota`, `/assets` (+ `_upload`) | — | OTA/assets UI — share httpd với web |

## Hai chế độ hiển thị của panel WiFi (STA)

Panel WiFi chỉ hiện **một** danh sách tại một thời điểm (`wifiView` =
`'saved' | 'scan'`):

| Trạng thái | Hiện gì |
|---|---|
| Mở trang / chọn `WiFi (STA)` trong dropdown `set-nav` | **Danh sách WiFi đã lưu** (nút Connect + `x` để xoá). Không có ô mật khẩu. |
| Bấm **Quét WiFi** | Ẩn danh sách đã lưu, hiện **chỉ kết quả quét**; nút **WiFi da luu** xuất hiện để quay lại. Ô mật khẩu cũng bị đóng. |
| Bấm **Connect** ở kết quả quét (mạng **chưa** lưu) | Mở ô nhập mật khẩu + `Ket noi & Luu` / `Huy`. |
| Bấm **Connect** ở mạng **đã** lưu | Kết nối 1 chạm bằng mật khẩu trong NVS (`use_saved`), không hỏi mật khẩu. Chỉ khi thất bại mới mở ô nhập lại. |
| Bấm **Huy** hoặc **WiFi da luu** | Đóng ô mật khẩu và quay về danh sách đã lưu. |

Khi mở trang, panel đang chọn trong `set-nav` (mặc định **WiFi (STA)**) được bật
`.on` ngay — trước đây không panel nào có `.on` nên cả khu CAI DAT trống trơn
(mất luôn nút **Quét WiFi** và danh sách đã lưu).

`renderSavedWifi()` / `renderScanWifi()` tự bỏ qua nếu không đúng chế độ, và
`updateState()` chỉ vẽ lại danh sách WiFi/BLE khi chữ ký dữ liệu đổi
(`lastWifiSig` / `lastBleSig`) — nhờ vậy SSE `state` (và poll dự phòng 10 s)
không phá nút đang bấm ("Dang ket noi...") hay ô mật khẩu đang mở.

## Quản lý thiết bị BLE

Danh sách chia làm 2 chỗ đúng theo bố cục UI:

| Vị trí | Nội dung |
|---|---|
| **OUTPUT → BLE Device** (`#ble-saved-list`) | Những thiết bị **đã từng kết nối A2DP thành công** (NVS `ble`) — nút Connect/Disconnect + `x` để xóa từng thiết bị. |
| **CAI DAT HE THONG → BLE** (`#ble-scan-result`) | Nút **Quét BT** (gửi `scan` sang WROOM ~13 s) và kết quả quét. Bấm **Connect** ở đây là gửi `connect <số thứ tự>`; thiết bị chỉ được lưu khi A2DP báo kết nối thành công. |

- Kết quả quét **không** được parse từ JSON mà đọc từ dòng chat WROOM in ra
  (`  0) [audio    ] HP 802   00:c8:96:ae:53:59 rssi -50`) —
  `handleBleScanReply()` bắt `index/tên/MAC/rssi`, nên tên có dấu cách vẫn đúng.
- Kết thúc quét do **WROOM báo**, không đoán theo thời gian: dòng
  `cm02-event:devices-ready` / `cm02-event:devices-empty` → `finishBleScan()`
  bật lại nút và in "Quet xong: N thiet bi". Timeout 55 s chỉ là lưới an toàn
  khi TCP WROOM rớt giữa lúc quét (trước đây UI phải chờ đủ 13 s rồi tự đoán).
- **Connect** (`bleconnect()`): đặt `bleConnectPendingName`, vẽ lại danh sách để đúng dòng
  đó hiện "Dang ket noi..." (disabled) và mọi nút Connect khác bị khoá; sau đó poll
  `/api/state` mỗi 700 ms tới khi `bt.a2dp=true` (thành công), `ble.pending=false`
  (WROOM báo `cm02-event:connect-failed`) hoặc hết 75 s. Khi đang kết nối ở view
  **CAI DAT > BLE** thì ở lại view đó (thiết bị mới chưa có trong `ble.saved`), chỉ
  chuyển sang danh sách đã lưu khi kết nối xong.
- **Disconnect** (`bledisconnect()`) khoá nút bằng `wroomDisconnectPending` và
  poll `/api/state` mỗi 700 ms tới khi `bt.a2dp=false` (tối đa 8 s) — nhờ vậy
  danh sách BLE không nhảy về "Connect" trước khi WROOM thật sự ngắt.
  Cờ này **luôn** được mở lại: có watchdog 12 s (WROOM im lặng/loa đã tắt) và
  `api()` có timeout 15 s (fetch không treo vô hạn). `lastBleSig` có chứa
  `wroomDisconnectPending` — thiếu nó thì khi `a2dp` đã false, chữ ký không đổi,
  danh sách không được vẽ lại và nút Connect bị mờ vĩnh viễn.
- `parseBleFromWroom()` lấy tên thiết bị đang kết nối từ `| peer=<tên>` trong
  dòng `a2dp: da ket noi`, và `/api/state` trả `bt.a2dp_name` để tô đậm đúng
  dòng trong danh sách.
- Không có mật khẩu/BLE pairing trên web; **Xóa tất cả BLE** nằm trong mục
  **Hệ thống**.
- Quét khi A2DP đang kết nối sẽ giữ nguyên kết nối (audio có thể gián đoạn ngắn);
  không cần ngắt rồi kết nối lại loa.

## Đổi Wi-Fi: mất kết nối tạm thời & "Failed to fetch"

ESP32 chỉ có 1 radio: khi STA bắt đầu kết nối router mới, **SoftAP `AI_BOT`
buộc phải nhảy sang kênh (channel) của router đó**. Điện thoại/PC đang xem web
bị rớt khỏi AP 1–2 giây đúng lúc trình duyệt còn đang chờ HTTP response của
`/api/wifi/try` → `fetch()` ném `TypeError: Failed to fetch` **dù ESP32 đã vào
mạng mới thành công**. Đây là hành vi bình thường của chế độ APSTA, không phải
lỗi logic.

Cách UI xử lý (`src/web/index.html`):

- `waitForWifi(ssid)` — chỉ gọi khi `fetch` lỗi **mạng** (`isNetError()`:
  `Failed to fetch` / `Load failed` / `NetworkError` / timeout). Sau 2.5 s cho
  AP ổn định kênh, poll `GET /api/state` mỗi 1 s (tối đa ~12 s) cho tới khi
  `wifi.connected && wifi.ssid === ssid`. Khớp → coi như thành công, **không
  hiện popup lỗi**; `/api/state` trả lời được nhưng sai SSID → báo thất bại
  thật (sai mật khẩu); `/api/state` không trả lời được lần nào → báo "mất kết
  nối tới AI_BOT — mở lại http://192.168.4.1" (điện thoại cũng rớt AP), không
  đổ lỗi sai cho mật khẩu. Phản hồi HTTP đầy đủ với `connected:false` là kết
  luận chắc chắn nên **không** chờ thêm.
- `connectSavedWifi(ssid, btn)` — nút **Connect** của mạng đã lưu (và của AP
  đã lưu trong danh sách quét) gọi thẳng `POST /api/wifi/try` với
  `{ssid, use_saved:true, save:false}`, **không** mở ô nhập mật khẩu. Chỉ khi
  thất bại thật mới `openWifiDetail(ssid)` để user nhập lại.
- Nút **Kết nối & Lưu** (mạng mới) cũng dùng `waitForWifi()` trong nhánh lỗi
  mạng, nên không bao giờ hiện `Failed to fetch` nữa.
- `friendlyWifiError()` đổi lỗi mạng thành thông báo "không kết nối được —
  kiểm tra lại mật khẩu"; lỗi do backend trả về (vd. 404 "không tìm thấy mật
  khẩu đã lưu") được hiện nguyên văn.

### Vì sao đôi khi báo "không kết nối được" dù mật khẩu đúng

Ngay sau khi AP phải đổi kênh (CSA) để theo router mới, lần auth đầu tiên có
thể thất bại tức thì — log Wi-Fi in `wifi:state: auth -> init (0x8a0)` — và
driver **không** tự thử lại. Trước đây `TryConnect()` phải đợi hết timeout 12 s
rồi trả về thất bại, dù lần bấm sau đó kết nối được ngay.

`WifiStation::TryConnect()` giờ tự thử lại: handler `WIFI_EVENT_STA_DISCONNECTED`
thấy `test_connect_` (đang trong một lần thử) thì gọi `esp_wifi_connect()` lại,
tối đa `TEST_CONNECT_MAX_RETRY` = 4 lần. Cờ `test_connect_issued_` bảo đảm chỉ
thử lại sau khi `esp_wifi_connect()` của lần thử hiện tại đã được gọi, nên
event `disconnect` phát ra từ chính `esp_wifi_disconnect()` (trước khi kịp set
config mới) không làm nó nối lại mạng cũ.

Lưu ý: mỗi lần đổi mạng, AP **buộc** phải nhảy sang kênh của router mới (chỉ có
một radio), nên điện thoại đang xem web luôn rớt ~1–2 s. Đó là lý do UI phải
dùng `waitForWifi()` thay vì tin vào một lần `fetch()`.

## Luồng chat AI

- **Text:** `/api/chat` → `SendTextQuery` gửi gói Xiaozhi
  `{"type":"listen","state":"detect","mode":"manual","text":"..."}` →
  server trả `tts` subtitle/audio → `web_console::UserText`/`AiReply` → hiện
  trên khung chat. Đây là giao thức text-injection của Xiaozhi; server hosted
  có thể giới hạn độ dài và trả `alert`. Khi bị từ chối, firmware trở về idle
  và hiện lỗi thay vì kẹt ở trạng thái đang nói.
- **Voice:** bat mic → wake word/nói chuyện bình thường. Co the gui text trong
  luc mic bat; TTS luon di toi output duoc chon.
- **Mic test:** `/api/mic/test` doc mic qua cung bo loc, phat truc tiep toi WROOM
  hoac MAX98357; neu output `none`/BLE chua ket noi thi chi cap nhat waveform.
  Nhac duoc pause va tiep tuc sau test; radio live duoc dung de tranh tron nguon.
- **WROOM:** status text từ `bt_link` → `web_console::Wroom` → role `wroom`.

## Threading

Mỗi API chạy trong httpd task; thay đổi trạng thái đi qua
`Application::Schedule()` (main loop) hoặc API vốn thread-safe
(`BtLink::SendCommand`, `S3PcmStreamer::Stop`, `SetMicEnabled`).
Handler block lâu: `/api/wifi/scan` (~3-4s) và `/api/wifi/try` (~12s) —
`send_wait_timeout` đã nâng lên 15s. `/api/events` (SSE) là ngoại lệ: dùng async handler +
task `web_sse` riêng (stack 6KB, prio 4, tối đa 1 task/client, AP tối đa
4 client). `max_open_sockets` = 12 để SSE + API song song.

## Không mở được `ai_bot.local`

Thứ tự kiểm tra (theo log và theo máy khách):

1. Log boot phải có **cả hai** dòng:
   ```
   I (xxx) ai_bot_mdns: mDNS started: http://ai_bot.local (AP AI_BOT 192.168.4.1)
   I (xxx) ai_bot_dns: DNS noi bo: ai_bot.local/aibot.local -> 192.168.4.1 (AP AI_BOT)
   ```
   - `mDNS start failed: ...` → mDNS không chạy (hiếm; `mdns_init` lỗi bộ nhớ).
     Không sao, DNS nội bộ vẫn phục vụ tên này trên AP.
   - `bind UDP:53 loi errno=...` → cổng 53 đã bị chiếm (phải có server khác
     đang chạy) → sửa xung đột rồi reboot.
2. Máy khách **phải đang nối AP `AI_BOT`**. Từ mạng router (STA) chỉ mDNS
   hoạt động, `192.168.4.1` không định tuyến được.
3. Trên máy khách:
   - Windows: `nslookup ai_bot.local 192.168.4.1` → phải trả `192.168.4.1`.
     Nếu lệnh này đúng mà trình duyệt sai → do "secure DNS" của Chrome/Edge
     (tắt) hoặc proxy hệ thống.
   - Điện thoại: thử `ping ai_bot.local` / mở bằng IP. DNS nội bộ trả lời mọi
     tên khác bằng NXDOMAIN nên tên lạ sẽ báo "không tìm thấy" ngay, không treo.
4. Tên có dấu `_` (`ai_bot`) là hostname không hợp lệ theo RFC 1123; một số
   resolver từ chối. DNS nội bộ của AP trả lời thêm `aibot.local`, `aibot`,
   `ai_bot` (không `.local`) — dùng `http://aibot.local` nếu
   `ai_bot.local` bị từ chối (chỉ trên AP, mDNS chỉ có `ai_bot`).
