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
| S14 | 网络基础与官方传输层 | 暂停 |
| S09+ | 输入方案、工具、沙箱、界面、打包、联网 | 待开始 |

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

## 运行时数据

正式安装后会写入 `~/.local/share/wetype-linux/`（运行时映像、词库、日志）与
`~/.config/wetype-linux/config.json`。当前阶段不写任何用户目录。
