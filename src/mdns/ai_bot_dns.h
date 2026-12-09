#ifndef AI_BOT_DNS_H
#define AI_BOT_DNS_H

#include <esp_err.h>

namespace ai_bot_dns {

/* DNS noi bo tren cong UDP 53 cua SoftAP AI_BOT.
 *
 * DHCP server cua AP khong co DNS that (S3 khong NAT) nen client nhan
 * 192.168.4.1 lam DNS server. Server nho nay tra loi A record cho
 * "ai_bot.local"/"aibot.local" (va ten khong co ".local") bang IP cua AP
 * -> http://ai_bot.local hoat dong ca tren may khong ho tro mDNS
 * (Windows/Android cu, Chrome secure DNS, firewall chan UDP 5353).
 *
 * Ten khac: tra NXDOMAIN ngay de client khong phai cho timeout. */
esp_err_t Start();

void Stop();

}  // namespace ai_bot_dns

#endif  // AI_BOT_DNS_H
