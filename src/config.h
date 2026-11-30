#pragma once

/* ================================================================== */
/* Cau hinh chung ESP32-S3 (xiaozhi) — he thong AI_BOT                 */
/* File nay PHAI dong bo voi src/config.h trong project ESP32-WROOM    */
/* (D:\git\AI_BOT_speaker_transfer) — cung mot he thong.               */
/* ================================================================== */

/* --- Wi-Fi: S3 vua la STA ( toi router -> AI server ) vua la AP --- */
/* SoftAP phat ra de WROOM ket noi lai (duong dieu khien + Opus).
 * SSID/password/IP/port nam trong shared/bt_link_protocol.h (canonical,
 * generate ra src/link/bt_link_protocol.h) - KHONG khai bao lai o day. */

/* Web console: httpd :80 tren SoftAP AI_BOT (192.168.4.1) — thay UART
 * console cu. WROOM van dung UART1 GPIO16 RX / GPIO17 TX @115200 = COM3. */
