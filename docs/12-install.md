# 12 安装、运行时导入与自检（S12）

S12 把 S01–S11 散落的步骤收敛成一条命令：**装完就能打字**。安装器只做本地
文件操作，不联网、不下载、不重启 fcitx5，也不自动 `systemctl --user enable`。

## 1. 命令

```
wetype install [--app <WeType.app>] [--prefix <dir>] [--copy]
               [--no-plugin] [--no-autostart] [--enable-autostart] [--json]
wetype doctor  [--prefix <dir>] [--socket <path>] [--json]
wetype uninstall [--prefix <dir>] [--keep-config] [--json]
wetype version [--app <WeType.app>] [--json]
```

- `--prefix` 省略时用「已安装 prefix」，没有则 `~/.local`。
- `--app` 省略时用 `config.json` 里的 `app_path`（重复安装/修复）。
- `--json` 输出一行 JSON；失败时也会输出（`ok:false` 与 `error`）。
- 退出码沿用全局约定：用法错误 2，App 路径无效 3，完整性/安装失败 9。

## 2. 安装布局

| 路径 | 内容 |
|---|---|
| `<prefix>/bin/wetype` | 当前运行的可执行文件自身（`/proc/self/exe` 复制，0755） |
| `<prefix>/share/wetype-linux/config.json` | 安装配置 |
| `<prefix>/share/wetype-linux/runtime/runtime.json` | 运行时清单（模式、App、版本） |
| `<prefix>/share/wetype-linux/runtime/imeData.bundle/` | 仅 `--copy` 时存在 |
| `~/.local/lib/fcitx5/wetype.so` | fcitx5 插件库（用户级） |
| `~/.local/share/fcitx5/addon/wetype.conf` | fcitx5 addon 元数据 |
| `${XDG_CONFIG_HOME:-~/.config}/environment.d/wetype-fcitx5.conf` | 登录时设置 `FCITX_ADDON_DIRS` |
| `${XDG_CONFIG_HOME:-~/.config}/systemd/user/wetype-host.service` | 宿主开机自启 unit |
| `${XDG_CONFIG_HOME:-~/.config}/wetype-linux/install-prefix` | 安装 prefix 注册表 |

`config.json` 示例（实际是单行 JSON）：

```json
{
  "app_path": "/home/x/文档/wetype-core-3.0.2.689/WeType.app",
  "prefix": "/home/x/.local",
  "installed_at": 1790000000,
  "version": "0.45.0.weekly_release/2026.09.23.b2f7520b2",
  "runtime_dir": "/home/x/.local/share/wetype-linux/runtime",
  "mode": "import",
  "plugin": true,
  "autostart": true
}
```

### 2.1 导入而非复制

默认只把官方 App 的绝对路径写进 `config.json`，**不复制** 300 MB 资源。
`--copy` 才把 `imeData.bundle` 整目录复制到
`<prefix>/share/wetype-linux/runtime/imeData.bundle/`；复制完成后会再按
md5 校验一遍副本，失败同样退出 9。

### 2.2 引擎版本从哪来

`version` 不是写死的，也不是从 `Info.plist` 猜的：安装前用与 S04 `call`
完全相同的准备好映像（映射 → rebase → bind → 信号保护）调用
`wxime_get_version`，把真实返回串写进配置。`wetype version` 就是这条路径的
独立命令：

```
$ ./build/wetype version --app "$WETYPE_APP"
0.45.0.weekly_release/2026.09.23.b2f7520b2
```

## 3. 完整性校验

清单：`<app>/Contents/Resources/imeData.bundle/index.json`，每条带
`name`、`md5`、`in_ime_data` 等字段。

规则：

1. 只校验 `in_ime_data=true` 的条目；
2. 磁盘上存在的文件逐个算 MD5（流式读，不落临时文件）并与清单比较；
3. 缺失的文件计入 `missing`；其中 `bwcnmac.bin`、`bccn.bin`、
   `hpmac_base.bin`、`lmcnmac.bin` 缺失直接判失败；
4. md5 不匹配或读文件失败计入 `failed`，失败时列出文件名；
5. 校验数为 0 也判失败（不允许“没检查就算通过”）。

当前官方 App 的清单有 30 个 `in_ime_data=true` 条目，全部存在且 md5 一致。
安装和 `doctor` 都走同一个 `src/install/dicts.c`，不存在只给验收看的捷径。

## 4. fcitx5 插件与 env / systemd

插件安装沿用 `tools/install-fcitx5.sh --user` 的实测结论（见
`docs/08-fcitx5.md`）：fcitx5 5.1.19 **不搜索**用户级 lib 目录，必须靠
`FCITX_ADDON_DIRS` 或系统前缀。因此安装器写同样的三个文件，并写
`environment.d/wetype-fcitx5.conf`：

```
# wetype fcitx5 addon: fcitx5 只从系统前缀或 FCITX_ADDON_DIRS 找插件库。
FCITX_ADDON_DIRS=$HOME/.local/lib/fcitx5:${FCITX_ADDON_DIRS}
```

它下次登录生效；当前会话需要手动：

```
FCITX_ADDON_DIRS=$HOME/.local/lib/fcitx5 fcitx5 -r --replace
```

插件源文件的查找顺序：

1. `WETYPE_PLUGIN_SO` / `WETYPE_PLUGIN_CONF`；
2. 从 `/proc/self/exe` 推断的构建树
   （`build/fcitx5/wetype.so`、`data/wetype.conf`）；
3. 已安装到 `~/.local` 的副本（用安装后的 `wetype` 重装时）。

找不到就报错退出 9，并提示 `make fcitx5` 或 `--no-plugin`；不会静默跳过。

systemd unit（默认写入但不 enable）：

```ini
[Unit]
Description=WeType Linux host
[Service]
ExecStart=<prefix>/bin/wetype host --app "<app>" --socket %t/wetype-linux/host.sock
Restart=on-failure
[Install]
WantedBy=default.target
```

- 不执行 `systemctl --user enable`，只在非 JSON 输出里打印启用命令；
- `--enable-autostart` 才执行一次 `systemctl --user enable`，失败只告警，
  不影响安装结果；
- `--no-autostart` 不写 unit。

## 5. `wetype doctor`

体检项与真实数据来源：

| 项 | 数据来源 | 失败级别 |
|---|---|---|
| 配置 | 读 `<prefix>/share/wetype-linux/config.json` | 致命 |
| 运行时路径 | `config.runtime_dir`（缺省 `<prefix>/share/wetype-linux/runtime`）是否目录 | 致命 |
| App | `config.app_path` 是否目录、`Contents/MacOS/WeType` 是否存在 | 致命 |
| 词典 | 重新读 `index.json` 并逐个算 MD5（与安装同一实现） | 致命 |
| 可执行文件 | `<prefix>/bin/wetype` 是否普通文件且可执行 | 致命 |
| 插件 | `~/.local/lib/fcitx5/wetype.so` 与 addon `.conf` 是否都存在 | 致命（安装时要求插件） |
| 插件可被搜索 | 当前 `FCITX_ADDON_DIRS` / 系统前缀 / `environment.d` 文件内容 | 仅告警 |
| 宿主 socket | 默认 socket 是否存在并真的 `connect()` 一次 | 仅告警（可选） |
| 引擎版本 | `config.version` + 本次现场调用 `wxime_get_version` | 缺失/探测失败致命；版本漂移告警 |

- `--prefix` 省略时用注册表里的 prefix；注册表不存在则回退 `~/.local`。
- `--socket` 省略时用宿主默认 socket 路径（`$XDG_RUNTIME_DIR/wetype-linux/host.sock`，
  回退 `$HOME/.local/share/wetype-linux/run/host.sock`）。
- 任一致命项失败退出 9；仅告警不影响退出码。JSON 里同时给出 `errors` 与
  `warnings` 数组，便于脚本判断。

篡改检测示例（把 `app_path` 指向缺词典的假 App）：

```
$ wetype doctor --json; echo $?
9
# errors: ["缺少必需词典: hpmac_base.bin,bccn.bin,lmcnmac.bin,bwcnmac.bin", ...]
```

## 6. `wetype uninstall`

删除：

- `<prefix>/bin/wetype`（以及空了的 `<prefix>/bin`）；
- `<prefix>/share/wetype-linux/runtime`；
- `<prefix>/share/wetype-linux/config.json`（`--keep-config` 时保留）；
- `~/.local/lib/fcitx5/wetype.so`、`~/.local/share/fcitx5/addon/wetype.conf`；
- `environment.d/wetype-fcitx5.conf`；
- `systemd/user/wetype-host.service` 与 `default.target.wants/` 下的同名软链；
- 注册表 `wetype-linux/install-prefix`（`--keep-config` 时保留，`doctor`
  仍可定位 prefix）；
- 只删除空的插件/env/unit 目录，不碰用户的 `share/` 根目录。

**用户数据（常用语/剪贴板）任何情况下都不删除**：`--keep-config` 额外保留
`config.json` 与注册表。这是按验收脚本“卸载后用户数据保留”的要求做的保守选择
（`docs/stages/S12.md` 第 5 节与验收第 6 条存在措辞差异，见 S12 报告）。

## 7. 不联网

- 安装/体检/卸载只做本地文件与 `AF_UNIX` socket 操作；
- **没有实现下载分支**，因此不存在“默认关闭的下载开关”；
- 验收用 `strace -f -e trace=network` 确认没有 `AF_INET/AF_INET6/connect`。

## 8. 常见问题

- `找不到 fcitx5 插件 wetype.so`：先 `make fcitx5`；或 `--no-plugin`，
  之后 `doctor` 会把插件项标为“安装时跳过”的告警。
- 当前会话 fcitx5 看不到插件：`environment.d` 只在下一次登录生效，
  按第 4 节手动设置 `FCITX_ADDON_DIRS` 并重启 fcitx5。
- `doctor` 报插件未被搜索：检查 `FCITX_ADDON_DIRS`，或确认
  `environment.d/wetype-fcitx5.conf` 存在；这一项只是告警。
- 宿主没运行：`doctor` 只告警；需要 `wetype host --app <app>` 或
  `systemctl --user start wetype-host.service`。
- 重复安装是幂等的：文件按原子替换写入，校验和插件安装都会重跑。
