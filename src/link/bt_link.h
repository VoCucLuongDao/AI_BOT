#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string>

#include "config.h"
/* Wire protocol (magic/version/message types/status codes/frame layout).
 * Canonical header lives next to this file - do not edit the WROOM copy. */
#include "bt_link_protocol.h"

class BtLink {
public:
    static void Start();
    static bool SendCommand(const std::string& command);
    /* Stream packet S3 -> WROOM qua SPI (OPUS_START/OPUS_DATA/OPUS_END/PCM_STOP). */
    static bool SendPcmPacket(uint8_t type, const void* data, size_t length);
    static bool IsReady();
    static bool HeardWroom();
    /* WROOM con song (co frame hop le tren SPI trong BT_LINK_LINK_TIMEOUT_MS).
     * Ten giu nguyen de tuong thich call site; dung de abort som cac vong cho
     * reply/event khi link mat. */
    static bool WroomTcpConnected();
    /* WROOM bao BT_LINK_STATUS_OPUS_A2DP_READY khi A2DP that su dang stream
     * -> S3 moi nen bom OPUS_DATA (cho san se mat ~0.5-2 s audio dau bai). */
    static void ResetOpusA2dpReady();
    static bool OpusA2dpReady();
    /* WROOM broadcast A2DP_CONNECTED/A2DP_DISCONNECTED qua SPI;
     * true = loa BT dang ket noi A2DP (audio co the phat ra loa). */
    static bool A2dpConnected();
    /* Ten thiet bi A2DP dang ket noi do WROOM bao kem ("" neu khong ro).
     * Dung de danh dau dung muc trong danh sach BLE da luu. */
    static std::string A2dpName();
    /* Dem so phien WROOM moi (alive tro lai / LINK_CONNECTED); codec dung de
     * biet phien nao can gui lai OPUS_START. */
    static uint32_t ConnectionEpoch();
    /* Chan doan: so frame OPUS_DATA bi bo tren S3 (mutex/READY timeout/SPI
     * loi). WROOM dem so goi thieu theo seq -> so sanh de biet mat goi o phia
     * S3 hay phia day SPI. */
    static uint32_t PcmUdpDropCount();
};
