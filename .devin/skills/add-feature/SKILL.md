---
name: add-feature
description: Hướng dẫn thêm/sửa tính năng đúng chỗ trong firmware AI_BOT — board mới, MCP tool, REST route, SSE event, lệnh WROOM, nguồn nhạc. Dùng khi user yêu cầu implement feature mới.
triggers:
  - user
  - model
allowed-tools:
  - read
  - grep
  - glob
  - edit
  - exec
permissions:
  allow:
    - Read(**)
    - Exec(git status)
    - Exec(git diff)
---

Thêm tính năng vào AI_BOT đúng kiến trúc. Bảng định tuyến đầy đủ ở
`docs/PHAT_TRIEN.md` mục 5 — đọc trước khi code.

## Định tuyến nhanh

| Muốn… | Sửa ở |
|---|---|
| Thêm board mới | `src/boards/<board>/`, `DECLARE_BOARD`, `config.h`, Kconfig |
| Đổi chân | `src/boards/common/config.h` + `board.cc` |
| Thêm MCP tool | `McpFeatureTools::Register*` hoặc `Board::InitializeTools()` |
| Thêm REST route | `src/web/web_server.cc` (`kRoutes` + handler) |
| Thêm SSE event | `web_console::Notify` / `AiReply` / `UserText` |
| Thêm message từ AI server | `Application::StartAiServer()` → `OnIncomingJson` |
| Thêm lệnh WROOM | `BtLink::SendCommand()` + handler `/api/wroom` |
| Thêm nguồn nhạc/radio | `src/features/music/` (kế thừa `AudioStreamPlayer`) |
| Đổi wake word | `sdkconfig.defaults` + xoá sdkconfig, build lại |
| Đổi ngôn ngữ | `CONFIG_LANGUAGE_*` + `platformio.ini` `board_build.embed_files` |
| Thêm tool cần device state | `DeviceState` + `STATE_STRINGS` + `SetDeviceState` |

## Quy trình

1. Đọc `docs/KIEN_TRUC.md` phần liên quan + file module đích.
2. Xác định module sở hữu feature (audio/, protocols/, link/, mcp/, web/,
   features/, boards/, system/…). Không đặt code lạc chỗ.
3. Implement theo style hiện có: 4 space, `ESP_LOGx` + TAG, comment tiếng
   Việt không dấu, header `.h` + source `.cc` cùng thư mục module.
4. State machine: mọi thay đổi state đi qua `Application::Schedule()` nếu gọi
   từ task khác; state mới phải có trong `DeviceState`/`STATE_STRINGS`.
5. Nếu chạm giao thức (REST/JSON/SSE/MCP/WROOM wire) → cập nhật
   `src/web/index.html` và `docs/GIAO_THUC.md`.
6. Nếu đổi chân → `docs/PHAN_CUNG.md`. Đổi flow/state →
   `docs/LUONG_HOAT_DONG.md`.
7. Verify: `pio run -e esp32-s3-n16r8-idf` build sạch; checklist
   `docs/PHAT_TRIEN.md` mục 8.

## Bẫy cần tránh

- `sdkconfig.esp32-s3-n16r8-idf` là file sinh — đừng sửa, đừng commit.
- Đổi `bt_link_protocol.h` → phải nạp lại cả S3 và WROOM.
- `board_build.embed_files` trong `platformio.ini` liệt kê thủ công file
  nhúng — thêm file assets phải cập nhật list này.
- `scripts/` đang thiếu trong worktree — chỉ ảnh hưởng sinh assets, đừng
  "fix" bằng cách bịa script mới; khôi phục bằng `git checkout HEAD -- scripts`.
