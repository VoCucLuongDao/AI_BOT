#pragma once

#include <stdint.h>

/* Stream PCM tu S3 -> Opus 24 kHz mono -> TCP/UDP sang ESP32-WROOM ->
 * decode -> phat ra loa Bluetooth (A2DP).
 *
 * Hai nguon dung chung MOT encoder/task de tiet kiem CPU + RAM:
 *  - Mic INMP441 (StartMic): test mic, doc truc tiep tu codec.
 *  - PCM tu AudioCodec::Write (PushPcm): nhac/radio/am thanh noi bo.
 * Voice AI di duong khac (ForwardCompressedPacket: forward nguyen goi Opus
 * tu server, khong encode lai). */
class S3PcmStreamer {
public:
    /* Mode test mic: doc INMP441 (input_type=mic) -> Opus -> WROOM -> BT.
     * Stream chay toi khi Stop(); can input_type=mic tren codec. */
    static bool StartMic();

    /* Nguon PCM thu 2 (music/radio): resample ve 24 kHz mono, encode Opus
     * va gui sang WROOM. Block ~ theo nhip encoder khi FIFO day de tao
     * backpressure cho audio player; tu khoi dong task neu chua chay va tu
     * gui OPUS_END sau ~2000 ms khong con du lieu (tranh cat vun giua cac
     * doan nhac/radio lien tiep). */
    static bool PushPcm(const int16_t* data, int samples, int sample_rate);

    /* Xa FIFO nhac + yeu cau gui lai OPUS_START (dung khi voice AI chiem
     * stream). Khong dung task, chi reset du lieu. */
    static void FlushPcm();
    /* Xin task PCM gui lai OPUS_START (WROOM vua mo lai stream sau
     * disconnect / watchdog / PCM_STOP). */
    static void RequestRestart();

    /* Voice AI dang forward Opus truc tiep: sink PCM phai im (khong chen
     * frame, khong gui START/END) de khong pha stream cua voice. */
    static void SetVoiceActive(bool active);

    /* Nguon PCM la dai truc tuyen (radio): stream hiccup do WiFi/reconnect
     * la binh thuong nen idle-timeout phai rat dai. Nhac file giu timeout
     * ngan de dong OPUS_END som. Chi tac dong khi task PCM dang chay. */
    static void SetLiveSource(bool live);

    static void Stop();
    static void SetPaused(bool paused);
    static bool IsActive();
    /* Voice AI dang forward Opus (TTS) qua WROOM. */
    static bool IsVoiceActive();
    /* Debug: true = encode Opus nhung khong gui OPUS_DATA qua TCP
     * (OPUS_START/STOP van gui). Dung de bisect nguon heap corrupt. */
    static void SetDropOpusData(bool drop);
};
