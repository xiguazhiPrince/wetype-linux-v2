# S12 报告：安装、运行时导入与自检

## 状态

**PASS。** 最终代码上 `bash tests/accept/S12.sh` 通过，`make check`
（S01–S11）通过。实现未修改 `tests/accept/**`、`scripts/check.sh`、
`tests/accept/ACTIVE`、`docs/stages/S12.md`，未执行 `git commit`。

## 验收记录

### S12 验收（最终代码）

```
$ bash tests/accept/S12.sh
ok   构建成功
ok   install 成功
ok   安装产物齐全
ok   doctor 体检通过（词典校验 >=20，0 失败）
ok   篡改/缺失检测生效（doctor 退出 9 并指出问题）
ok   重复安装幂等，doctor 仍通过
ok   卸载清理干净
ok   无网络系统调用
S12 PASS
```

### 历史阶段回归

```
$ make check
（单元测试 + S01–S11 全部 PASS）
check.sh: OK
```

### 额外自查（不在验收脚本里）

1. **`--copy` 模式**：把 294 MB 的 `imeData.bundle` 复制进运行时目录，复制后
   再按 md5 校验一遍副本（30/30 通过）；随后把副本里的 `bccn.bin` 改一个字节，
   `doctor` 退出 9，`dicts.failed_files=["bccn.bin"]`。
2. **`--no-plugin --no-autostart`**：`doctor` 仍返回 0，`plugin.required=false`，
   `warnings` 里明确写“安装时跳过 fcitx5 插件（--no-plugin）”。
3. **默认 prefix**：隔离 HOME 下不写 `--prefix`，安装到 `~/.local`，随后
   `wetype version` 不带 `--app` 能读到配置里的 App 并返回引擎版本。
4. **`--keep-config` 卸载**：`config.json` 与注册表保留，runtime/二进制/插件/
   env/systemd unit 全部删除；之后 `doctor` 能定位到 prefix，并因 runtime 与
   二进制缺失退出 9（符合“卸载后不再健康”的预期）。
5. **`--enable-autostart` 失败路径**：隔离会话里 `systemctl --user enable`
   退出码 1，安装仍返回 0，`autostart.warning` 如实记录，不静默吞掉。
6. **无配置 `doctor`**：退出 9，明确报 `config.json 不存在或无法解析`。

## 改动文件与职责

新增：

| 文件 | 职责 |
|---|---|
| `src/common/md5.{c,h}` | 最小 MD5（RFC 1321，流式 + 一次性），用清单里的 md5 校验词典；已用 RFC 测试向量自测 |
| `src/install/install.h` | 安装/体检/卸载的公共类型与入口 |
| `src/install/internal.h` | 安装器内部路径、文件、JSON、插件源、systemd、socket 工具声明 |
| `src/install/common.c` | 上述工具实现：`mkdir -p`、原子写、文件/目录树复制与删除、扁平 JSON 读写、fcitx5 插件源查找、systemd unit 写入与 `systemctl --user enable`、AF_UNIX 连接测试 |
| `src/install/config.c` | 默认 prefix、注册表、`prefix` 绝对化、`config.json` 读取 |
| `src/install/dicts.{c,h}` | 解析 `index.json`，按 `md5` 校验 `in_ime_data=true` 的文件，统计 checked/failed/missing 与必需词典缺失 |
| `src/install/install.c` | `wetype install`：校验、运行时导入/复制、写 config、装二进制、装插件、写 env/unit、写注册表、JSON/人类输出 |
| `src/install/doctor.c` | `wetype doctor`：逐项体检、致命/告警分级、JSON/人类输出、退出码 9 |
| `src/install/uninstall.c` | `wetype uninstall`：清理产物、`--keep-config` 语义、JSON/人类输出 |
| `docs/12-install.md` | 安装器使用与设计说明 |
| `docs/stages/S12-report.md` | 本报告 |

修改：

| 文件 | 改动 |
|---|---|
| `Makefile` | `WETYPE_SRCS` 加入 md5 与 6 个 install 源文件 |
| `cli/main.c` | 新增 `install` / `doctor` / `uninstall` / `version` 子命令与参数解析；把 `prepared_open` 拆成 `prepared_open_app(prep, app, arch)`；新增 `engine_probe_version()`（与 S04 `call` 同一条映射/绑定/信号保护路径读取 `wxime_get_version`）；更新 usage |

未改动：`tests/accept/**`、`scripts/check.sh`、`tests/accept/ACTIVE`、
`docs/stages/S12.md`、`tools/install-fcitx5.sh`。

## `doctor` 每项检查的真实数据来源

| 检查项 | 数据来源 | 级别 |
|---|---|---|
| `config` | 读 `<prefix>/share/wetype-linux/config.json`（prefix 来自注册表/`--prefix`/`~/.local`） | 致命 |
| `runtime` | `config.runtime_dir`（缺省 `<prefix>/share/wetype-linux/runtime`）经 `stat()` 是否目录；并读 `runtime.json` 交叉检查 mode/app | 目录缺失致命；清单不一致仅告警 |
| `app_path` | `config.app_path` 是否目录；`util_path_resolve_app()` 解析出的 `Contents/MacOS/WeType` 是否存在 | 致命 |
| `dicts` | 现场重新读 `<app>/Contents/Resources/imeData.bundle/index.json`，对每个 `in_ime_data=true` 且存在的文件流式计算 MD5；缺失/不匹配/必需词典缺失都列出 | 致命 |
| `binary` | `<prefix>/bin/wetype` 是否普通文件且带执行位 | 致命 |
| `plugin` | `~/.local/lib/fcitx5/wetype.so`、`~/.local/share/fcitx5/addon/wetype.conf` 是否存在；安装时 `--no-plugin` 则降级为告警 | 致命（插件被要求时） |
| `plugin.searchable` | 依次检查当前 `FCITX_ADDON_DIRS`、系统前缀 `/usr/lib/x86_64-linux-gnu/fcitx5/wetype.so`、`environment.d/wetype-fcitx5.conf` 内容；`covered_by` 如实写 `FCITX_ADDON_DIRS`/`system`/`environment.d`/`none` | 仅告警 |
| `socket` | 默认/显式 socket 路径是否存在；存在则真的 `socket(AF_UNIX)+connect()` 一次 | 仅告警（可选） |
| `engine.version` | `config.json` 里安装时真实调用 `wxime_get_version` 的结果 | 缺失/探测失败致命 |
| `engine.probe` | 本次 `doctor` 用 `prepared_open_app` + `wcall_cstring` 现场调用 `wxime_get_version`；与配置值不同则告警“建议重新 install” | 失败致命（有 App 时） |
| `autostart` | `config.autostart` 与 unit 文件是否存在 | 仅告警 |

JSON 里 `ok` 由 `errors` 是否为空决定；`errors` 为空才返回 0，否则 9。
判断逻辑与人类输出共用同一份状态结构，没有“JSON 一套、文本一套”的分叉。

## 卸载删除了哪些路径

`wetype uninstall --prefix <p>`：

- `<p>/bin/wetype`，以及空了的 `<p>/bin`
- `<p>/share/wetype-linux/runtime`（递归）
- `<p>/share/wetype-linux/config.json`（`--keep-config` 时保留）
- `<p>/share/wetype-linux`（仅当删除后为空）
- `~/.local/lib/fcitx5/wetype.so`
- `~/.local/share/fcitx5/addon/wetype.conf`
- `~/.config/environment.d/wetype-fcitx5.conf`
- `~/.config/systemd/user/wetype-host.service`
- `~/.config/systemd/user/default.target.wants/wetype-host.service`（enable 产生的软链）
- `~/.config/wetype-linux/install-prefix`（`--keep-config` 时保留）
- 上述插件/env/unit 目录仅当为空时删除

**不删除**用户数据（`$XDG_DATA_HOME/wetype-linux` 或
`~/.local/share/wetype-linux` 下的常用语/剪贴板）；也不删除 `~/.local/share`
本身。`config.json` 的 `runtime_dir` 若被篡改到 prefix 之外，卸载会忽略它并
给出告警，避免误删任意目录。

## 发现的规格/脚本问题

1. **`--keep-config` 与“用户数据保留”的措辞不一致。**
   `docs/stages/S12.md` 第 5 节说 `--keep-config` 保留 config 与用户数据，
   暗示默认卸载会删除用户数据；但同一阶段说明的验收第 6 条写的是
   “`uninstall` 退出 0，上述产物被删除（**用户数据保留**）”。
   实现选择：**任何情况下都不删除常用语/剪贴板**，`--keep-config` 只额外
   保留 `config.json` 与 prefix 注册表。这与验收第 6 条一致，也避免卸载误删
   用户内容。请 lead 确认是否要把默认行为改成删除用户数据（不建议）。
2. **`wetype version` 在 S12 之前并不存在。**
   `docs/stages/S12.md` 第 1 节要求 `version` 取 “`wetype version` 的引擎版本串”，
   但 S01–S11 没有这个子命令。本次在 `cli/main.c` 补了
   `wetype version [--app] [--json]`，与安装/体检共用同一条
   `prepared_open_app + wxime_get_version` 路径。属于补齐规格引用，不是另起一套。
3. **“调用既有插件安装逻辑”的实现方式。**
   `docs/stages/S12.md` 第 2 节写“调用既有插件安装逻辑（`--user` 语义）”。
   安装后的 `<prefix>/bin/wetype` 可能已经不在仓库里，无法可靠找到
   `tools/install-fcitx5.sh`；因此 C 安装器直接实现了与该脚本完全相同的
   `--user` 布局（`.so`、addon `.conf`、`environment.d` 内容逐字节一致），
   脚本保留给单独使用。若 lead 要求字面上必须 exec 该脚本，需要额外约定
   脚本路径（例如 `WETYPE_REPO`），请确认。
4. **`doctor` 的 prefix 发现方式是新加的约定。**
   规格里 `doctor` 没有 `--prefix`，验收却先 `install --prefix <tmp>` 再直接
   `./build/wetype doctor`。本次增加 `~/.config/wetype-linux/install-prefix`
   注册表（安装时写入）并让 `doctor`/`uninstall`/`version` 读取；同时支持
   `doctor --prefix` 显式覆盖。这是规格未写明的必要机制。
5. **`FCITX_ADDON_DIRS` 的“覆盖”判定包含 `environment.d`。**
   规格写 `doctor` 检查 “`FCITX_ADDON_DIRS` 或系统前缀能覆盖插件”。本机
   `environment.d` 要下次登录才生效，如果把“当前进程没设环境变量”判致命，
   刚装完的 `doctor` 永远失败。因此把 `environment.d` 文件存在且内容正确
   也算“有覆盖途径”，但 `covered_by` 明确写 `environment.d`，并在
   `search_detail` 里提示当前会话需手动设置；真正没任何途径时只告警。
6. **README 已过期（不在本阶段允许改动范围）。**
   `README.md` 里 S12 状态仍是“进行中”、运行时数据路径写的是
   `~/.config/wetype-linux/config.json`、并写“当前阶段不写任何用户目录”，
   都与 S12 实际行为不符。README 不在 `docs/stages/S12.md` 的允许改动列表里，
   本次没有改，建议 lead 合入时同步更新。
7. **验收脚本自身使用 `/tmp`。**
   `tests/accept/S12.sh` 把构建日志写到 `/tmp/s12-build.log`，隔离 HOME 与
   prefix 也建在 `/tmp`（`mktemp -d /tmp/wetype-s12.XXXXXX`）。这不是实现代码
   的行为，脚本由 lead 维护，未修改；实现侧所有临时文件都落在目标目录内
   （同目录 `.tmp.<pid>` 后 `rename`），没有往 `/tmp` 写任何东西。考虑到本机
   `/tmp` 是带配额 tmpfs，提醒一下脚本的日志/临时目录也受同一配额约束。
8. **`index.json` 的 `in_ime_data=false` 条目。**
   当前官方清单 30 条全部为 `true`，校验数正好 30。实现按规格只校验
   `true` 的条目；若未来清单把必需词典标成 `false`，`doctor` 会报必需缺失
   （实现里必需文件独立检查），不会静默放过。

## 已知限制

- 插件源必须在构建树或已安装副本里；从别的目录单独拷贝 `wetype` 二进制运行
  `install` 时，需要 `WETYPE_PLUGIN_SO`/`WETYPE_PLUGIN_CONF` 或 `--no-plugin`。
- `--copy` 只复制 `imeData.bundle`，不复制 Mach-O 引擎本体（规格如此）；
  官方 App 仍必须在 `config.app_path` 存在，宿主才能启动。
- `doctor` 每次都会重新计算约 300 MB 词典的 MD5（本机约 0.5–0.6 秒），
  换来了“体检就是现场校验”的真实性；没有做结果缓存。
- 安装注册表只记录最后一次安装的 prefix；多 prefix 并存时 `doctor` 需显式
  `--prefix`。
- 当前会话的 fcitx5 仍需要用户手动设置 `FCITX_ADDON_DIRS` 并重启，安装器
  按 S08 结论不触碰正在运行的 fcitx5。
