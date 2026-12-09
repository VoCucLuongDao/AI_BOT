#ifndef _AUDIO_CODEC_H
#define _AUDIO_CODEC_H

#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <driver/i2s_std.h>

#include <vector>
#include <string>
#include <functional>

#include "board.h"

/* Vong DMA I2S = DESC_NUM x FRAME_NUM frame. 6 x 255 = 1530 frame ~= 63,7 ms
 * @24 kHz: nho hon yeu cau doc lon nhat (mic test 1440 frame = 60 ms; AFE feed
 * 1024 frame @16 kHz doi 1536 frame vao ~= 64 ms) -> reader chi can tre vai ms
 * la DMA ghi de len du lieu chua doc, mat mau (da do: 41 goi Opus/10s thay vi
 * 50). 6 x 510 = 3060 frame ~= 127 ms: du headroom gap doi.
 * TRAN CUNG: 1 descriptor toi da 4092 B, frame 32-bit x 2 slot = 8 B ->
 * FRAME_NUM <= 511. Dat 512 thi driver tu ha xuong 511 va in warning
 * "dma frame num is out of dma buffer size" (i2s_common.c). */
#define AUDIO_CODEC_DMA_DESC_NUM 6
#define AUDIO_CODEC_DMA_FRAME_NUM 510

/* Kien truc audio chon dong: board dung SelectableAudioCodec, nguoi dung doi
 * input_type/output_type bang lenh UART -> codec tu cau hinh I2S/WROOM/NVS.
 * Cac codec don (Inmp441/Max98357/Uart/...) chi con tham khao, khong dung. */
enum class AudioInputType : uint8_t {
    kUnknown = 0,
    kUart = 1,
    kInmp441 = 2,
};

enum class AudioOutputType : uint8_t {
    kUnknown = 0,
    kUart = 1,
    kWroom = 2,
    kMax98357 = 3,
    kNone = 4,
};

class AudioCodec {
public:
    AudioCodec();
    virtual ~AudioCodec();
    
    virtual void SetOutputVolume(int volume);
    virtual void SetInputGain(float gain);
    virtual void EnableInput(bool enable);
    virtual void EnableOutput(bool enable);
    virtual bool SetOutputSampleRate(int sample_rate);

    virtual void OutputData(std::vector<int16_t>& data);
    virtual bool InputData(std::vector<int16_t>& data);
    /* Doc PCM tho vao buffer caller cap; tra ve so sample doc duoc
     * (<= samples), 0 = chua co du lieu. Khac InputData: khong qua
     * vector trung gian va tra ve count thuc (Read co the tra it hon
     * requested khi I2S underrun) -> caller biet chinh xac so byte
     * hop le, tranh day du lieu cu/stale vao stream. */
    int ReadInput(int16_t* dest, int samples) { return Read(dest, samples); }
    virtual void Start();

    /* Doi chieu tieng dong (chi codec ho tro runtime switching, vd
     * SelectableAudioCodec, override; codec tinh tra false). */
    virtual bool SetAudioInputType(AudioInputType type);
    virtual bool SetAudioOutputType(AudioOutputType type);
    virtual AudioInputType GetAudioInputType() const;
    virtual AudioOutputType GetAudioOutputType() const;
    virtual bool IsOutputReady() const { return output_enabled_; }
    virtual size_t GetMicWaveform(int16_t* samples, size_t capacity) const {
        (void)samples;
        (void)capacity;
        return 0;
    }

    /* Codec co the tu xu ly goi audio da nen (Opus) thay vi nhan PCM:
     * tra ve true neu packet da duoc gui di (vd: forward sang WROOM),
     * khi do audio_service bo qua buoc decode -> PCM. */
    virtual bool ForwardCompressedPacket(const std::vector<uint8_t>& opus_packet,
                                         int sample_rate) { return false; }
    /* Bao codec rang stream audio nen vua ket thuc (server ngung gui) de
     * codec dong goi END phia WROOM. Mac dinh khong lam gi. */
    virtual void EndCompressedStream() {}

    inline bool duplex() const { return duplex_; }
    inline bool input_reference() const { return input_reference_; }
    inline int input_sample_rate() const { return input_sample_rate_; }
    inline int output_sample_rate() const { return output_sample_rate_; }
    inline int original_output_sample_rate() const { return original_output_sample_rate_; }
    inline int input_channels() const { return input_channels_; }
    inline int output_channels() const { return output_channels_; }
    inline int output_volume() const { return output_volume_; }
    inline float input_gain() const { return input_gain_; }
    inline bool input_enabled() const { return input_enabled_; }
    inline bool output_enabled() const { return output_enabled_; }

protected:
    i2s_chan_handle_t tx_handle_ = nullptr;
    i2s_chan_handle_t rx_handle_ = nullptr;

    bool duplex_ = false;
    bool input_reference_ = false;
    bool input_enabled_ = false;
    bool output_enabled_ = false;
    int input_sample_rate_ = 0;
    int output_sample_rate_ = 0;
    int original_output_sample_rate_ = 0;
    int input_channels_ = 1;
    int output_channels_ = 1;
    int output_volume_ = 70;
    float input_gain_ = 0.0;

    virtual int Read(int16_t* dest, int samples) = 0;
    virtual int Write(const int16_t* data, int samples) = 0;
};

#endif // _AUDIO_CODEC_H
