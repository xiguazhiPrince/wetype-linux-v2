# S01 交付报告

## 状态

**完成（验收通过）。**

- `bash tests/accept/S01.sh` → `S01 PASS`
- `python3 -m unittest discover -s tests/unit -p 'test_*.py'` → 20 个测试全部通过
- 未执行 `git commit`（按约定由 lead 提交）
- 未修改 `tests/accept/S01.sh`、`docs/stages/S01.md`
- 仓库内没有官方 App、腾讯二进制或词典的副本

## 改动文件

均在 S01 白名单内：

| 文件 | 内容 |
| --- | --- |
| `tools/machoinspect.py` | 纯 Python 标准库 Mach-O 侦察工具（fat/thin、段、符号、dyld info、export trie、JSON 契约、退出码 3） |
| `tests/unit/test_machoinspect.py` | 20 个单元测试，使用自造 Mach-O 固件，不依赖官方 App |
| `docs/01-macho.md` | Mach-O 结构、判定规则与 3.0.2.689 x86_64 实测基线 |
| `README.md` | 项目说明、快速开始、验收方式、目录结构与错误约定 |
| `Makefile` | `check` / `unit` / `accept` / `inspect` / `clean` 便捷目标（未执行） |
| `scripts/check.sh` | bash 检查入口，不依赖 make/gcc |
| `.gitignore` | Python 缓存、构建产物、编辑器/系统文件 |
| `docs/stages/S01-report.md` | 本报告 |

工作期间仓库中出现了 S02 的规格与验收文件；本阶段未读取或改动它们。

## 实现概要

- 仅使用 `argparse`、`json`、`os`、`struct`、`sys`、`dataclasses` 等标准库。
- 支持 universal（32/64 位 fat 头，含字节序识别）与 thin 64 位小端 Mach-O；
  fat 默认选 x86_64，`--arch x86_64|arm64` 可指定，thin 架构不匹配时报错。
- 解析 `LC_SEGMENT_64`（含 section）、`LC_SYMTAB`、`LC_DYSYMTAB`、
  `LC_DYLD_INFO(_ONLY)`、`LC_DYLD_EXPORTS_TRIE`、
  `LC_LOAD_DYLIB` / `LC_LOAD_WEAK_DYLIB` / `LC_REEXPORT_DYLIB` / `LC_ID_DYLIB`。
- 未定义符号判定：`(n_type & N_TYPE) == N_UNDF and n_value == 0`，跳过
  `N_STAB` 调试符号；按 `_$s` / `_OBJC_` / `__Z` / `_CF` / `_Sec`、`_kSec`
  前缀分类，其余归 `c`。
- `exports` 与 `wxime` 来自 export trie 的终端节点；没有 trie 时回退到
  “已定义外部符号”。本二进制两条路径恰好都得到 20826 / 49，可交叉验证。
- `inits = __mod_init_func size // 8`，`tlv = __thread_vars size // 24`，
  按 section 名跨段求和。
- 错误统一写 stderr 并以退出码 3 结束；不做 traceback 输出。

## 执行过的命令与结果

### 1. 环境

```text
$ python3 --version
Python 3.14.4
```

规格称本机没有 make/gcc，但实测当前 PATH 中存在 `/usr/bin/make`
（GNU Make 4.4.1）与 `/usr/bin/gcc`（gcc 15.2.0）。按任务要求
**没有运行 Makefile**；`scripts/check.sh` 也不依赖它们。这一点已在
“已知问题/遗留风险”中记录。

### 2. 对官方 App 的侦察

```text
$ python3 tools/machoinspect.py inspect \
    --app "/home/x/文档/wetype-core-3.0.2.689/WeType.app" --json
```

退出码 0，stdout 为合法 JSON，stderr 为空。关键结果：

```text
arch    = x86_64
base    = 0x100000000
counts  = dylibs 80 / undefined 4081 / exports 20826 /
          wxime_exports 49 / inits 1675 / tlv 56
imports = swift 2173 / c 1225 / cxx 332 / objc 258 / cf 61 / security 32
dyld    = rebase 80112 / bind 97888 / weak_bind 112560 /
          lazy_bind 115376 / export 696256
```

`imports` 六项之和为 4081，等于 `counts.undefined`。49 个 `wxime` 导出中
包含验收要求的 `wxime_get_version`、`wxime_create_session`、
`wxime_process_input`、`wxime_candidate_next`。

额外验证了 `--arch arm64`：输出 `arch=arm64`，counts 为
`dylibs=81 / undefined=4199 / exports=23076 / wxime_exports=49 /
inits=1741 / tlv=82`。该组数字不在 S01 验收范围内，仅证明切片选择生效。

也验证了 `--app` 直接指向 `Contents/MacOS/WeType` 文件，结果与 .app
目录一致，JSON 的 `app` 字段为文件绝对路径。

另外把 x86_64 切片单独抽到 `/tmp`（不写入仓库）后按 thin Mach-O 解析，
80/4081/20826/49/1675/56 与 fat 默认切片完全一致，验证了 thin 路径。

### 3. 单元测试

```text
$ python3 -m unittest discover -s tests/unit -p 'test_*.py'
....................
----------------------------------------------------------------------
Ran 20 tests in 0.004s

OK
```

测试覆盖：thin/fat 解析、默认 x86_64 选择（arm64 切片放在前面也不会选错）、
`--arch` 选择与不匹配、export trie 与符号表两种导出来源、导入分类、
init/TLV 数量、`.app` 目录定位、路径不存在、非 Mach-O、损坏 fat 头、
截断 load command、32 位拒绝、CLI JSON 契约、CLI 退出码 3 且无 traceback、
`--help` 正常退出。

### 4. 固定验收

```text
$ bash tests/accept/S01.sh
ok   单元测试通过
ok   --help 正常
ok   JSON 断言通过
ok   错误路径退出码 3 且无 traceback
ok   损坏输入退出码 3
S01 PASS
```

### 5. 本地总检查

```text
$ bash scripts/check.sh
== 单元测试 ==
== CLI 冒烟（--help）==
== 固定验收 tests/accept/S01.sh ==
...
S01 PASS
check.sh: OK
```

另外执行了 `bash -n scripts/check.sh`（语法 OK）和
`grep -nP '^\t' Makefile`（5 个 recipe 行均以制表符开头）。

### 6. 错误输入

```text
$ python3 tools/machoinspect.py inspect --app /nonexistent-wetype --json
machoinspect: error: 路径不存在: /nonexistent-wetype
退出码 3（stdout 为空，无 Traceback）

$ printf '\xca\xfe\xba\xbe\x00\x00\x00\x01' > /tmp/broken.bin
$ python3 tools/machoinspect.py inspect --app /tmp/broken.bin --json
machoinspect: error: fat 头损坏：架构表被截断
退出码 3
```

## 已知问题

1. **Makefile 未执行。** 任务明确要求“只写不跑”，因此只做了制表符与目标
   结构检查。当前机器其实有 make 4.4.1，若 lead 需要，可直接
   `make check` 复核（预期与 `scripts/check.sh` 等价）。
2. **仅支持 64 位小端 Mach-O。** 32 位、大端输入会以退出码 3 明确拒绝；
   目标 App 是 64 位，因此不影响 S01。
3. **`dysymtab` 只解析不使用。** JSON 契约没有对应字段，故仅做结构记录与
   边界校验；未用 `nextdefsym` 等字段做二次统计。
4. **整文件读入内存。** 解析 164 MB 文件时峰值内存约为文件大小量级；
   S01 够用，后续批量扫描可改 mmap。
5. 规格示例里 `__DATA.vmsize` 原先写的是 2007040；lead 已把验收断言修正为
   实测值 1998848（`0x1e8000`），实现按实测输出，未为旧值做任何特殊处理。
6. `scripts/check.sh` 在找不到官方 App 时会报错退出，而不是跳过验收；
   这样不会把“未执行验收”伪装成通过，但要求运行机器上有官方包。

## 遗留风险

1. **数字绑定版本。** 所有验收数字来自 `wetype-core-3.0.2.689`；换版本后
   `tests/accept/S01.sh` 很可能失败，需要重新建立基线。
2. **arm64 基线不同。** 若后续阶段转向 arm64，不能复用 x86_64 的
   4081/20826/1675/56 等数字，必须重新跑工具。
3. **export trie 只统计名字。** 未解析终端里的 flags、地址、重导出序号和
   stub/resolver；S02+ 做符号绑定/调用约定分析时需要补全。
4. **不校验签名与 entitlements。** 工具不判断官方包是否被篡改，也不提取
   entitlements；这对“能否在 Linux 复用”不是充分证据。
5. **环境漂移。** 规格假设没有 make/gcc，实测已有；另外工作期间出现了
   S02 的规格与验收文件。S01 的检查链路刻意不依赖它们，但仍建议 lead
   确认这些变化是预期的。
6. **路径依赖。** 默认 App 路径含中文目录，脚本与 Makefile 均已加引号；
   非默认安装位置需设 `WETYPE_APP`。

## 结论

S01 的白名单文件已全部交付，固定验收与单元测试均通过，未执行提交。
若 lead 复核后无异议，可直接进入下一阶段。
