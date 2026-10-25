# Hướng dẫn tích hợp Audio I2S (INMP441 Microphone & Max98357 Amplifier)

## Tổng quan

Dự án đã được mở rộng để hỗ trợ nhiều loại audio input/output khác nhau thông qua cấu hình Kconfig:

### Audio Input Types:
- **UART**: Chỉ chat text qua UART, không có audio input
- **INMP441_I2S**: Microphone I2S INMP441 (digital MEMS microphone)
- **ES8311**: Codec ES8311 (mặc định, có sẵn trên board)

### Audio Output Types:
- **UART**: Chỉ chat text qua UART, không có audio output
- **MAX98357_I2S**: Amplifier I2S Max98357 cho loa
- **ESP32_WROOM_BT**: Loa Bluetooth ESP32-WROOM (gửi PCM qua TCP/WiFi)
- **ES8311**: Codec ES8311 (mặc định, có sẵn trên board)

## Cấu hình

### 1. Sửa sdkconfig.defaults

Mở file `sdkconfig.defaults` và chọn cấu hình phù hợp:

```bash
# Ví dụ: INMP441 I2S input + Max98357 I2S output
CONFIG_AUDIO_INPUT_INMP441_I2S=y
CONFIG_AUDIO_OUTPUT_MAX98357_I2S=y

# Ví dụ: UART input (text) + Max98357 I2S output
CONFIG_AUDIO_INPUT_UART=y
CONFIG_AUDIO_OUTPUT_MAX98357_I2S=y

# Ví dụ: INMP441 I2S input + UART output (text response)
CONFIG_AUDIO_INPUT_INMP441_I2S=y
CONFIG_AUDIO_OUTPUT_UART=y
```

### 2. Sửa GPIO Pins trong board config

Mở file `src/boards/xiaozhi-ai-iot-vietnam-es3n28p-lcd-2.8/config.h` và điều chỉnh GPIO pins cho phù hợp với board của bạn:

```c
// INMP441 I2S Microphone GPIO pins
#define INMP441_I2S_BCLK         GPIO_NUM_5  //SCK
#define INMP441_I2S_WS           GPIO_NUM_7  //LRC
#define INMP441_I2S_DIN          GPIO_NUM_6  //SD
#define INMP441_VDD_PIN          GPIO_NUM_48 //VDD power control (optional)

// Max98357 I2S Amplifier GPIO pins
#define MAX98357_I2S_BCLK        GPIO_NUM_5  //BCLK
#define MAX98357_I2S_WS          GPIO_NUM_7  //LRC
#define MAX98357_I2S_DOUT        GPIO_NUM_8  //DIN
#define MAX98357_SD_MODE_PIN     GPIO_NUM_1  //SD_MODE (shutdown control)
#define MAX98357_GAIN_PIN        GPIO_NUM_48 //GAIN (9dB/12dB selection)
```

**Lưu ý**: Các GPIO pins trên chỉ là ví dụ. Hãy điều chỉnh theo sơ đồ board thực tế của bạn.

### 3. Xóa sdkconfig cũ và rebuild

```bash
# Xóa sdkconfig generated
rm sdkconfig.esp32-s3-n16r8-idf

# Build lại
pio run
```

## Luồng xử lý audio khi AI phản hồi

### 1. Nhận audio từ server
- **WebSocket Protocol** nhận audio packet (Opus encoded) từ server
- `application.cc` callback `OnIncomingAudio` nhận packet
- Packet được push vào `audio_decode_queue_`

### 2. Decode audio
- **OpusCodecTask** decode Opus → PCM
- PCM được resample nếu cần
- PCM được push vào `audio_playback_queue_`

### 3. Output audio
- **AudioOutputTask** lấy PCM từ queue
- Gọi `codec_->OutputData()` → `codec_->Write()`
- Codec xử lý PCM và gửi đến output

### 4. Các loại output
- **ES8311**: PCM → I2S → ES8311 → loa
- **Max98357**: PCM → I2S → Max98357 → loa
- **ESP32-WROOM**: PCM → BtLink::SendPcmPacket() → TCP/UDP → WROOM → Bluetooth speaker
- **UART**: Không truyền audio, chỉ text chat

## Codec Classes

### Inmp441AudioCodec
- **File**: `src/audio/codecs/inmp441_audio_codec.h/.cc`
- **Chức năng**: Microphone I2S INMP441 (input only)
- **Thông số**:
  - Sample rate: 24000 Hz (có thể thay đổi)
  - Bit depth: 24-bit trong 32-bit slot
  - Stereo input, downsampled to mono

### Max98357AudioCodec
- **File**: `src/audio/codecs/max98357_audio_codec.h/.cc`
- **Chức năng**: Amplifier I2S Max98357 (output only)
- **Thông số**:
  - Sample rate: 24000 Hz (có thể thay đổi)
  - Bit depth: 16-bit
  - SD_MODE pin để bật/tắt amplifier
  - GAIN pin để điều chỉnh gain (nếu có)

### Inmp441Max98357AudioCodec
- **File**: `src/audio/codecs/inmp441_max98357_audio_codec.h/.cc`
- **Chức năng**: Duplex codec cho INMP441 + Max98357 trên cùng I2S bus
- **Thông số**:
  - Sample rate: 24000 Hz
  - Input: INMP441 (24-bit)
  - Output: Max98357 (16-bit)

### UartAudioCodec
- **File**: `src/audio/codecs/uart_audio_codec.h/.cc`
- **Chức năng**: UART text chat mode (không có audio)
- **Chức năng**:
  - Input: Text qua UART console
  - Output: Text response qua UART console
  - Không truyền audio data

### Esp32WroomAudioCodec
- **File**: `src/audio/codecs/esp32_wroom_audio_codec.h/.cc`
- **Chức năng**: Gửi PCM audio đến ESP32-WROOM qua TCP/WiFi (output only)
- **Thông số**:
  - Input: Không (output only)
  - Output: PCM 16-bit qua BtLink::SendPcmPacket()
  - Sample rate: 24000 Hz (có thể thay đổi)
  - Chunk size: 512 bytes (BT_LINK_PCM_CHUNK_LEN)
  - Protocol: TCP port 3333, UDP port 3334

### Inmp441WroomAudioCodec
- **File**: `src/audio/codecs/inmp441_wroom_audio_codec.h/.cc`
- **Chức năng**: Duplex codec cho INMP441 input + ESP32-WROOM output
- **Thông số**:
  - Input: INMP441 I2S microphone (24-bit)
  - Output: PCM 16-bit qua BtLink::SendPcmPacket()
  - Sample rate: 24000 Hz
  - Chunk size: 512 bytes (BT_LINK_PCM_CHUNK_LEN)
  - Protocol: TCP port 3333, UDP port 3334

## Sơ đồ kết nối

### INMP441 Microphone
```
INMP441    ESP32-S3
-------    -------
VDD   ---> GPIO (VDD control, optional)
GND   ---> GND
SCK   ---> GPIO_NUM_5 (BCLK)
WS    ---> GPIO_NUM_7 (LRC)
SD    ---> GPIO_NUM_6 (DIN)
```

### Max98357 Amplifier
```
Max98357   ESP32-S3     Speaker
--------   -------     -------
VDD    ---> 5V or 3.3V
GND    ---> GND
BCLK   ---> GPIO_NUM_5
LRC    ---> GPIO_NUM_7
DIN    ---> GPIO_NUM_8 (DOUT)
SD_MODE---> GPIO_NUM_1 (optional)
GAIN   ---> GPIO_NUM_48 (optional)
SPK+   ---> Speaker +
SPK-   ---> Speaker -
```

## Debugging

### Kiểm tra codec được khởi tạo

Khi boot, codec sẽ in log message như:
```
I (xxxx) XiaozhiAIIoTEs3n28p: Audio Codec: INMP441 I2S input + Max98357 I2S output
```

### Kiểm tra I2S configuration

Nếu codec không hoạt động, kiểm tra:
1. GPIO pins có đúng không
2. Sample rate có phù hợp không
3. I2S clock có được tạo ra không
4. SD_MODE pin có được bật không (cho Max98357)

### UART mode

Nếu sử dụng UART mode:
1. Kết nối UART console (UART0 hoặc UART1)
2. Sử dụng lệnh UART console để chat text
3. Audio sẽ không được truyền qua I2S

## Ví dụ sử dụng

### Ví dụ 1: INMP441 + Max98357 (Full I2S)

**sdkconfig.defaults**:
```bash
CONFIG_AUDIO_INPUT_INMP441_I2S=y
CONFIG_AUDIO_OUTPUT_MAX98357_I2S=y
```

**config.h**:
```c
#define INMP441_I2S_BCLK         GPIO_NUM_5
#define INMP441_I2S_WS           GPIO_NUM_7
#define INMP441_I2S_DIN          GPIO_NUM_6
#define INMP441_VDD_PIN          GPIO_NUM_48

#define MAX98357_I2S_BCLK        GPIO_NUM_5
#define MAX98357_I2S_WS          GPIO_NUM_7
#define MAX98357_I2S_DOUT        GPIO_NUM_8
#define MAX98357_SD_MODE_PIN     GPIO_NUM_1
#define MAX98357_GAIN_PIN        GPIO_NUM_48
```

### Ví dụ 2: UART Input + Max98357 Output

**sdkconfig.defaults**:
```bash
CONFIG_AUDIO_INPUT_UART=y
CONFIG_AUDIO_OUTPUT_MAX98357_I2S=y
```

**config.h**:
```c
// Chỉ cần config cho Max98357
#define MAX98357_I2S_BCLK        GPIO_NUM_5
#define MAX98357_I2S_WS          GPIO_NUM_7
#define MAX98357_I2S_DOUT        GPIO_NUM_8
#define MAX98357_SD_MODE_PIN     GPIO_NUM_1
#define MAX98357_GAIN_PIN        GPIO_NUM_48
```

### Ví dụ 4: INMP441 + ESP32-WROOM Bluetooth

**sdkconfig.defaults**:
```bash
CONFIG_AUDIO_INPUT_INMP441_I2S=y
CONFIG_AUDIO_OUTPUT_ESP32_WROOM_BT=y
```

**config.h**:
```c
// Chỉ cần config cho INMP441
#define INMP441_I2S_BCLK         GPIO_NUM_5
#define INMP441_I2S_WS           GPIO_NUM_7
#define INMP441_I2S_DIN          GPIO_NUM_6
#define INMP441_VDD_PIN          GPIO_NUM_48
```

**Lưu ý**: ESP32-WROOM cần kết nối WiFi AP "AI_BOT" và nhận PCM qua TCP/UDP.
Codec sẽ tự động gửi PCM_START khi bắt đầu stream và PCM_STOP khi kết thúc.

### Ví dụ 3: INMP441 + UART Output (Text Response)

**sdkconfig.defaults**:
```bash
CONFIG_AUDIO_INPUT_INMP441_I2S=y
CONFIG_AUDIO_OUTPUT_UART=y
```

**config.h**:
```c
// Chỉ cần config cho INMP441
#define INMP441_I2S_BCLK         GPIO_NUM_5
#define INMP441_I2S_WS           GPIO_NUM_7
#define INMP441_I2S_DIN          GPIO_NUM_6
#define INMP441_VDD_PIN          GPIO_NUM_48
```

## Lưu ý về sample rate

### ESP32-WROOM Bluetooth
- WROOM mong đợi PCM 16-bit ở sample rate cụ thể
- Hiện tại sử dụng 24000 Hz (có thể thay đổi)
- PCM được gửi qua TCP port 3333 hoặc UDP port 3334
- Chunk size: 512 bytes (BT_LINK_PCM_CHUNK_LEN)
- Protocol: PCM_START → PCM_DATA (nhiều chunks) → PCM_STOP
- Cần kết nối WiFi AP "AI_BOT" (SSID: AI_BOT, Password: 123456789)

### Max98357 I2S
- Hỗ trợ sample rate 8000-96000 Hz
- Bit depth: 16-bit hoặc 24-bit
- Cần SD_MODE pin để bật amplifier

### INMP441 Microphone
- Sample rate: 16000-48000 Hz
- Bit depth: 24-bit trong 32-bit slot
- Cần VDD pin để cấp nguồn (nếu có)

## Troubleshooting

### Vấn đề: ESP32-WROOM không nhận audio

1. Kiểm tra WROOM đã kết nối WiFi AP "AI_BOT" chưa
2. Kiểm tra TCP port 3333 hoặc UDP port 3334 có mở không
3. Kiểm tra sample rate có phù hợp không (hiện tại 24000 Hz)
4. Kiểm tra PCM format có đúng 16-bit không
5. Kiểm tra chunk size có đúng 512 bytes không

### Vấn đề: Không có audio output

1. Kiểm tra SD_MODE pin của Max98357 có được bật không
2. Kiểm tra I2S clock có được tạo ra không
3. Kiểm tra sample rate có phù hợp không
4. Kiểm tra volume có được set không

### Vấn đề: INMP441 + ESP32-WROOM không hoạt động

1. Kiểm tra codec nào được khởi tạo trong log boot
2. Kiểm tra INMP441 VDD pin có được bật không
3. Kiểm tra I2S clock có được tạo ra không
4. Kiểm tra ESP32-WROOM đã kết nối WiFi AP chưa
5. Kiểm tra TCP/UDP connection có thành công không

### Vấn đề: Không có audio input

1. Kiểm tra VDD pin của INMP441 có được bật không
2. Kiểm tra I2S clock có được tạo ra không
3. Kiểm tra sample rate có phù hợp không
4. Kiểm tra gain có được set không

### Vấn đề: Build failed

1. Kiểm tra CMakeLists.txt đã include codec files chưa
2. Kiểm tra config.h đã định nghĩa GPIO pins chưa
3. Kiểm tra sdkconfig.defaults đã set config đúng chưa

## Lưu ý

- INMP441 là microphone I2S digital, không cần ADC
- Max98357 là amplifier I2S, cần SD_MODE pin để bật
- UART mode chỉ dùng cho text chat, không truyền audio
- ESP32_WROOM_BT mode sử dụng TCP/UDP để gửi PCM audio đến WROOM
- Inmp441WroomAudioCodec là duplex codec cho INMP441 + ESP32-WROOM
- Có thể kết hợp nhiều codec nếu cần (ví dụ: INMP441 + Max98357)

## Support

Nếu gặp vấn đề, hãy:
1. Kiểm tra log boot để xem codec nào được khởi tạo
2. Kiểm tra GPIO pins có đúng không
3. Kiểm tra I2S configuration có đúng không
4. Kiểm tra sample rate có phù hợp không
5. Kiểm tra ESP32-WROOM đã kết nối WiFi AP "AI_BOT" chưa
6. Kiểm tra TCP/UDP connection có thành công không
