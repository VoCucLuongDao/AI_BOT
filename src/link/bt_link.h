#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string>

#include "config.h"

/* Ten cu giu de tuong thich; gia tri that khai bao trong config.h
 * (dong bo voi project ESP32-WROOM). */
#define BT_LINK_AP_SSID       AI_BOT_AP_SSID
#define BT_LINK_AP_PASSWORD   AI_BOT_AP_PASSWORD
#define BT_LINK_MAGIC         0xB7
#define BT_LINK_VERSION       2
#define BT_LINK_TEXT_LEN      192
#define BT_LINK_PCM_CHUNK_LEN 512
/* OPUS_DATA di UDP toi port co dinh nay tren WROOM (real-time, tranh
 * TCP window/retransmit/desync tren radio chung WiFi+BT). Command/
 * status/OPUS_START/END van di TCP. Phai dong bo bt_link.h WROOM. */
#define BT_LINK_UDP_PORT      3334

typedef enum {
    BT_LINK_MSG_COMMAND = 1,
    BT_LINK_MSG_STATUS = 2,
    BT_LINK_MSG_PCM_STOP = 6,
    /* Che do nen: S3 encode Opus (music/voice) hoac forward Opus voice tu
     * server -> WROOM giai ma + phat A2DP. ~8-12 KB/s (music) / ~2-4 KB/s
     * (voice) nen di TCP on dinh, khong can UDP. OPUS_START payload:
     * [0]=channels, [1..2]=sample_rate (LE). Phai dong bo voi bt_link.h
     * phia WROOM. (7..9 tung la MP3 passthrough - da loai bo.) */
    BT_LINK_MSG_OPUS_START = 10,
    BT_LINK_MSG_OPUS_DATA = 11,
    BT_LINK_MSG_OPUS_END = 12,
} bt_link_msg_type_t;

typedef struct __attribute__((packed)) {
    uint8_t magic;
    uint8_t version;
    uint8_t type;
    uint8_t seq;
    uint16_t length;
    union {
        char text[BT_LINK_TEXT_LEN];
        uint8_t pcm[BT_LINK_PCM_CHUNK_LEN];
    } data;
} bt_link_packet_t;

static_assert(sizeof(bt_link_packet_t) == 6 + BT_LINK_PCM_CHUNK_LEN,
              "S3/WROOM TCP packet layout must remain synchronized");

enum class Cm02Event : uint8_t {
    DevicesReady = 1,
    FilesReady,
    ConnectFailed,
    FilesEmpty,
    DevicesEmpty,
    PlaybackReady,
    StreamReady,
    ConnectOk,
};

class BtLink {
public:
    static void Start();
    static bool SendCommand(const std::string& command);
    static bool SendPcmPacket(uint8_t type, const void* data, size_t length);
    static void ClearCm02Events();
    static bool WaitForCm02Event(Cm02Event* event, uint32_t timeout_ms);
    static void SetCm02WorkflowActive(bool active);
    static bool IsReady();
    static bool HeardWroom();
    /* WROOM TCP client hien dang ket noi (socket hop le). Dung de abort
     * som cac vong cho reply/event khi link roi giua chung. */
    static bool WroomTcpConnected();
    /* WROOM bao "opus:a2dp-ready" khi A2DP that su dang stream -> S3 moi
     * nen bom OPUS_DATA (cho san se mat ~0.5-2 s audio dau bai). */
    static void ResetOpusA2dpReady();
    static bool OpusA2dpReady();
    /* WROOM broadcast 'a2dp: da ket noi'/'a2dp: da ngat ket noi' qua TCP;
     * true = loa BT dang ket noi A2DP (audio co the phat ra loa). */
    static bool A2dpConnected();
    /* 'devices' reply: WROOM in list xong khi gap dong trailer; dung de
     * biet chinh xac khi nao list da hien day du tren console. */
    static void ResetDevicesListDone();
    static bool WaitDevicesList(uint32_t timeout_ms);
    /* Dem so lan WROOM TCP connect thanh cong; codec dung de biet phien
     * nao can gui lai OPUS_START. */
    static uint32_t ConnectionEpoch();
};
