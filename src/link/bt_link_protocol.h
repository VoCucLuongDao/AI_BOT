/*
 * ==================================================================
 *  bt_link_protocol.h -- CANONICAL wire protocol for the AI_BOT link
 *  between ESP32-S3 (D:\git\AI_BOT) and ESP32-WROOM
 *  (D:\git\AI_BOT_speaker_transfer).
 *
 *  THIS IS THE ONLY FILE TO EDIT (canonical copy:
 *  AI_BOT/src/link/bt_link_protocol.h). The copy under
 *      AI_BOT_speaker_transfer/src/bt/bt_link_protocol.h
 *  must be kept identical - copy this file over it after editing.
 *
 *  Both firmwares MUST be built from the same protocol version: the
 *  receiver rejects frames whose version byte or CRC differs (fail loudly
 *  instead of silently mis-parsing). Flash S3 and WROOM together after
 *  any change here.
 *
 *  Transport (version 5 - single full-duplex SPI):
 *    - SPI (S3 master <-> WROOM slave, mode 1) carries everything: audio,
 *      commands, status and heartbeats. Every SPI transaction exchanges one
 *      fixed 524-byte frame in EACH direction at the same time:
 *        MOSI (S3 -> WROOM): COMMAND, HEARTBEAT, OPUS_START/DATA/END, PCM_STOP
 *        MISO (WROOM -> S3): STATUS, or HEARTBEAT as idle filler when WROOM
 *                            has no queued status.
 *      Frames are zero padded after the CRC to 524 bytes. READY (WROOM -> S3)
 *      is high while WROOM has armed its full-duplex DMA transaction; S3 waits
 *      for READY before clocking and WROOM drops it when the transaction ends.
 *    - There is no UART link between the two boards anymore. All control,
 *      status and audio share the one high-speed SPI bus.
 *  The SoftAP on S3 is kept for phones opening the web UI; WROOM does not
 *  join Wi-Fi.
 *
 *  Deliberately dependency-free C: no ESP-IDF, no lwIP, no stdbool so
 *  it can be included from both C (WROOM) and C++ (S3) sources.
 * ==================================================================
 */
#ifndef BT_LINK_PROTOCOL_H
#define BT_LINK_PROTOCOL_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* ------------------------------- Link identity ------------------------------- */
#define BT_LINK_MAGIC          0xB7
/* Bump whenever the wire layout or the STATUS/OPUS payload changes.
 * v5: single full-duplex SPI transport for control + status + audio;
 *     fixed 524-byte frames in both directions, CRC-16 protected,
 *     OPUS_DATA carries a 16-bit sequence number in its payload. */
#define BT_LINK_VERSION        5

#define BT_LINK_TEXT_LEN       192   /* max NUL-terminated text payload (with NUL) */
#define BT_LINK_PCM_CHUNK_LEN  512   /* max Opus frame */

/* SoftAP created by the S3 for phones opening the web UI. WROOM no longer
 * joins this AP (S3 <-> WROOM uses the shared SPI link now). */
#define BT_LINK_AP_SSID        "AI_BOT"
#define BT_LINK_AP_PASSWORD    "123456789"
#define BT_LINK_AP_IP          "192.168.4.1"  /* S3 address on the SoftAP */
#define BT_LINK_AP_CHANNEL     1
#define BT_LINK_AP_MAX_CLIENTS 4              /* phones opening the web UI */

/* ------------------------------- Framing ----------------------------------
 * Every SPI frame in both directions has the same layout:
 *
 *     [magic u8][version u8][type u8][seq u8][length u16 LE][data...][crc16 u16 LE]
 *
 *   - length = number of payload bytes in `data` (0..BT_LINK_DATA_MAX_LEN).
 *   - crc16  = CRC-16/CCITT-FALSE (poly 0x1021, init 0xFFFF) computed over
 *              the first (6 + length) bytes (header + payload).
 *   - Every SPI transaction transmits the full fixed BT_LINK_FRAME_LEN (524)
 *     bytes in each direction: bytes after the CRC are zero padding (ignored
 *     by the receiver). 524 is a multiple of 4 for DMA.
 *   - The receiver validates magic, version, length and CRC. Padding is not
 *     covered by the CRC. A frame with no payload (HEARTBEAT) is still a
 *     complete valid 524-byte transfer.
 * --------------------------------------------------------------------------- */
#define BT_LINK_HEADER_LEN       6
#define BT_LINK_CRC_LEN          2
#define BT_LINK_OPUS_SEQ_LEN     2
#define BT_LINK_OPUS_DATA_MAX_LEN (BT_LINK_OPUS_SEQ_LEN + BT_LINK_PCM_CHUNK_LEN) /* 514 */
/* 516 leaves room for OPUS_DATA (514) while keeping the fixed SPI frame at
 * 524 bytes (6 + 516 + 2, divisible by 4). */
#define BT_LINK_DATA_MAX_LEN     516
#define BT_LINK_FRAME_LEN        (BT_LINK_HEADER_LEN + BT_LINK_DATA_MAX_LEN + BT_LINK_CRC_LEN)
#define BT_LINK_STATUS_MAX_LEN   (1 + BT_LINK_TEXT_LEN) /* code + NUL-terminated text */

/* OPUS_DATA payload: [seq u16 LE][Opus frame ...]. The 16-bit sequence wraps;
 * the receiver inserts Opus PLC (packet loss concealment) for gaps of 1..5
 * frames and simply resynchronises on larger gaps. OPUS_START resets seq to 0. */
#define BT_LINK_UDP_MAX_PLC      10   /* historical name, still used by PLC */

typedef struct __attribute__((packed)) {
    uint8_t magic;      /* BT_LINK_MAGIC */
    uint8_t version;    /* BT_LINK_VERSION */
    uint8_t type;       /* bt_link_msg_type_t */
    uint8_t seq;        /* 0 = broadcast, non-zero = command/reply id */
    uint16_t length;    /* payload bytes used (little endian on the wire) */
} bt_link_header_t;

typedef struct __attribute__((packed)) {
    bt_link_header_t header;
    uint8_t data[BT_LINK_DATA_MAX_LEN];
    uint16_t crc;       /* CRC-16/CCITT-FALSE over header + length bytes */
} bt_link_frame_t;

/* ------------------------------- Message types ------------------------------- */
typedef enum {
    BT_LINK_MSG_COMMAND = 1,      /* MOSI S3 -> WROOM: NUL-terminated command text */
    BT_LINK_MSG_STATUS = 2,       /* MISO WROOM -> S3: [code u8][text NUL] */
    /* 3..9 were raw PCM / MP3 passthrough - removed, numbers reserved. */
    BT_LINK_MSG_PCM_STOP = 6,     /* MOSI S3 -> WROOM: emergency stop of every stream mode */
    /* Opus stream MOSI S3 -> WROOM (voice AI forwarded packet, mic, music/radio).
     * OPUS_START payload: [0]=channels, [1..2]=sample_rate (LE, 24 kHz).
     * OPUS_DATA payload:  [seq u16 LE][opus frame] (<= BT_LINK_OPUS_DATA_MAX_LEN).
     * OPUS_END:   no payload; WROOM plays out ring/queue then keeps A2DP in
     *             STREAMING for 10 s before suspending. */
    BT_LINK_MSG_OPUS_START = 10,
    BT_LINK_MSG_OPUS_DATA = 11,
    BT_LINK_MSG_OPUS_END = 12,
    /* Empty payload, either direction: link keepalive / idle filler.
     * S3 sends it when it has no queued control/audio frame (periodic bus
     * poll); WROOM sends it on MISO whenever its STATUS queue is empty.
     * Any valid frame in either direction refreshes liveness; the peer is
     * considered down after BT_LINK_LINK_TIMEOUT_MS without valid frames. */
    BT_LINK_MSG_HEARTBEAT = 13,
} bt_link_msg_type_t;

/* ------------------------------- Status codes -------------------------------
 * BT_LINK_MSG_STATUS payload layout (version 5):
 *
 *     [0]      = code (bt_link_status_code_t)
 *     [1..]    = NUL-terminated human-readable text (may be empty)
 *     length   = 1 + strlen(text) + 1
 *
 * Decisions are made on `code`; `text` is only for logs / the web console,
 * so wording and language can change without breaking the peer.
 * --------------------------------------------------------------------------- */
typedef enum {
    /* Free-form informational text: no side effects. */
    BT_LINK_STATUS_INFO = 0,
    /* WROOM (re)initialised the link session (broadcast, seq 0). */
    BT_LINK_STATUS_LINK_CONNECTED = 1,
    /* WROOM accepted a command and is still working on it (early ACK,
     * echoes the command seq). Never treat as the final reply. */
    BT_LINK_STATUS_LINK_BUSY = 2,
    /* WROOM finished the command (echoes the command seq). */
    BT_LINK_STATUS_LINK_IDLE = 3,
    /* Periodic Opus/A2DP statistics line (broadcast). */
    BT_LINK_STATUS_OPUS_STATS = 4,
    /* A2DP is actually streaming: S3 may start pumping OPUS_DATA. */
    BT_LINK_STATUS_OPUS_A2DP_READY = 5,
    /* Opus decoder / ring allocation failed (broadcast). */
    BT_LINK_STATUS_OPUS_START_FAILED = 6,
    /* Bluetooth A2DP sink connected / disconnected (broadcast). */
    BT_LINK_STATUS_A2DP_CONNECTED = 7,
    BT_LINK_STATUS_A2DP_DISCONNECTED = 8,
    /* A2DP entered STREAMING state (broadcast). */
    BT_LINK_STATUS_A2DP_STREAMING = 9,
    /* User paused / resumed playback on the WROOM (broadcast). */
    BT_LINK_STATUS_STREAM_PAUSE = 10,
    BT_LINK_STATUS_STREAM_RESUME = 11,
    /* Final reply to a command (echoes the command seq). */
    BT_LINK_STATUS_COMMAND_DONE = 12,
} bt_link_status_code_t;

/* ------------------------------- Timing ------------------------------------ */
#define BT_LINK_HEARTBEAT_PERIOD_MS 5000
#define BT_LINK_LINK_TIMEOUT_MS     20000   /* no valid frame for this long = link down */

/* ------------------------------- Physical link ------------------------------
 * S3 = SPI master, WROOM = SPI slave, SPI mode 1 (CPOL=0, CPHA=1), MSB first,
 * 5 MHz. Mode 0 MUST NOT be used: the ESP32 (original) SPI slave hardware with
 * DMA launches MISO half a clock early in modes 0/2; the S3 master then latches
 * every MISO bit one bit late (received frame = expected frame << 1). Mode 1
 * (or 3) is the only reliable full-duplex DMA timing on the WROOM slave.
 * Even in mode 1, ESP-IDF's ESP32 slave timing is wrong over the GPIO matrix:
 * WROOM overrides the SPI2 registers after spi_slave_initialize
 * (ck_idle_edge=0, ck_i_edge=0, miso_delay_mode=1, miso_delay_num=0,
 * mosi_delay_mode=0, mosi_delay_num=0) so both MOSI and MISO are bit-exact.
 * One 524-byte full-duplex transaction takes ~0.84 ms at 5 MHz: S3 sends one
 * MOSI frame while simultaneously receiving one MISO frame from WROOM.
 * READY: WROOM output (high = slave has armed a full-duplex DMA transaction
 *        with both rx and tx buffers); S3 input waits for high before
 *        starting a transaction, then WROOM drops READY when it completes.
 * No UART link: COMMAND/STATUS/HEARTBEAT/Opus all share this SPI bus.
 * --------------------------------------------------------------------------- */
#define BT_LINK_SPI_CLOCK_HZ   5000000
#define BT_LINK_SPI_MODE       1

/* ESP32-S3 pins (avoid flash/PSRAM, LCD SPI3, I2S mic/speaker, UART0 console).
 * GPIO15/16/17/18 are only assigned to I2C/touch in config.h; LCD/touch are
 * disabled (LCD_DISPLAY_ENABLED=0) and no I2C driver is initialized, so they
 * are free for the SPI link. Do not use if a touch panel is fitted. */
#define BT_LINK_S3_SPI_SCK_PIN    15
#define BT_LINK_S3_SPI_MOSI_PIN   16
#define BT_LINK_S3_SPI_MISO_PIN   17
#define BT_LINK_S3_SPI_CS_PIN     18
#define BT_LINK_S3_SPI_READY_PIN  8    /* input from WROOM READY */

/* ESP32-WROOM pins (avoid flash 6-11, strapping, UART0 1/3, console UART1 16/17).
 * GPIO34/35 are INPUT-ONLY (no output driver, no internal pulls): used only
 * for SCK/MOSI inputs. MISO must be an output-capable pin (GPIO32); CS is on
 * GPIO33 (input, internal pull-up available); GPIO25 (formerly UART2 TX) is
 * the READY output. */
#define BT_LINK_WROOM_SPI_SCK_PIN    34
#define BT_LINK_WROOM_SPI_MOSI_PIN   35
#define BT_LINK_WROOM_SPI_MISO_PIN   32
#define BT_LINK_WROOM_SPI_CS_PIN     33
#define BT_LINK_WROOM_SPI_READY_PIN  25   /* output to S3 READY */

/* ------------------------------- Helpers ----------------------------------- */
static inline uint16_t bt_link_crc16_update(uint16_t crc, const uint8_t *data,
                                            uint16_t len)
{
    for (uint16_t i = 0; i < len; ++i) {
        crc ^= (uint16_t)((uint16_t)data[i] << 8);
        for (int b = 0; b < 8; ++b) {
            if (crc & 0x8000u) {
                crc = (uint16_t)((crc << 1) ^ 0x1021u);
            } else {
                crc = (uint16_t)(crc << 1);
            }
        }
    }
    return crc;
}

static inline uint16_t bt_link_crc16(const uint8_t *data, uint16_t len)
{
    return bt_link_crc16_update(0xFFFFu, data, len);
}

/* Build a complete frame (header + payload + CRC) into `out`.
 * Returns the encoded length (6 + payload_len + 2), or 0 on error. */
static inline uint16_t bt_link_frame_build(uint8_t *out, size_t out_cap,
                                           uint8_t type, uint8_t seq,
                                           const void *payload,
                                           uint16_t payload_len)
{
    if (out == NULL || payload_len > BT_LINK_DATA_MAX_LEN) {
        return 0;
    }
    const size_t total =
        (size_t)BT_LINK_HEADER_LEN + payload_len + BT_LINK_CRC_LEN;
    if (out_cap < total) {
        return 0;
    }
    out[0] = BT_LINK_MAGIC;
    out[1] = BT_LINK_VERSION;
    out[2] = type;
    out[3] = seq;
    out[4] = (uint8_t)(payload_len & 0xFFu);
    out[5] = (uint8_t)((payload_len >> 8) & 0xFFu);
    if (payload_len > 0) {
        if (payload != NULL) {
            memcpy(out + BT_LINK_HEADER_LEN, payload, payload_len);
        } else {
            memset(out + BT_LINK_HEADER_LEN, 0, payload_len);
        }
    }
    const uint16_t crc =
        bt_link_crc16(out, (uint16_t)(BT_LINK_HEADER_LEN + payload_len));
    out[BT_LINK_HEADER_LEN + payload_len] = (uint8_t)(crc & 0xFFu);
    out[BT_LINK_HEADER_LEN + payload_len + 1] = (uint8_t)((crc >> 8) & 0xFFu);
    return (uint16_t)total;
}

/* Validate magic/version/length/CRC of a received frame.
 * Returns the payload length (0..BT_LINK_DATA_MAX_LEN), or -1 if invalid.
 * The payload starts at frame + BT_LINK_HEADER_LEN. */
static inline int bt_link_frame_check(const uint8_t *frame, size_t frame_len)
{
    if (frame == NULL ||
        frame_len < (size_t)(BT_LINK_HEADER_LEN + BT_LINK_CRC_LEN)) {
        return -1;
    }
    if (frame[0] != BT_LINK_MAGIC || frame[1] != BT_LINK_VERSION) {
        return -1;
    }
    const uint16_t len = (uint16_t)((uint16_t)frame[4] |
                                    ((uint16_t)frame[5] << 8));
    if (len > BT_LINK_DATA_MAX_LEN) {
        return -1;
    }
    if (frame_len < (size_t)BT_LINK_HEADER_LEN + len + BT_LINK_CRC_LEN) {
        return -1;
    }
    const uint16_t crc_rx =
        (uint16_t)((uint16_t)frame[BT_LINK_HEADER_LEN + len] |
                   ((uint16_t)frame[BT_LINK_HEADER_LEN + len + 1] << 8));
    const uint16_t crc_calc =
        bt_link_crc16(frame, (uint16_t)(BT_LINK_HEADER_LEN + len));
    if (crc_rx != crc_calc) {
        return -1;
    }
    return (int)len;
}

#if defined(__cplusplus)
static_assert(sizeof(bt_link_header_t) == BT_LINK_HEADER_LEN,
              "S3/WROOM header layout must remain synchronized");
static_assert(sizeof(bt_link_frame_t) == BT_LINK_FRAME_LEN,
              "S3/WROOM frame layout must remain synchronized");
static_assert((BT_LINK_FRAME_LEN % 4) == 0,
              "SPI DMA frame length must be 4-byte aligned");
#else
_Static_assert(sizeof(bt_link_header_t) == BT_LINK_HEADER_LEN,
               "S3/WROOM header layout must remain synchronized");
_Static_assert(sizeof(bt_link_frame_t) == BT_LINK_FRAME_LEN,
               "S3/WROOM frame layout must remain synchronized");
_Static_assert((BT_LINK_FRAME_LEN % 4) == 0,
               "SPI DMA frame length must be 4-byte aligned");
#endif

#endif /* BT_LINK_PROTOCOL_H */
