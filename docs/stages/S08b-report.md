# S08b 交付报告：IBus 引擎（GNOME Wayland）

## 状态

**PASS**（自动验收 `tests/accept/S08b.sh` 全部通过，`make check` S01–S12 全绿）。
真机候选窗/上屏按 `docs/08b-ibus.md` 第 6 节的人工清单由用户确认。

## 交付

| 文件 | 职责 |
|---|---|
| `tools/wetype-ibus` | Python 3 单文件 IBus 引擎 + `--selftest`。继承 `IBus.Engine`，把按键转宿主、显示候选、选词上屏；宿主不可达静默降级。 |
| `data/wetype-ibus.xml` | IBus 组件描述模板：`org.freedesktop.IBus.Wetype` + `wetype` 引擎（longname「微信输入法」），`exec` 用 `@WETYPE_IBUS_ENGINE@` 占位。 |
| `src/install/install.c` | 安装引擎到 `<prefix>/lib/wetype/ibus-engine-wetype`、渲染组件到用户 IBus 目录、写 `environment.d/wetype-ibus.conf`；JSON/人读输出增加 `ibus` 段。 |
| `src/install/uninstall.c` | 删除引擎、组件、environment.d 与空目录。 |
| `src/install/doctor.c` | `doctor` 增加 `ibus` 项：引擎存在/可执行、组件存在且 `exec` 已渲染、environment.d 覆盖情况、`ibus` 命令；全部只告警，不影响退出码。 |
| `src/install/common.c` / `internal.h` | `winstall_paths` 增加 `XDG_DATA_HOME`/IBus 组件/环境文件路径；`wi_find_ibus_sources()` 发现引擎脚本与组件模板（`/proc/self/exe` 构建树、已安装副本、环境变量覆盖）。 |
| `cli/main.c` | 帮助文字提及 IBus；install 帮助注明 `--no-plugin` 只跳过 fcitx5。 |
| `docs/08b-ibus.md` | 安装/启用/切换/排障/手动验收清单。 |
| `docs/stages/S08b-report.md` | 本报告。 |

## 数据流

```
IBus 前端（gnome-shell / 应用）
  │  do_process_key_event(keyval, keycode, state)
  ▼
WeTypeEngine（tools/wetype-ibus）
  │  ndjson：{"op":"key","session":N,"key":"n"}
  ▼
wetype host ── wxime_process_input → CandidateUpdatedEvent → 候选
  │  响应 {"ok":true,"preedit":"...","candidates":[{"index":1,"text":"你好"},...]}
  ▼
引擎 update_preedit_text + update_lookup_table（候选窗）
  │  空格/数字 → {"op":"select","session":N,"index":K}
  ▼
宿主返回 committed → commit_text() 上屏
```

- `do_focus_in` → 连接宿主 + `open`；`do_focus_out` → `close` + 断连。
- `do_reset` / 组合中的 Esc/Backspace → 宿主 `reset`，清空预编辑与候选。

## 验收结果

`bash tests/accept/S08b.sh`：

```
ok   引擎脚本存在且语法正确
ok   IBus 组件描述合法
ok   引擎 selftest 通过（候选含「你好」，上屏「你好」）
ok   宿主不可达时 selftest 正确失败
ok   隔离 IBus 实例能发现 wetype 引擎
ok   install 安装 IBus 组件，doctor 含 ibus 项
ok   uninstall 清理 IBus 组件
ok   无网络系统调用（AF_UNIX 除外）
S08b PASS
```

`make check`：单元测试 + S01–S12 全部 PASS，最后 `check.sh: OK`。

额外的协议级验证（不依赖图形界面，IBus 私有总线 + `gdbus`）：

- `Factory.CreateEngine wetype` 返回 `/org/freedesktop/IBus/Factory/wetype/1`；
- `FocusIn` → 依次 `ProcessKeyEvent` n/i/h/a/o：预编辑 `n → ni → nih → niha → nihao`，
  `UpdateLookupTable` 首条为「你好」；
- `ProcessKeyEvent(space)`：`CommitText('你好')`，预编辑/候选表隐藏；
- 再输入 `nihao` 后按 `2`：`CommitText('你号')`；
- 组合中 `Esc`/`BackSpace` 返回 true 并清空；无组合时 `Esc` 返回 false；
- `Ctrl+n`、`Super+n` 返回 false（快捷键不受影响）。

降级/恢复验证（协议级）：宿主 socket 不存在时 `FocusIn` 不崩溃、按键返回 false；
宿主上线后约 1 秒内下一次按键返回 true，继续 `n/i/h/a/o + space` 上屏「你好」。

## 发现的问题与处理

1. **验收脚本第 5 步在 IBus 1.5.34 上不可能通过（已由 lead 修脚本）。**
   daemon 只扫描 `/usr/share/ibus/component`，用户目录需通过
   `IBUS_COMPONENT_PATH` 显式加入；且该变量是替换语义，只写用户目录会让
   daemon 找不到 Config 组件而退出。lead 已在验收脚本里补
   `IBUS_COMPONENT_PATH="/usr/share/ibus/component:$FX/.../component"`，
   规格 S08b.md 第 3 节与 `docs/08b-ibus.md` 都已记录。

2. **组件 XML 的 `<engine>` 需要同时有属性与子元素。**
   验收脚本断言 `engines/engine.get("name") == "wetype"`（属性），而 IBus
   自身只读子元素 `<name>wetype</name>`。因此 `data/wetype-ibus.xml` 写成
   `<engine name="wetype">` 且内部保留 `<name>wetype</name>`，两边都满足；
   已实测隔离 daemon 能正常列出该引擎。

3. **安装必须写 environment.d。**
   即使文件放到 `~/.local/share/ibus/component`，GNOME 由 systemd 启动的
   ibus-daemon 也看不到；install 现在写
   `~/.config/environment.d/wetype-ibus.conf`（系统目录 + 用户目录 + 原值），
   卸载删除。当前会话需要重新登录，或按文档用
   `systemctl --user set-environment` + 重启 IBus 服务。

## 有意偏离规格之处

- 规格原文「Escape/BackSpace：reset 并返回 True」。实现为**只有正在组合时**
  才拦截并返回 True；无组合时返回 False，否则任何文本框的退格/ESC 都会被
  输入法吞掉。这是为真实可用性做的取舍，`docs/08b-ibus.md` 已写明。
- 数字键在组合中但候选不足时返回 True 并吞掉数字（避免数字插进预编辑）；
  无组合时返回 False。

## 已知限制

- 组合中 Backspace 是整段清空（宿主无逐字删除接口）。
- 只处理可打印 ASCII；候选窗每页 9 条，不处理翻页/方向键；宿主最多 32 条候选。
- 云候选/联网不可用。
- `--no-plugin` 只跳过 fcitx5；IBus 引擎总是安装（规格未要求开关）。
- IBus 库偶尔在引擎 stderr 打印 `A connection to the bus can't be made`，
  不影响注册与输入。

## 文件清单（本阶段新增/修改）

```
新增  tools/wetype-ibus
新增  data/wetype-ibus.xml
新增  docs/08b-ibus.md
新增  docs/stages/S08b-report.md
修改  src/install/internal.h
修改  src/install/common.c
修改  src/install/install.c
修改  src/install/uninstall.c
修改  src/install/doctor.c
修改  cli/main.c
```

未修改 `tests/accept/**`、`scripts/check.sh`、`tests/accept/ACTIVE`、
`docs/stages/S08b.md`；未联网；未 `git commit`。