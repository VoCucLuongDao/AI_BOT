#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string>

#include "config.h"
/* Wire protocol (magic/version/message types/status codes/packet layout).
 * Generated from AI_BOT/shared/bt_link_protocol.h - do not edit the copy. */
#include "bt_link_protocol.h"

class BtLink {
public:
    static void Start();
    static bool SendCommand(const std::string& command);
    static bool SendPcmPacket(uint8_t type, const void* data, size_t length);
    static bool IsReady();
    static bool HeardWroom();
    /* WROOM TCP client hien dang ket noi (socket hop le). Dung de abort
     * som cac vong cho reply/event khi link roi giua chung. */
    static bool WroomTcpConnected();
    /* WROOM bao BT_LINK_STATUS_OPUS_A2DP_READY khi A2DP that su dang stream
     * -> S3 moi nen bom OPUS_DATA (cho san se mat ~0.5-2 s audio dau bai). */
    static void ResetOpusA2dpReady();
    static bool OpusA2dpReady();
    /* WROOM broadcast A2DP_CONNECTED/A2DP_DISCONNECTED qua TCP;
     * true = loa BT dang ket noi A2DP (audio co the phat ra loa). */
    static bool A2dpConnected();
    /* Ten thiet bi A2DP dang ket noi do WROOM bao kem ("" neu khong ro).
     * Dung de danh dau dung muc trong danh sach BLE da luu. */
    static std::string A2dpName();
    /* Dem so lan WROOM TCP connect thanh cong; codec dung de biet phien
     * nao can gui lai OPUS_START. */
    static uint32_t ConnectionEpoch();
    /* Chan doan: so datagram OPUS_DATA bi bo vi TX queue/lwIP het bo nho
     * (EAGAIN/ENOMEM) va so datagram da gui thanh cong. WROOM dem so goi
     * thieu theo seq -> so sanh hai con so nay de biet mat goi o phia S3
     * (gui loi) hay phia khong trung (song WiFi). */
    static uint32_t PcmUdpDropCount();
};
