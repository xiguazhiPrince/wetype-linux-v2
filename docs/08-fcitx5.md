# 08 fcitx5 插件

S08 把 S07 的常驻宿主（`wetype host`，Unix socket + ndjson）接到 fcitx5：按键由
fcitx5 插件转给宿主，候选窗显示候选，选词上屏。

## 1. 结构

```
fcitx5 ── InputMethodEngineV2（src/fcitx5/）
            │  keyEvent / 候选窗 / 预编辑
            ▼
        IPC 客户端（src/client/，纯 C，无 fcitx5 依赖）
            │  ndjson over AF_UNIX
            ▼
        wetype host（S07）── 引擎会话、候选、选词
```

- 每个 fcitx5 `InputContext` 一个宿主会话，用 `InputContextProperty` 保存；
  输入上下文销毁时发 `close` 并断开连接。
- 插件只在用到时连接宿主；宿主不在时 fcitx5 输入回退为不处理。

## 2. 构建

```
make -s fcitx5          # 产出 build/fcitx5/wetype.so
```

fcitx5 5.1.19 的头文件要求 C++20，插件目标用 `-std=c++20`；客户端库本身是纯 C。

## 3. 安装位置与 fcitx5 的搜索路径

**实测结论（fcitx5 5.1.19）：fcitx5 不搜索任何用户级 lib 目录。**
把 `wetype.so` 放到下列任一位置都不会被加载：

- `~/.local/lib/fcitx5/`
- `~/.local/share/fcitx5/lib/`
- `~/.local/share/fcitx5/addon/`（这里只放 `.conf`）
- `~/.local/share/fcitx5/`

实际只认两个来源：

1. **编译期前缀**：`/usr/lib/x86_64-linux-gnu/fcitx5/`（系统级安装）；
2. **环境变量 `FCITX_ADDON_DIRS`**（冒号分隔的目录列表，追加在系统前缀之后）。

所以：

- `tools/install-fcitx5.sh --user`（默认）
  - `.so` → `~/.local/lib/fcitx5/wetype.so`
  - `.conf` → `~/.local/share/fcitx5/addon/wetype.conf`
  - 写 `~/.config/environment.d/wetype-fcitx5.conf`：
    ```
    FCITX_ADDON_DIRS=$HOME/.local/lib/fcitx5:${FCITX_ADDON_DIRS}
    ```
    供**下次登录**生效；
  - 当前会话必须手动重启 fcitx5（脚本不自动执行，避免打断输入）：
    ```
    FCITX_ADDON_DIRS=$HOME/.local/lib/fcitx5 fcitx5 -r --replace
    ```
- `tools/install-fcitx5.sh --system`（需要 root）
  - `.so` → `/usr/lib/x86_64-linux-gnu/fcitx5/wetype.so`
  - `.conf` → `/usr/share/fcitx5/addon/wetype.conf`
  - 非 root 时脚本前台调用 `sudo` 让用户输入密码；**不使用 `pkexec`**
    （本机实测 `pkexec` 会无响应挂起）。

装完可用隔离实例验证（不影响正在运行的 fcitx5）：

```
FCITX_ADDON_DIRS=$HOME/.local/lib/fcitx5 \
    dbus-run-session -- fcitx5 -D --ui=none --verbose='*=4' 2>&1 | grep wetype
```

应看到 `Loaded addon wetype` 和
`Found 1 input method(s) in addon wetype`。

## 4. 运行前提

宿主必须已经在跑：

```
wetype host --app /path/to/WeType.app
```

默认 socket：`$XDG_RUNTIME_DIR/wetype-linux/host.sock`；没有该变量时
`$HOME/.local/share/wetype-linux/run/host.sock`。插件可用环境变量
`WETYPE_SOCKET` 覆盖（fcitx5 进程的环境）。

排障：

```
wetype selftest --socket "$XDG_RUNTIME_DIR/wetype-linux/host.sock" --json
```

成功输出 `{"ok":true,...,"candidates":[...],"committed":"你好"}`。

## 5. 人工验收清单

以下步骤需要真实桌面环境（自动化测试无法断言候选窗与上屏）：

1. `make -s fcitx5`，确认 `build/fcitx5/wetype.so` 存在。
2. `wetype host --app <WeType.app>` 启动宿主，看到 `{"ready":true,...}`。
3. `tools/install-fcitx5.sh --user` 安装插件，记下脚本打印的路径。
4. **设置 `FCITX_ADDON_DIRS` 并重启 fcitx5**（当前会话不会自动读到
   environment.d，下次登录才自动生效）：
   ```
   FCITX_ADDON_DIRS=$HOME/.local/lib/fcitx5 fcitx5 -r --replace
   ```
   若不确定是否生效，先跑第 3 节末尾的隔离验证命令，看到
   `Loaded addon wetype` 再继续。
5. 打开 fcitx5 配置工具（`fcitx5-configtool`），在输入法列表里添加
   「微信输入法」并置顶或选中。
6. 在任意可输入文本框里切到「微信输入法」。
7. 输入 `nihao`：
   - 预编辑区显示 `nihao`；
   - 候选窗出现「你好」（第 1 条），以及「你号」「拟好」等。
8. 按空格：文本框上屏「你好」，候选窗与预编辑清空。
9. 再输入 `nihao`，按 `Esc`：预编辑与候选窗清空，不上屏。
10. 再次输入 `nihao`，按数字键 `1` 或鼠标点第 1 条：上屏「你好」。

## 6. 已知限制

- 宿主没有实现退格：组合中按 Backspace 会清空当前组合（reset），不是逐字删除。
- 只把前 32 条候选交给 fcitx5，候选窗分页 10 条；数字键 1–9 选当前页前 9 条。
- 云候选/联网不可用（宿主断网）。
- 未做词库/用户词记忆的本地持久化（沿用引擎默认）。

## 7. 工程原则

宿主与插件都不得为通过测试改变真实行为：不检测 strace/调试器、不过滤日志、
不伪造符号；可观测到的就是实际发生的。
