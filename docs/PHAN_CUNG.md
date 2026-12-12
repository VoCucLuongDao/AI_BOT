# Phần cứng & kết nối chân

Toàn bộ GPIO và tham số board nằm ở **một file duy nhất**:
`src/boards/common/config.h`. Việc khởi tạo codec nằm ở
`src/boards/common/board.cc` (`XiaozhiAIIoTEs3n28p::GetAudioCodec`).

> Board logic: **Xiaozhi AI IoT Vietnam ES3N28P**, MCU **ESP32-S3 N16R8**
> (16 MB flash, 8 MB PSRAM octal). Board công suất/Bluetooth là **ESP32-WROOM**
> chạy firmware riêng, giao tiếp với S3 qua **một bus SPI full-duplex** (Opus + lệnh/status).

---

## 1. Bảng chân tổng hợp

### 1.1 Âm thanh I2S — hai bus độc lập

Firmware dùng **hai I2S riêng**: `I2S_NUM_0` (RX) cho INMP441 và `I2S_NUM_1`
(TX) cho MAX98357. Hai chiều chạy **đồng thời**, không tranh clock.

| Tín hiệu | GPIO | Bus | Hằng số trong `config.h` | Ghi chú |
|---|---|---|---|---|
| BCLK mic | **5** | I2S0 RX | `INMP441_I2S_BCLK`, `AUDIO_I2S_GPIO_BCLK` | SCK của INMP441 |
| WS mic | **7** | I2S0 RX | `INMP441_I2S_WS`, `AUDIO_I2S_GPIO_WS` | LRC của INMP441 |
| DIN mic | **6** | I2S0 RX | `INMP441_I2S_DIN`, `AUDIO_I2S_GPIO_DIN` | SD của INMP441 |
| BCLK loa | **38** | I2S1 TX | `MAX98357_I2S_BCLK` | BCLK của MAX98357 |
| WS loa | **39** | I2S1 TX | `MAX98357_I2S_WS` | LRC của MAX98357 |
| DOUT loa | **40** | I2S1 TX | `MAX98357_I2S_DOUT`, `AUDIO_I2S_GPIO_DOUT` | DIN của MAX98357 |
| MCLK | 4 | — | `AUDIO_I2S_GPIO_MCLK` | **Khai báo nhưng không dùng** (`I2S_GPIO_UNUSED`) |
| PA / SD_MODE | **1** | — | `AUDIO_CODEC_PA_PIN`, `MAX98357_SD_MODE_PIN` | Bật/tắt MAX98357 (active high) |
| GAIN | 48 | — | `MAX98357_GAIN_PIN` | **Khai báo nhưng không điều khiển** trong `board.cc` |
| VDD mic (tuỳ chọn) | 48 | — | `INMP441_VDD_PIN` | **Không dùng** mặc định (`mic_vdd = NC`) |

> **Xung đột cần biết:** GPIO48 được định nghĩa cho cả `INMP441_VDD_PIN` và
> `MAX98357_GAIN_PIN`, nhưng cả hai đều không được nối trong `board.cc`.
> Nếu phần cứng thật có nối một trong hai, phải sửa `Pins`/`board.cc` tương ứng.

> **Khai báo trong `board.cc`:** `GetAudioCodec()` truyền
> `.bclk/.ws/.din` cho mic (GPIO5/7/6) và `.spk_bclk/.spk_ws/.spk_dout`
> cho loa (GPIO38/39/40). `SelectableAudioCodec` tạo 2 channel I2S riêng, nên
> **không còn giới hạn "không dùng đồng thời"** của bản bus chung trước đây.

> **JTAG:** GPIO39/40 là MTCK/MTDO mặc định của JTAG (GPIO42 LED cũng là
> MTMS). Nếu cần debug bằng JTAG phần cứng, phải đổi chân hoặc dùng
> USB Serial/JTAG (GPIO19/20). Với sản phẩm headless bình thường, điều này
> không ảnh hưởng.

### 1.2 I2C (dùng chung)

| Tín hiệu | GPIO | Hằng số | Ghi chú |
|---|---|---|---|
| SCL | **15** | `AUDIO_CODEC_I2C_SCL_PIN`, `TOUCH_I2C_SCL_PIN` | I2C0 |
| SDA | **16** | `AUDIO_CODEC_I2C_SDA_PIN`, `TOUCH_I2C_SDA_PIN` | I2C0 |
| Touch RST | **18** | `TOUCH_RST_PIN` | Active low |
| Touch INT | **17** | `TOUCH_INT_PIN` | Input, low khi chạm |
| Touch addr | — | `TOUCH_I2C_ADDR 0x38` | FT6236G |

> Không còn ES8311. Nhánh I2C audio chỉ còn khai báo; bus I2C thực tế dành cho
> cảm ứng (mà cảm ứng cũng không dùng vì LCD đã tắt).

### 1.3 LCD SPI (đã tắt trong firmware)

| Tín hiệu | GPIO | Hằng số | Ghi chú |
|---|---|---|---|
| SCK | 12 | `DISPLAY_SCK_PIN` | SPI3 |
| MOSI | 11 | `DISPLAY_MOSI_PIN` | |
| MISO | 13 | `DISPLAY_MIS0_PIN` | Tên macro có lỗi chính tả `MIS0` |
| CS | 10 | `DISPLAY_CS_PIN` | |
| DC | 46 | `DISPLAY_DC_PIN` | |
| RST | NC | `DISPLAY_RST_PIN` | Không nối |
| Backlight | 45 | `DISPLAY_BACKLIGHT_PIN` | |
| SPI clock | — | `DISPLAY_SPI_SCLK_HZ 80 MHz` | |
| Panel | — | ILI9341 240×320, rotation 270 | |

`LCD_DISPLAY_ENABLED = 0` → `GetDisplay()` trả `NoDisplay`; toàn bộ stack
LCD/LVGL/touch bị loại khỏi build. Các chân trên **không được khởi tạo**.

### 1.4 Nút, LED, nguồn

| Chức năng | GPIO | Hằng số | Ghi chú |
|---|---|---|---|
| Nút BOOT | **0** | `BOOT_BUTTON_GPIO` | Strapping; click = chat, 5 click = xoá WiFi |
| LED built-in | **42** | `BUILTIN_LED_GPIO` | `SingleLed` + `LampController` |
| Charging detect | NC | `CHARGING_DETECTION_GPIO` | Không nối → luôn coi như không sạc |
| Battery ADC | **9** | `ADC_CHANNEL_BATTERY = ADC_CHANNEL_8` | ADC1 channel 8; cần chia áp ngoài |
| Nhiệt độ chip | — | `temperature_sensor` | Đọc nội bộ ESP32-S3 |

### 1.5 Nguồn / power save

| Tham số | Giá trị | Nguồn |
|---|---|---|
| Sleep sau không hoạt động | 30 phút | `SECONDS_TO_SLEEP_MODE` |
| Shutdown (deep sleep) | 2 giờ | `SECONDS_TO_SHUTDOWN` |
| Sạc → tắt power save | `PowerManager::OnChargingStatusChanged` | `board.cc` |

### 1.6 Link S3 ↔ WROOM (một bus SPI full-duplex)

Chân khai báo trong `src/link/bt_link_protocol.h` (canonical), dùng bởi
`BtLink` trên S3; WROOM dùng bản sao `src/bt/bt_link_protocol.h`. Không còn
kênh UART giữa hai board: mọi lệnh/status/heartbeat và Opus đều đi chung bus
SPI này.

| Tín hiệu | S3 GPIO | WROOM GPIO | Hằng số | Ghi chú |
|---|---|---|---|---|
| SPI SCK | **15** | **34** | `BT_LINK_S3_SPI_SCK_PIN` / `BT_LINK_WROOM_SPI_SCK_PIN` | S3 master `SPI2_HOST`, WROOM slave `SPI2_HOST`, mode 1, 5 MHz (WROOM GPIO34 input-only) |
| SPI MOSI | **16** | **35** | `BT_LINK_S3_SPI_MOSI_PIN` / `BT_LINK_WROOM_SPI_MOSI_PIN` | S3 → WROOM (WROOM GPIO35 input-only) |
| SPI MISO | **17** | **32** | `BT_LINK_S3_SPI_MISO_PIN` / `BT_LINK_WROOM_SPI_MISO_PIN` | WROOM → S3 (WROOM GPIO32 output) |
| SPI CS | **18** | **33** | `BT_LINK_S3_SPI_CS_PIN` / `BT_LINK_WROOM_SPI_CS_PIN` | S3 điều khiển |
| SPI READY | **8** (input) | **25** (output) | `BT_LINK_S3_SPI_READY_PIN` / `BT_LINK_WROOM_SPI_READY_PIN` | WROOM kéo cao khi đã arm DMA full-duplex |

> Mỗi transaction SPI trao đổi **524 byte mỗi chiều cùng lúc**: MOSI là frame
> S3→WROOM, MISO là STATUS hoặc HEARTBEAT filler của WROOM. UART console WROOM
> vẫn ở UART1 GPIO16/17 (115200), tách biệt hoàn toàn với link SPI.
>
> Trên S3, GPIO15/16/17/18 chỉ còn là macro I2C/touch trong `config.h` (LCD/touch
> đã tắt, không khởi tạo driver I2C) nên dùng được cho SPI; nếu phần cứng có gắn
> màn hình cảm ứng thì không dùng các chân này. Trên WROOM, GPIO34/35 chỉ đi vào
> (input-only), nên chỉ dùng cho SCK/MOSI; MISO bắt buộc ở GPIO32/33 và READY
> phải là chân output như GPIO25.

---

## 2. Sơ đồ nối INMP441

```mermaid
flowchart LR
    subgraph MIC["INMP441"]
        VDD["VDD 3V3"]
        GND["GND"]
        LRC["L/R  (WS)"]
        BCLK["SCK  (BCLK)"]
        SD["SD   (DATA)"]
    end
    S3["ESP32-S3"]
    VDD -->|"3V3 (hoặc GPIO48 qua load switch nếu có)"| S3
    GND -->|"GND"| S3
    BCLK -->|"GPIO5"| S3
    LRC -->|"GPIO7"| S3
    SD -->|"GPIO6"| S3
    LRPIN["Chân L/R"] -->|"GND = kênh trái<br/>VDD = kênh phải"| MIC
```

Lưu ý từ code:

- INMP441 xuất **24-bit trong slot 32-bit**, stereo slot; firmware tự dò
  kênh nào có tín hiệu AC (`score L/R`) rồi chọn kênh đó. Vì vậy chân **L/R**
  phải được nối cố định GND hoặc VDD — **không để floating** (kênh còn lại
  nhiễu full-scale hoặc treo DC).
- Firmware bật band-pass (~200 Hz–4 kHz), noise gate và **AGC** (trần gain
  **+15 dB**). Nói gần bị méo: hạ trần `input_gain_`; tín hiệu quá yếu/ồn:
  chỉnh `kAgcTarget`, `kNgOpen`, `kNgClose`, `kNgFloor` trong
  `selectable_audio_codec.cc/.h`.
- Nếu dùng VDD control qua GPIO48, phải khai báo `pins.mic_vdd` trong
  `GetAudioCodec()`; mặc định là `GPIO_NUM_NC`.

---

## 3. Sơ đồ nối MAX98357

```mermaid
flowchart LR
    subgraph AMP["MAX98357"]
        VIN["VIN 5V"]
        GND["GND"]
        BCLK["BCLK"]
        LRC["LRC  (WS)"]
        DIN["DIN"]
        SD["SD / EN"]
        GAIN["GAIN"]
        OUT["OUT+ / OUT-"]
    end
    S3["ESP32-S3"]
    VIN -->|"5V"| S3
    GND -->|"GND chung"| S3
    BCLK -->|"GPIO38"| S3
    LRC -->|"GPIO39"| S3
    DIN -->|"GPIO40"| S3
    SD -->|"GPIO1 (active high)"| S3
    GAIN -.->|"GPIO48 — không điều khiển"| S3
    OUT --> SPK(("Loa 4Ω / 8Ω"))
```

Lưu ý:

- Bus loa là **I2S1 TX độc lập** (GPIO38/39/40), không dùng chung clock với mic.
- `SD_MODE` (GPIO1) được firmware đặt **high** khi `output_enabled` và
  output type là `kMax98357`; low để tắt amp.
- `GAIN` để cứng bằng điện trở ngoài; GPIO48 không được cấu hình.
- MAX98357 nhận **stereo 32-bit slot**, firmware nhân đôi mono thành 2 kênh.

> **Mic và loa chạy đồng thời:** vì đã tách bus, có thể vừa thu INMP441 vừa
> phát MAX98357. Chỉ cần đảm bảo **GND chung** và không cấp 5 V vào GPIO.
> Nếu phần cứng cũ đang nối BCLK/WS của amp vào GPIO5/7, phải đổi dây sang
> GPIO38/39 (hoặc sửa `config.h` cho khớp thực tế).

---

## 4. Kiến trúc phần cứng hai board

```mermaid
flowchart LR
    subgraph S3["ESP32-S3 N16R8"]
        MIC["INMP441<br/>I2S0 RX"]
        AMP["MAX98357<br/>(tuỳ chọn)"]
        WIFI["Wi-Fi APSTA"]
    end
    subgraph WROOM["ESP32-WROOM"]
        BT["A2DP sink"]
    end
    MIC -->|"I2S0 RX<br/>GPIO5/7/6"| S3
    S3 -->|"I2S1 TX<br/>GPIO38/39/40"| AMP
    S3 <-->|"SPI full-duplex: SCK15/MOSI16/MISO17/CS18/READY8"| WROOM
    WROOM -->|"Bluetooth"| SPK(("Loa Bluetooth"))
```

- S3 **không** có Bluetooth audio; nó chỉ Wi-Fi (STA cho AI server + SoftAP
  `AI_BOT` cho điện thoại mở web UI).
- WROOM nhận Opus và lệnh qua MOSI, gửi status qua MISO trên cùng bus SPI, giải mã và phát A2DP.
  WROOM **không còn dùng Wi-Fi**.
- AP và STA của S3 chạy đồng thời; AP dùng chung radio/kênh với STA.

---

## 5. Checklist cắm dây

1. **Nguồn:** S3 và WROOM/amp dùng **GND chung**; MAX98357 VIN theo module
   (5 V nếu loa 4 Ω công suất lớn).
2. **INMP441:** VDD 3V3, GND, SCK→GPIO5, WS→GPIO7, SD→GPIO6, L/R nối cố định.
3. **MAX98357:** BCLK→GPIO38, LRC→GPIO39, DIN→GPIO40, SD→GPIO1 (GND chung với S3).
4. **Không cấp 5 V vào chân GPIO** (S3 chỉ 3V3).
5. **Link S3 ↔ WROOM:** nối SPI SCK S3 GPIO15 ↔ WROOM GPIO34, MOSI GPIO16 ↔
   GPIO35, MISO GPIO17 ↔ GPIO32, CS S3 GPIO18 ↔ WROOM GPIO33, READY S3 GPIO8 ↔
   WROOM GPIO25, và **GND chung**. Không cần dây UART giữa hai board (UART
   console WROOM GPIO16/17 chỉ dùng để nạp/gõ lệnh local).
6. **Nút BOOT** nối GPIO0 → GND (có pull-up nội bộ); nhấn 5 lần để xoá WiFi.
7. **LED** GPIO42 qua trở hạn dòng.
8. **Pin battery** (nếu dùng): chia áp về **GPIO9**, không vượt 3,3 V.
9. **LCD/touch** không cần đấu vì firmware headless.

---

## 6. Bảng tra nhanh theo chức năng

| Muốn đổi… | Sửa ở |
|---|---|
| Chân mic/amp | `config.h` + `board.cc::GetAudioCodec()` |
| Chân LED/nút | `config.h` (`BUILTIN_LED_GPIO`, `BOOT_BUTTON_GPIO`) |
| Chân/tốc độ SPI tới WROOM | `src/link/bt_link_protocol.h` (copy sang WROOM) |
| Chân pin/nhiệt | `power_manager.h`, `power_manager.cc` |
| Sample rate | `config.h` (`AUDIO_INPUT/OUTPUT_SAMPLE_RATE`) |
| Bật lại LCD | `config.h` (`LCD_DISPLAY_ENABLED`) + thêm display driver |
| Gain/noise gate mic | `selectable_audio_codec.cc` |
| Âm lượng amp | `AudioCodec::SetOutputVolume()` / MCP `set_volume` |
