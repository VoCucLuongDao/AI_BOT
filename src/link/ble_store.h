#ifndef BLE_STORE_H
#define BLE_STORE_H

#include <string>
#include <vector>

/*
 * Danh sach ten thiet bi Bluetooth (A2DP tren WROOM) da ket noi thanh
 * cong, luu trong NVS namespace "ble". Web console hien thi "BLE da luu"
 * va cho phep ket noi lai nhanh (gui 'connect <ten>' sang WROOM).
 *
 * Flow "connect thu -> tu luu": UI goi SetPendingConnect(ten) truoc khi
 * gui lenh connect; khi WROOM broadcast A2DP_CONNECTED trong cua so cho
 * phep, OnA2dpConnected() day ten do vao list.
 */
namespace ble_store {

std::vector<std::string> List();
bool Add(const std::string& name);       /* dua len dau list, toi da 8 muc */
bool Remove(const std::string& name);
void Clear();

void SetPendingConnect(const std::string& name);
std::string PendingConnect();
void ClearPendingConnect();
/* Ghi nhan mot ket noi A2DP vua thanh cong. `reported` la ten do WROOM bao
 * kem; ten pending (do web yeu cau) duoc uu tien. Tra ve ten vua duoc luu,
 * "" neu khong xac dinh duoc ten. */
std::string OnA2dpConnected(const std::string& reported);

}  // namespace ble_store

#endif  // BLE_STORE_H
