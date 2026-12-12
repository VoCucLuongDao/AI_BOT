---
name: firmware-build
description: Build, flash và monitor firmware ESP32-S3 của AI_BOT bằng PlatformIO. Dùng khi user yêu cầu build, nạp firmware, xem log UART, hoặc sau khi sửa code cần verify compile.
triggers:
  - user
  - model
allowed-tools:
  - read
  - grep
  - glob
  - exec
permissions:
  allow:
    - Exec(pio run -e esp32-s3-n16r8-idf)
    - Exec(pio device list)
    - Exec(git status)
    - Exec(git diff)
---

Build và verify firmware AI_BOT. Đọc `docs/PHAT_TRIEN.md` mục 3 nếu cần chi tiết.

## Các lệnh chuẩn

Chạy từ gốc repo `D:\git\AI_BOT`:

```powershell
pio run -e esp32-s3-n16r8-idf                    # build
pio run -e esp32-s3-n16r8-idf -t upload           # nạp firmware
pio device monitor -e esp32-s3-n16r8-idf          # monitor UART 115200
pio run -e esp32-s3-n16r8-idf -t upload -t monitor
```

## Quy trình

1. Chạy `git status` + `git diff` để biết worktree đang dirty gì (repo hay có
   thay đổi dở — đừng revert).
2. Build: `pio run -e esp32-s3-n16r8-idf`.
   - Lỗi thiếu `gen_lang.py` / `build_default_assets.py` → `scripts/` bị xoá,
     khôi phục bằng `git checkout HEAD -- scripts` (chi tiết `docs/PHAT_TRIEN.md` 2.1).
   - Lỗi partition table trỏ `partitions/v2/16m.csv` → sdkconfig cũ, xoá
     `sdkconfig.esp32-s3-n16r8-idf` rồi build lại.
   - Cache error/panic sau boot → kiểm tra `CONFIG_SPIRAM_SPEED_40M` trong
     `sdkconfig.defaults`.
3. Nếu user yêu cầu upload/monitor → hỏi xác nhận COM port (`pio device list`)
   vì đây là thao tác phần cứng.
4. Sau build thành công, tóm tắt: kích thước firmware, cảnh báo mới, và các
   bước tiếp theo nếu cần nạp cả WROOM.

## Không làm

- Không sửa tay `sdkconfig.esp32-s3-n16r8-idf` hay `managed_components/`.
- Không nạp `generated_assets.bin` trừ khi user yêu cầu cập nhật assets.
- Không flash khi chưa chắc board nào đang cắm (S3 vs WROOM là 2 board khác nhau).
