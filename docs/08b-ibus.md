# 08b IBus 引擎（GNOME Wayland 可用）

S08b 把 S07 的常驻宿主（`wetype host`，Unix socket + ndjson）接到 **IBus**：
按键由 IBus 引擎转给宿主，候选显示在 IBus 候选窗，选词上屏。

为什么不是 fcitx5：本机桌面是 **GNOME Wayland**，mutter 只桥接 IBus，
fcitx5 在该环境收不到键盘事件（`Using Wayland native input method protocol: 0`）。
S08 的 fcitx5 插件继续在 X11/KDE 使用，IBus 是 GNOME 下唯一可行的框架。

## 1. 结构

```
IBus（ibus-daemon + gnome-shell）
   │  ProcessKeyEvent / FocusIn / FocusOut / Reset
   ▼
tools/wetype-ibus（Python 3，IBus.Engine 子类）
   │  ndjson over AF_UNIX
   ▼
wetype host（S07）── 引擎会话、候选、选词
```

- 每个 IBus 输入上下文（InputContext）对应一个 `WeTypeEngine` 实例；
  `do_focus_in` 打开宿主会话，`do_focus_out` 关闭。
- 引擎和宿主的通信与 fcitx5 插件完全同协议（`docs/07-host.md`），
  不依赖 fcitx5 的任何代码。
- 引擎程序是**单文件**脚本，安装时原样复制，不依赖仓库里的其他文件。

## 2. 安装

```
make -s wetype
./build/wetype install --app /path/to/WeType.app          # 默认 prefix ~/.local
# 或
./build/wetype install --app /path/to/WeType.app --prefix /opt/wetype
```

`wetype install` 除原有的运行时/词典/fcitx5 插件外，还会装：

| 文件 | 作用 |
|---|---|
| `<prefix>/lib/wetype/ibus-engine-wetype` | IBus 引擎程序（可执行） |
| `~/.local/share/ibus/component/wetype.xml`（或 `$XDG_DATA_HOME/ibus/component/wetype.xml`） | IBus 组件描述，`exec` 指向上面那行 |
| `~/.config/environment.d/wetype-ibus.conf` | 给 systemd 用户实例的 `IBUS_COMPONENT_PATH` |

`--no-plugin` 只跳过 fcitx5 插件，IBus 引擎与组件仍然会安装（两者互不影响，
GNOME 桌面用的是 IBus）。

environment.d 内容（`$HOME` 由 systemd 展开）：

```
IBUS_COMPONENT_PATH=/usr/share/ibus/component:$HOME/.local/share/ibus/component:${IBUS_COMPONENT_PATH}
```

安装后自检：

```
./build/wetype doctor             # 人读
./build/wetype doctor --json      # 机器读，包含 "ibus" 项
```

`ibus` 项只告警、不影响退出码：IBus 可能根本没启用。

### 为什么需要 environment.d（实测结论）

IBus 1.5.34 的 `ibus-daemon` **只扫描 `/usr/share/ibus/component`**，不会自动
扫描 `~/.local/share/ibus/component`。用户级组件必须通过 `IBUS_COMPONENT_PATH`
显式加入，而该变量是**替换**语义：

- 只写用户目录 → daemon 找不到 `org.freedesktop.IBus.Config`，启动时打印
  `Can not execute default config program` 并以 1 退出；
- 必须同时保留 `/usr/share/ibus/component`。

所以 environment.d 里系统目录在前、用户目录在后，最后再追加原值。
该文件在**下次登录**时由 systemd 用户实例读取。

## 3. 启用

### 3.1 让 ibus-daemon 看到组件

**最稳妥：注销并重新登录。** 重新登录后 systemd 用户实例会读
`~/.config/environment.d/wetype-ibus.conf`，GNOME 启动的 ibus-daemon 就带上了
`IBUS_COMPONENT_PATH`。

确认：

```
ibus list-engine | grep wetype
#   wetype - 微信输入法
```

如果不想重新登录，可以把变量交给 systemd 用户实例并重启 IBus 服务
（Ubuntu/GNOME 的单元名是 `org.freedesktop.IBus.session.GNOME.service`；
其他发行版可能是 `org.freedesktop.IBus.session.generic.service`）：

```
systemctl --user set-environment \
  IBUS_COMPONENT_PATH="/usr/share/ibus/component:$HOME/.local/share/ibus/component:${IBUS_COMPONENT_PATH:-}"
systemctl --user restart org.freedesktop.IBus.session.GNOME.service
```

> 重启 IBus 服务会让当前输入法短暂中断；GNOME Shell 会自动重连。
> 不要在脚本里自动做这件事——S08b 的验收只用隔离 HOME + `dbus-run-session`，
> 不碰用户正在运行的 IBus/fcitx5。

### 3.2 添加输入源

图形界面：**设置 → 键盘 → 输入源 → 添加输入源 → 中文 → 微信输入法**
（搜索 `WeType` 也能找到）。

命令行（先备份原值！这会覆盖用户的输入源列表）：

```
gsettings get org.gnome.desktop.input-sources sources
# 例如 [('xkb', 'us')]

gsettings set org.gnome.desktop.input-sources sources \
  "[('xkb','us'),('ibus','wetype')]"
```

恢复：

```
gsettings set org.gnome.desktop.input-sources sources "[('xkb','us')]"
```

引擎标识就是组件里的 `<engine><name>wetype</name>`，在 gsettings 里写作
`('ibus','wetype')`。

### 3.3 切换

- 默认 **Super+Space** 在输入源之间切换（GNOME 的键盘快捷键设置里可改）。
- 查看当前引擎：`ibus engine`；直接切到微信输入法：`ibus engine wetype`
  （无 X 显示的纯 Wayland 会话下该命令可能因 `setxkbmap` 失败返回 1，
  但引擎切换本身已经生效）。

## 4. 键盘行为

| 按键 | 行为 |
|---|---|
| 可打印 ASCII（0x20–0x7e） | 发给宿主；更新预编辑与候选窗 |
| `Space` | 有候选时选第 1 条并上屏；没有候选时交还应用 |
| `1`–`9`（含小键盘） | 选对应候选；组合中但候选不足时吞掉数字，避免插进预编辑 |
| `Esc` / `BackSpace` | **正在组合时**清空组合（宿主 `reset`）；没有组合时交还应用 |
| Ctrl/Alt/Super + 任意键、所有 release 事件 | 返回 False，交给应用/桌面 |
| 其它键（方向键、F 键、中文等） | 返回 False |

> 规格原文要求 Esc/BackSpace 一律返回 True。实现上只在**有组合**时拦截：
> 否则任何文本框里按退格/ESC 都会被输入法吞掉。这是有意偏离，见
> `docs/stages/S08b-report.md`。

宿主不可达时：按键照常返回 False（应用收到原本的字符），引擎不崩溃、
不阻塞；失败后 1 秒重试一次。宿主恢复后无需重启 IBus，继续输入即可。

## 5. 运行前提与排障

宿主必须已经在跑：

```
wetype host --app /path/to/WeType.app
# 或 systemd 用户服务（install 默认写 wetype-host.service）
systemctl --user status wetype-host.service
```

socket 查找顺序（引擎与 fcitx5 插件一致）：

1. `WETYPE_SOCKET`
2. `$XDG_RUNTIME_DIR/wetype-linux/host.sock`
3. `$HOME/.local/share/wetype-linux/run/host.sock`

### 5.1 `ibus list-engine` 里没有 wetype

1. 运行中的 daemon 是否真的拿到了变量：

   ```
   pid=$(pgrep -u "$UID" -f 'ibus-daemon' | head -1)
   tr '\0' '\n' < "/proc/$pid/environ" | grep IBUS_COMPONENT_PATH
   ```

   没有的话：重新登录，或按 3.1 的 `systemctl --user set-environment` +
   restart 再做一次。
2. 组件文件是否存在、`exec` 是否指向真实可执行文件：

   ```
   ls -l ~/.local/share/ibus/component/wetype.xml
   grep -E '<exec>|<name>' ~/.local/share/ibus/component/wetype.xml
   ls -l ~/.local/lib/wetype/ibus-engine-wetype   # --prefix ~/.local 时
   ```

   `exec` 里若是 `@WETYPE_IBUS_ENGINE@`，说明组件是直接复制的模板而不是
   `wetype install` 生成的——重新 install。
3. `IBUS_COMPONENT_PATH` 少了系统目录时，daemon 会直接退出：

   ```
   journalctl --user -b -u org.freedesktop.IBus.session.GNOME.service | tail
   # 或手动前台跑：ibus-daemon --panel=disable -r
   # 看到 Can not execute default config program 就是这个问题
   ```

### 5.2 有 wetype 引擎，但输入不产生候选

1. 确认当前输入法是微信输入法：`ibus engine` 应输出 `wetype`；
   GNOME 里 Super+Space 切一下。
2. 确认宿主可用：

   ```
   wetype selftest --socket "$XDG_RUNTIME_DIR/wetype-linux/host.sock" --json
   # ok:true / candidates 含「你好」/ committed「你好」
   ```

3. 看引擎自己的日志（只在 `WETYPE_IBUS_DEBUG=1` 时写 stderr，默认静默）：

   ```
   # 前台手动跑一个引擎（需要 ibus-daemon 已在跑；Ctrl+C 结束）
   WETYPE_IBUS_DEBUG=1 ~/.local/lib/wetype/ibus-engine-wetype --ibus
   ```

   典型输出：`宿主不可达（...），静默降级: [Errno 2] ...`。
   此时修正宿主或 `WETYPE_SOCKET` 后，约 1 秒内自动恢复。

4. 检查 socket 是否对得上：systemd 服务里宿主用的 socket 与引擎
   （gnome-shell 环境）里的 `XDG_RUNTIME_DIR` 必须是同一个。

### 5.3 候选窗出现但不显示中文

- 宿主返回的候选来自本地词典；`wetype doctor` 的 `dicts` 应无失败。
- 云端候选未接（宿主断网），属已知限制。

### 5.4 引擎启动失败 / 组件被忽略

- `exec` 路径不可执行、`python3-gi` 或 `gir1.2-ibus-1.0` 缺失时，
  ibus-daemon 会启动失败但通常不报错。手动执行组件里的 `exec` 看报错：

  ```
  ~/.local/lib/wetype/ibus-engine-wetype --ibus
  # 缺依赖时会打印：无法加载 IBus Python 绑定: ...
  ```

- Ubuntu/Debian 依赖包：`python3-gi`、`gir1.2-ibus-1.0`（另需 `ibus`）。

## 6. 手动验收清单

以下步骤需要真实桌面（自动化验收只覆盖到组件发现、selftest、
install/doctor/uninstall 与协议级上屏）：

1. `make -s wetype`；`./build/wetype install --app <WeType.app>`；
   `./build/wetype doctor` 的 `ibus` 行为 `ok`。
2. 注销并重新登录（或按 3.1 重启 IBus 服务）。
3. `ibus list-engine | grep wetype` 能看到 `wetype - 微信输入法`。
4. 图形界面添加输入源「微信输入法」（或按 3.2 的 gsettings）；
   Super+Space 切到它，`ibus engine` 输出 `wetype`。
5. 打开文本编辑器输入 `nihao`：预编辑显示 `nihao`，候选窗首条是「你好」。
6. 按空格：上屏「你好」，预编辑与候选窗清空。
7. 再输入 `nihao`：
   - 按 `Esc`：清空，不上屏；应用本身的 Esc 不受影响；
   - 按 `BackSpace`：清空组合；没有组合时退格正常删除文本；
   - 按 `1` 或 `2`：选对应候选上屏。
8. 在组合中按 `Ctrl+A`、`Alt+Tab`、`Super` 等：不输入文字，快捷键正常。
9. 停止宿主（`systemctl --user stop wetype-host.service`）后继续打字：
   字母正常进入应用（引擎静默降级，不崩溃）；重新启动宿主后不重启 IBus，
   等待约 1 秒再输入 `nihao`，候选与上屏恢复。
10. `./build/wetype uninstall` 后重新登录：`ibus list-engine` 不再有 wetype，
    `~/.local/lib/wetype/`、`~/.local/share/ibus/component/wetype.xml`、
    `~/.config/environment.d/wetype-ibus.conf` 均已删除。

## 7. 深入验证（可选，不需要图形界面）

IBus 引擎在 **IBus 自己的私有 D-Bus** 上注册（地址由 `ibus address` 给出），
不是会话总线。可以在隔离环境里直接驱动引擎：

```
dbus-run-session -- bash -c '
  ibus-daemon --panel=disable -d -r
  sleep 3
  IBUS_COMPONENT_PATH="/usr/share/ibus/component:$HOME/.local/share/ibus/component" \
      ibus list-engine | grep wetype
'
```

更完整的按键/上屏协议测试：用 `gdbus --address "$(ibus address)"` 调
`org.freedesktop.IBus.Factory.CreateEngine wetype` 拿到引擎对象路径，然后调
`FocusIn`、`ProcessKeyEvent(keyval,0,0)`，同时 `gdbus monitor` 监听
`UpdatePreeditText` / `UpdateLookupTable` / `CommitText`。S08b 实现时已用这条
路径验证：`nihao` → 候选「你好」→ 空格 → `CommitText('你好')`。

## 8. 卸载

```
./build/wetype uninstall
```

会删除引擎、组件与 environment.d 文件；重新登录（或重启 IBus 服务）后
引擎从列表消失。用户词库/常用语/剪贴板数据不受影响。

## 9. 已知限制

- 组合中 `BackSpace` 是清空整个组合（宿主没有逐字删除接口），不是删一个字母。
- 只处理可打印 ASCII；中文/emoji/方向键等交给应用。
- 候选窗固定每页 9 条，不响应 PageUp/PageDown/方向键翻页；宿主最多返回 32 条。
- 云端候选、联网相关功能不可用（宿主断网）。
- 引擎是「每个输入上下文一条宿主连接」，极端多窗口场景会占多个宿主会话
  （宿主上限 32 个，断连自动回收）。
- IBus 库自身在 stderr 偶尔打印 `A connection to the bus can't be made`，
  不影响引擎注册与输入；确认成功请以 `ibus list-engine` / `ibus engine` 为准。

## 10. 工程原则

引擎与宿主都不得为通过测试改变真实行为：`--selftest` 真的走宿主往返，
不检测 strace/调试器，不伪造候选或上屏结果；宿主不可达就如实降级。

## 键位（当前实现）

| 键 | 行为 |
|----|------|
| 字母 | 输入拼音，候选随打随出 |
| 空格 | 上屏当前**高亮**的候选（左右键可改高亮） |
| 1~9 | 选当前页第 N 条 |
| Page Down / `=` | 下一页 |
| Page Up / `-` | 上一页 |
| 退格 | 删除光标前一个字母（逐字符） |
| Delete | 删除光标处的字母 |
| ← → | **有候选时左右挑选候选**；没有候选时移动拼音串内的光标 |
| Home / End | 光标跳到拼音串首/尾 |
| ↑ ↓ | 有候选时翻页，无候选时吞掉 |
| Esc | 取消当前组合 |
| 回车 | 不选候选，直接把输入的字母原样上屏（如 `nihao` → `nihao`） |
| `,` `.` `?` `!` 等 | 输出全角标点；正在组合时先上屏候选再输出标点 |
| `'`（组合中） | 拼音分隔符，如 `xi'an` → 西安 |
| 数字 `0`~`9` | **没有候选时一律原样输入**（不会变成组词）；有候选时 `1`~`9` 选词 |
| 其它符号（`|` `{` 等） | 原样交给应用，绝不送进引擎当拼音 |
| `A`~`Z`（Shift+字母） | 直接上屏该大写字母 |
| Shift（轻按一下） | 中/英切换；英文态所有按键直接交给应用 |

候选窗按微信输入法的形态渲染：**横向排列**、每页 5 条（跟随 `wetype config` 的 `page_size`）。
