# wetype-linux

微信输入法（WeType）在 Linux 上原生运行的研究与实现。

当前进度：**S01 完成**。S01 交付了一个纯 Python 标准库的 Mach-O 侦察工具，
把官方 macOS 包 `WeType.app` 的架构、段、导入导出、初始化器与 TLV 数量
完整打印出来，并建立了可复跑的验收基线。

## 重要约束

- 官方二进制只读使用，**不复制**腾讯的二进制、资源或词典进仓库。
- 本阶段只使用 Python 3 标准库；不联网、不安装第三方包。
- 不修改 `tests/accept/**` 与 `docs/stages/S01.md`；验收断言固定。
- 本阶段不执行 `git commit`，提交由项目 lead 完成。

## 环境

- Linux（本机内核可运行 Python 3）
- Python 3.9+（开发机实测 3.14.4）
- 本阶段不需要 `make` / `gcc`

官方 App 默认路径：

```text
/home/x/文档/wetype-core-3.0.2.689/WeType.app
```

可以用环境变量 `WETYPE_APP` 覆盖。

## 快速开始

以人类可读形式查看主程序：

```bash
python3 tools/machoinspect.py inspect \
  --app "/home/x/文档/wetype-core-3.0.2.689/WeType.app"
```

输出固定契约的 JSON：

```bash
python3 tools/machoinspect.py inspect \
  --app "/home/x/文档/wetype-core-3.0.2.689/WeType.app" --json
```

指定架构切片（默认 `x86_64`）：

```bash
python3 tools/machoinspect.py inspect \
  --app "/home/x/文档/wetype-core-3.0.2.689/WeType.app" --arch arm64
```

`--app` 也可以直接指向任意 Mach-O 文件。目录会被解析为
`Contents/MacOS/WeType`。

## 验收

```bash
# 固定验收：必须输出 S01 PASS
bash tests/accept/S01.sh

# 单元测试（自造 Mach-O 固件，不依赖官方 App）
python3 -m unittest discover -s tests/unit -p 'test_*.py'

# 本地总检查（单元测试 + CLI 冒烟 + 固定验收）
bash scripts/check.sh
```

`scripts/check.sh` 不依赖 `make`；如果找不到官方 App，会明确报错并退出
（不会把“没跑验收”伪装成通过）。只跑单元测试可直接用上面的 unittest
命令。`Makefile` 只是便捷入口，其目标与 `scripts/check.sh` 等价。

## 已测基线（WeType 3.0.2.689 / x86_64）

| 项目 | 数值 |
| --- | ---: |
| 段 | 5（`__PAGEZERO` / `__TEXT` / `__DATA_CONST` / `__DATA` / `__LINKEDIT`） |
| 动态库 | 80 |
| 未定义符号 | 4081 |
| 导出 | 20826 |
| `wxime_*` 导出 | 49 |
| 初始化器（`__mod_init_func`） | 1675 |
| TLV（`__thread_vars`） | 56 |

导入分类：`swift=2173`、`c=1225`、`cxx=332`、`objc=258`、`cf=61`、
`security=32`，合计 4081。

`dyld_info` 字节数：`rebase=80112`、`bind=97888`、`weak_bind=112560`、
`lazy_bind=115376`、`export=696256`。

更完整的格式说明和这些数字的来历见 [docs/01-macho.md](docs/01-macho.md)，
S01 交付报告见 [docs/stages/S01-report.md](docs/stages/S01-report.md)。

## 目录结构

```text
addon/                  输入法附加组件（后续阶段）
cli/                    命令行工具（后续阶段）
docs/
  01-macho.md           Mach-O 格式与本项目侦察方法
  stages/
    S01.md              S01 固定规格（不得修改）
    S01-report.md       S01 交付报告
packaging/              打包脚本（后续阶段）
scripts/
  check.sh              本地检查入口（bash，不依赖 make）
src/                    宿主实现（后续阶段）
tests/
  accept/S01.sh         固定验收脚本（不得修改）
  unit/                 单元测试
tools/
  machoinspect.py       Mach-O 侦察工具（纯标准库）
Makefile                便捷目标（本机无 make，未执行）
```

## 错误处理约定

`machoinspect` 对下列可预期错误统一写 stderr 并以退出码 `3` 结束，
不打印 Python traceback：

- `--app` 路径不存在，或 `.app` 中缺少 `Contents/MacOS/WeType`
- 输入不是 Mach-O
- fat 头损坏或切片范围非法
- 找不到请求的架构（默认要求 `x86_64`）

## 说明

本项目仅做互操作性研究。仓库不包含、也不会包含腾讯的二进制或词典；
`docs/` 中出现的只是文件名、符号名和统计数字。
