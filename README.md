# wetype-linux

微信输入法（WeType）macOS 引擎在 Linux 上**自研宿主**的研究与实现。
不使用 WeTypeX 等第三方适配层；加载器、垫片、前端、网络桥都由本项目编写。

## 当前进度

| 阶段 | 内容 | 状态 |
|---|---|---|
| S01 | Mach-O 侦察工具（`tools/machoinspect.py`） | 完成 |
| S02 | 映像映射（`wetype load`） | 完成 |
| S03 | 重定位、符号绑定与陷阱 | 完成 |
| S04 | 调用官方导出函数（`wetype call`） | 完成 |
| S05 | 引擎初始化（`wetype init`） | 完成 |
| S06 | 运行时适配（libc++16、诊断、断网） | 完成 |
| S06b | 词典装载（`wetype dicts`） | 完成 |
| S06c | 会话构造与候选（`wetype type`） | 完成 |
| S07 | 常驻宿主与本地 IPC（`wetype host`） | 完成 |
| S08 | fcitx5 插件（X11/KDE） | 完成 |
| S08b | IBus 引擎（GNOME Wayland） | 完成 |
| S09 | 本地常用语与剪贴板历史 | 完成 |
| S10 | 隔离、自愈与断网沙箱 | 完成 |
| S11 | fcitx5 原生配置页与输入选项 | 完成 |
| S12 | 安装包与运行时导入 | 完成 |
| S13 | 性能打磨 | 完成 |
| S14+ | 联网与生态（云候选、跨设备同步、语音、AI） | 暂停 |

当前版本：**v0.1.0**（第一个可日常使用的版本，见 [CHANGELOG.md](CHANGELOG.md)）。

## 重要约束

- 官方二进制只读使用，**不复制**腾讯的二进制、资源或词典进仓库。
- 本项目的验证脚本（`tests/accept/**`）与阶段说明书（`docs/stages/**`）由 lead 固定，实现者不得修改。
- 每个阶段以可执行验收脚本为准，全部通过才允许提交。
- 默认不联网；联网能力在后续阶段单独引入。

## 环境

- Linux x86-64（开发机 Ubuntu 26.04）
- gcc 15 / make 4.4（S02 起需要）
- Python 3.9+（S01 工具链，实测 3.14）

官方 App 默认路径：`/home/x/文档/wetype-core-3.0.2.689/WeType.app`，可用 `WETYPE_APP` 覆盖。

## 快速开始

```bash
make                 # 构建 build/wetype
make check           # 单元测试 + 全部历史验收脚本

python3 tools/machoinspect.py inspect --app "$WETYPE_APP"          # 侦察
./build/wetype load --app "$WETYPE_APP" --json                      # 映射并自证
```

## 目录

```
src/common/   日志与工具
src/macho/    fat / load command / 符号表解析
src/image/    映像映射（后续：重定位、绑定）
cli/          wetype 命令行
tools/        Python 侦察与运行时准备工具
tests/unit/   单元测试
tests/accept/ 每阶段固定验收脚本（lead 维护）
docs/         格式笔记、阶段说明书与交付报告
```

## 安装与使用

```bash
make                                   # 构建
tools/fetch-llvm16.sh                 # 若缺 libc++16 运行时，先取一次
./build/wetype install --app "$WETYPE_APP"   # 安装到 ~/.local
./build/wetype doctor --json           # 体检（词典 md5 会现场重算）

# GNOME Wayland：把 IBus 引擎加进输入源
gsettings set org.gnome.desktop.input-sources sources "[('xkb','us'),('ibus','wetype')]"
# 之后 Super+空格 切换到「微信输入法」，打 nihao 试试
```

- **IBus 引擎**（GNOME Wayland 唯一可行路径）：安装到 `~/.local/lib/wetype/ibus-engine-wetype`，
  组件描述写到 IBus 组件目录，并写 `environment.d` 声明 `IBUS_COMPONENT_PATH`
  （IBus 1.5.34 只扫系统目录，用户目录必须显式加入）。
- **fcitx5 插件**（X11/KDE）：安装到 `~/.local/lib/fcitx5/wetype.so`。
  注意 `FCITX_ADDON_DIRS` 是**替换**语义，必须把系统前缀一起列上，否则 dbus/rime 等 addon 会加载失败。
- **宿主**：`wetype host` 是「监督进程 + 沙箱里的引擎子进程」，可作为 systemd 用户服务开机自启。

更多细节：`docs/07-host.md`（宿主协议）、`docs/08b-ibus.md`（IBus 引擎）、
`docs/12-install.md`（安装器）、`docs/13-performance.md`（性能）。

## 运行时数据

- `~/.local/share/wetype-linux/`：运行时映像、引擎状态、用户词库、常用语与剪贴板历史
- `~/.local/lib/wetype/`：IBus 引擎
- `~/.local/lib/fcitx5/`、`~/.local/share/fcitx5/addon/`：fcitx5 插件与元数据
- `~/.config/environment.d/wetype-*.conf`：让 fcitx5 / IBus 找到插件的环境声明
- `~/.config/systemd/user/wetype-host.service`：宿主自启单元

`wetype uninstall` 会清理上述安装产物；**用户数据（常用语、剪贴板、配置）永不删除**。
