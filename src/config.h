#pragma once

/* ================================================================== */
/* Cau hinh chung ESP32-S3 (xiaozhi) — he thong AI_BOT                 */
/* File nay PHAI dong bo voi src/config.h trong project ESP32-WROOM    */
/* (D:\git\AI_BOT_speaker_transfer) — cung mot he thong.               */
/* ================================================================== */

/* --- Wi-Fi: S3 vua la STA ( toi router -> AI server ) vua la AP --- */
/* SoftAP phat ra de WROOM ket noi lai (duong dieu khien + Opus). */
#define AI_BOT_AP_SSID       "AI_BOT"        /* AP_NAME  */
#define AI_BOT_AP_PASSWORD   "123456789"     /* AP_PASSWORD */
#define BT_LINK_TCP_PORT     3333            /* TCP control + Opus stream */
#define BT_LINK_AP_IP        "192.168.4.1"   /* IP cua chinh S3 tren AP */

/* Console UART1 pin/baud khai bao trong uart_console.h (CONSOLE_UART_*).
 * WROOM dung UART1 GPIO16 RX / GPIO17 TX @115200 = COM3 tren PC. */
