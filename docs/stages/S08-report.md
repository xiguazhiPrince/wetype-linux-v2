# S08 交付报告：fcitx5 插件

## 状态

**PASS**（自动验收）；真机候选窗/上屏按 `docs/08-fcitx5.md` 的人工清单由用户确认。

## 交付

- `src/client/client.{h,c}`：纯 C 的 IPC 客户端 + 会话状态机（连接、ndjson、
  候选、预编辑），不依赖 fcitx5。
- `wetype selftest --socket <path> [--json]`：ping → open → 逐键 nihao →
  断言候选含「你好」→ select 1 → 断言 committed → reset → close；
  成功 JSON `{"ok":true,...}` 退出 0，失败退出 9。
- `src/fcitx5/addon.cpp`、`src/fcitx5/engine.{h,cpp}`：
  `InputMethodEngineV2`，`Category=InputMethod`，注册「微信输入法」；
  可打印 ASCII 转发宿主，候选交 `CandidateList`，预编辑 `updatePreedit`，
  选词 `commitString`；每个 InputContext 一个会话，析构 `close`。
- `data/wetype.conf` 元数据。
- `Makefile`：`build/fcitx5/wetype.so`（pkg-config `Fcitx5Core`，C++20）。
- `tools/install-fcitx5.sh [--user|--system]`：用户级安装到
  `~/.local/lib/fcitx5/` + `~/.local/share/fcitx5/addon/`，并写
  `~/.config/environment.d/wetype-fcitx5.conf` 设置 `FCITX_ADDON_DIRS`；
  系统级安装到 `/usr/lib/x86_64-linux-gnu/fcitx5/` + `/usr/share/fcitx5/addon/`。

## 验证

- `bash tests/accept/S08.sh`：构建、共享库、`fcitx_addon_factory_instance`、
  conf 键、宿主 + selftest 全流程、宿主不可达失败、宿主无 INET 网络、
  用户 fcitx5 未被重启——全部通过。
- `make check`：S01–S07 全绿。

## 安装路径的实测结论

fcitx5 5.1.19 **不搜索任何用户级 lib 目录**（`~/.local/lib/fcitx5` 等全部无效），
只认编译期前缀和 `FCITX_ADDON_DIRS`。因此用户级安装必须同时设置
`FCITX_ADDON_DIRS`（当前会话手动重启 fcitx5，或下次登录由 environment.d 生效）；
安装脚本和 `docs/08-fcitx5.md` 第 3 节都写明了这一点。安装后用隔离实例实测：
`FCITX_ADDON_DIRS=... dbus-run-session -- fcitx5 -D --ui=none ...` 能看到
`Loaded addon wetype` 与 `Found 1 input method(s) in addon wetype`。

## 关键修复（顺带）

S07 的 `reset`/`destroy`/`set_bool_option` 三个导出没有加进
`wsession_api_resolve` 的符号表，`reset` 一直返回 WERR_INPUT；S08 补齐后
`wetype selftest` 的 reset/close 才真正生效。

## 遗留

- 退格只做 reset（宿主协议暂无逐字删除）。
- 云候选、分页选择（>9）、用户词持久化未做。
- 插件需用户手动在 fcitx5 配置里启用「微信输入法」。
