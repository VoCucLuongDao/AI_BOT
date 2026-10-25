#pragma once

/* Stream mic INMP441 tren S3 -> PCM 24 kHz mono -> Opus encode ->
 * gui TCP sang ESP32-WROOM -> decode -> phat ra loa Bluetooth (A2DP).
 * MP3 local da bo: nguon duy nhat la mic test / voice AI. */
class S3PcmStreamer {
public:
    /* Mode test mic: doc INMP441 (input_type=mic) -> Opus -> WROOM -> BT.
     * Stream chay toi khi Stop(); can input_type=mic tren codec. */
    static bool StartMic();
    static void Stop();
    static void SetPaused(bool paused);
    static bool IsActive();
    /* Debug: true = encode Opus nhung khong gui OPUS_DATA qua TCP
     * (OPUS_START/STOP van gui). Dung de bisect nguon heap corrupt. */
    static void SetDropOpusData(bool drop);
};
