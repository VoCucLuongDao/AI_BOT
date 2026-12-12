#ifndef _BOARD_CONFIG_H_
#define _BOARD_CONFIG_H_

#include <driver/gpio.h>

#define AUDIO_INPUT_SAMPLE_RATE  24000
#define AUDIO_OUTPUT_SAMPLE_RATE 24000

// Audio I2S section: INMP441 (mic) va MAX98357 (loa) dung HAI bus rieng.
#define AUDIO_I2S_GPIO_MCLK      GPIO_NUM_4  //MCLK (khong dung)
// Bus mic INMP441 (I2S0 RX)
#define AUDIO_I2S_GPIO_BCLK      GPIO_NUM_5  //SCK  (mic)
#define AUDIO_I2S_GPIO_DIN       GPIO_NUM_6  //DIN  (mic)
#define AUDIO_I2S_GPIO_WS        GPIO_NUM_7  //LRC  (mic)
// Bus loa MAX98357 (I2S1 TX) - tach khoi mic de chay dong thoi
#define AUDIO_I2S_GPIO_DOUT      GPIO_NUM_40 //DOUT (loa)
#define AUDIO_CODEC_PA_PIN       GPIO_NUM_1  //PA / SD_MODE

// INMP441 I2S Microphone GPIO pins (I2S0 RX)
#define INMP441_I2S_BCLK         GPIO_NUM_5  //SCK
#define INMP441_I2S_WS           GPIO_NUM_7  //LRC
#define INMP441_I2S_DIN          GPIO_NUM_6  //SD
#define INMP441_VDD_PIN          GPIO_NUM_48 //VDD power control (optional)

// Max98357 I2S Amplifier GPIO pins (I2S1 TX, doc lap voi mic)
#define MAX98357_I2S_BCLK        GPIO_NUM_38 //BCLK
#define MAX98357_I2S_WS          GPIO_NUM_39 //LRC
#define MAX98357_I2S_DOUT        GPIO_NUM_40 //DIN
#define MAX98357_SD_MODE_PIN     GPIO_NUM_1  //SD_MODE (shutdown control)
#define MAX98357_GAIN_PIN        GPIO_NUM_48 //GAIN (9dB/12dB selection)

// Audio I2C section (khong con ES8311)
#define AUDIO_CODEC_I2C_NUM      I2C_NUM_0
#define AUDIO_CODEC_I2C_SCL_PIN  GPIO_NUM_15
#define AUDIO_CODEC_I2C_SDA_PIN  GPIO_NUM_16

// Touchscreen section (FT6236G)
#define TOUCH_I2C_NUM            I2C_NUM_0  // Shared audio I2C bus
#define TOUCH_I2C_SCL_PIN        GPIO_NUM_15
#define TOUCH_I2C_SDA_PIN        GPIO_NUM_16
#define TOUCH_RST_PIN            GPIO_NUM_18  // Touchscreen reset, active low
#define TOUCH_INT_PIN            GPIO_NUM_17  // Touch interrupt, input low level when touched
#define TOUCH_I2C_ADDR           0x38         // Default address of FT6236G

// Boot pin
#define BOOT_BUTTON_GPIO        GPIO_NUM_0
#define BUILTIN_LED_GPIO        GPIO_NUM_42
#define CHARGING_DETECTION_GPIO GPIO_NUM_NC

#define SECONDS_TO_SLEEP_MODE   (60U * 30U)  // 30 minutes
#define SECONDS_TO_SHUTDOWN     (60U * 60U * 2U) // 2 hours

// Screen display section
#define DISPLAY_BACKLIGHT_PIN GPIO_NUM_45

#define DISPLAY_RST_PIN       GPIO_NUM_NC
#define DISPLAY_SCK_PIN       GPIO_NUM_12
#define DISPLAY_DC_PIN        GPIO_NUM_46
#define DISPLAY_CS_PIN        GPIO_NUM_10
#define DISPLAY_MOSI_PIN      GPIO_NUM_11
#define DISPLAY_MIS0_PIN      GPIO_NUM_13
#define DISPLAY_SPI_SCLK_HZ   (80 * 1000 * 1000)

#define LCD_SPI_HOST          SPI3_HOST

#define LCD_ROTATION_DEGREE   270  // Set to 0, 90, 180, or 270
#if LCD_ROTATION_DEGREE == 0
#define LCD_TYPE_ILI9341_SERIAL
#define DISPLAY_WIDTH         240
#define DISPLAY_HEIGHT        320
#define DISPLAY_MIRROR_X      true
#define DISPLAY_MIRROR_Y      false
#define DISPLAY_SWAP_XY       false
#define DISPLAY_INVERT_COLOR  true
#define DISPLAY_RGB_ORDER     LCD_RGB_ELEMENT_ORDER_BGR
#define DISPLAY_OFFSET_X      0
#define DISPLAY_OFFSET_Y      0
#define DISPLAY_BACKLIGHT_OUTPUT_INVERT false
#define DISPLAY_SPI_MODE      0
#endif

#if LCD_ROTATION_DEGREE == 90
#define LCD_TYPE_ILI9341_SERIAL
#define DISPLAY_WIDTH         320
#define DISPLAY_HEIGHT        240
#define DISPLAY_MIRROR_X      true
#define DISPLAY_MIRROR_Y      true
#define DISPLAY_SWAP_XY       true
#define DISPLAY_INVERT_COLOR  true
#define DISPLAY_RGB_ORDER     LCD_RGB_ELEMENT_ORDER_BGR
#define DISPLAY_OFFSET_X      0
#define DISPLAY_OFFSET_Y      0
#define DISPLAY_BACKLIGHT_OUTPUT_INVERT false
#define DISPLAY_SPI_MODE      0
#endif

#if LCD_ROTATION_DEGREE == 180
#define LCD_TYPE_ILI9341_SERIAL
#define DISPLAY_WIDTH         240
#define DISPLAY_HEIGHT        320
#define DISPLAY_MIRROR_X      false
#define DISPLAY_MIRROR_Y      true
#define DISPLAY_SWAP_XY       false
#define DISPLAY_INVERT_COLOR  true
#define DISPLAY_RGB_ORDER     LCD_RGB_ELEMENT_ORDER_BGR
#define DISPLAY_OFFSET_X      0
#define DISPLAY_OFFSET_Y      0
#define DISPLAY_BACKLIGHT_OUTPUT_INVERT false
#define DISPLAY_SPI_MODE      0
#endif

#if LCD_ROTATION_DEGREE == 270
#define LCD_TYPE_ILI9341_SERIAL
#define DISPLAY_WIDTH         320
#define DISPLAY_HEIGHT        240
#define DISPLAY_MIRROR_X      false
#define DISPLAY_MIRROR_Y      false
#define DISPLAY_SWAP_XY       true
#define DISPLAY_INVERT_COLOR  true
#define DISPLAY_RGB_ORDER     LCD_RGB_ELEMENT_ORDER_BGR
#define DISPLAY_OFFSET_X      0
#define DISPLAY_OFFSET_Y      0
#define DISPLAY_BACKLIGHT_OUTPUT_INVERT false
#define DISPLAY_SPI_MODE      0
#endif

/* Man hinh LCD khong gan tren board test -> tat toan bo stack LCD/LVGL:
 * tiet kiem ~2MB PSRAM + taskLVGL + tranh TWDT do SPI TX fail.
 * GetDisplay() tra ve NoDisplay (no-op), moi call site dung Display* van an toan. */
#define LCD_DISPLAY_ENABLED 0

#endif  // _BOARD_CONFIG_H_
