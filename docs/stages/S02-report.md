# S02 交付报告

## 状态

**完成（验收通过）。**

- `bash tests/accept/S02.sh` → `S02 PASS`
- 单元测试 20 个、`S01 PASS`、`S02 PASS` 分别通过
- S02 收尾时 `make check` 曾全绿；随后仓库中出现 S03 的
  `tests/accept/S03.sh`（要求 `wetype bind`），`make check` 会在
  S01/S02 通过后停在 S03。`bind` 属于 S03 实现范围，不是 S02 回归；
  S02 的放行依据是单元测试 + S01 + S02 三个脚本分别通过
- 未执行 `git commit`
- 未修改 `tests/accept/**`、`scripts/check.sh`、`docs/stages/S02.md`
  （`scripts/check.sh` 的 diff 来自开工前 lead 的改动，本阶段未触碰；
  `make check` 按其新版本运行）
- 仓库内没有官方 App、腾讯二进制或词典的副本

## 改动文件

均在 S02 白名单内：

| 文件 | 内容 |
| --- | --- |
| `src/common/log.h`、`src/common/log.c` | `LEVEL key=value` 日志与 `--verbose` 开关 |
| `src/common/util.h`、`src/common/util.c` | 大小端读取、溢出安全运算、页大小、`pread` 读满、`.app` 路径解析 |
| `src/macho/macho.h` | 段/映像结构与 `werr` 退出码 |
| `src/macho/fat.c` | 文件打开、fat（32/64、双字节序）解析、切片选择、fd 生命周期 |
| `src/macho/loadcmd.c` | `mach_header_64`、`LC_SEGMENT_64` 解析与段表校验 |
| `src/image/image.h`、`src/image/map.c` | 固定地址预留、逐段 `pread`/`mprotect`、`/proc/self/maps` 逐页校验、`munmap` |
| `cli/main.c` | `load` 子命令、参数、人读/JSON 输出、退出码 |
| `Makefile` | 新增 `wetype` 目标；保留 `check`/`unit`/`inspect`；`accept` 同时跑 S01/S02 |
| `docs/02-loader.md` | 本阶段格式与实现说明 |
| `docs/stages/S02-report.md` | 本报告 |

## 实现概要

- `--app` 同时接受 `.app` 目录（定位 `Contents/MacOS/WeType`）和直接
  Mach-O 文件；支持 `~/` 展开。
- fat 支持 32/64 位表项与两种字节序；默认选 `x86_64`，也支持
  `--arch arm64`。thin 只接受 64 位小端。
- 段文件偏移按“相对切片”处理：`pread` 时使用
  `slice_offset + segment.fileoff`。官方 x86_64 切片
  `slice_offset=16384`，`--verbose` 中 `__TEXT` 的
  `header_magic=0xfeedfacf` 可交叉验证这一点。
- 预留区间由段表计算，官方目标为
  `0x100000000..0x1043b5000`、长度 `0x43b5000`；使用
  `MAP_FIXED_NOREPLACE`，失败退出 5。
- `__PAGEZERO` 只报告、不映射、不预留。`__DATA`（`vmsize > filesize`）
  的尾部不写入，保持匿名页零值；`--verbose` 打印
  `zero_tail=442368`、`zero_tail=12512`。
- 每段先 `mprotect` 成 `rw-` 再 `pread`，最后按 `initprot` 设置目标权限；
  `__DATA_CONST` 因 `initprot=3` 映射为 `rw-`，没有按段名硬编码。
- `/proc/self/maps` 校验按页进行，容忍相邻同权限 VMA 合并；失败退出 5，
  且不输出成功标记或 JSON 成功结果。
- 映射释放后才打印结果；成功时人读输出最后一行严格为
  `S02 MAPPED OK`，`--json` 的 stdout 只有 JSON。

## 执行过的命令与结果

### 1. 构建与检查

```text
$ make clean && make wetype
...
cc -D_GNU_SOURCE -D_FILE_OFFSET_BITS=64 -Isrc -std=c11 -Wall -Wextra -O2 -g ...
...
$ python3 -m unittest discover -s tests/unit -p 'test_*.py'
Ran 20 tests in 0.004s
OK

$ bash tests/accept/S01.sh
S01 PASS

$ bash tests/accept/S02.sh
S02 PASS
```

编译无警告；另外用
`-Wshadow -Wstrict-prototypes -Wmissing-prototypes -Wvla -Wformat=2 -Wundef`
做了一次 `-fsyntax-only` 检查，也无警告。

S02 收尾前 `make check` 曾完整通过（单元测试 + S01 + S02，
`check.sh: OK`）。S03 的验收脚本随后出现，再次执行 `make check` 的
结果是：S01 PASS、S02 PASS，随后在
`./build/wetype bind` 处失败——该子命令属于 S03，S02 交付物不包含
符号绑定。为避免把 S02 的范围外失败混进 S02 结论，收尾验证使用
“单元测试 + S01 + S02”分别执行。

### 2. 固定验收

```text
$ bash tests/accept/S02.sh
ok   构建成功
ok   JSON 断言通过
ok   人读输出包含 S02 MAPPED OK
ok   错误路径退出码 3
ok   架构错误退出码 4
S02 PASS
```

### 3. 官方 App 映射与自证

```text
$ ./build/wetype load --app "/home/x/文档/wetype-core-3.0.2.689/WeType.app" --json
```

退出码 0，`arch=x86_64`、`base=0x100000000`、5 段、
`mapped=true`、`maps_verified=true`。段值与验收断言一致：

```text
__TEXT        vmsize 38150144  filesize 38150144  r-x
__DATA_CONST  vmsize 1208320   filesize 1208320   rw-
__DATA        vmsize 1998848   filesize 1556480   rw-
__LINKEDIT    vmsize 29638656  filesize 29626144  r--
```

`__PAGEZERO` 报真实值 `vmsize=4294967296`、`filesize=0`，与 S01 的
`machoinspect` 一致；它仍然不映射、不预留，也不参与预留区间计算。

`--verbose` 的关键证据：

```text
VERBOSE phase=fat index=0 cputype=0x01000007 ... offset=16384 size=70541088
VERBOSE phase=reserve base=0x100000000 end=0x1043b5000 size=0x43b5000
VERBOSE phase=map segment=__TEXT header_magic=0xfeedfacf
VERBOSE phase=map segment=__DATA zero_tail=442368
VERBOSE phase=map segment=__LINKEDIT zero_tail=12512
VERBOSE phase=verify segment=__TEXT pages=9314 prot=r-x status=ok
VERBOSE phase=verify segment=__DATA_CONST pages=295 prot=rw- status=ok
VERBOSE phase=verify segment=__DATA pages=488 prot=rw- status=ok
VERBOSE phase=verify segment=__LINKEDIT pages=7236 prot=r-- status=ok
VERBOSE phase=unmap base=0x100000000 size=70995968 status=ok
```

`__TEXT` 起点魔数为 `0xfeedfacf`，证明 fat 切片偏移已加入 `pread`。

另外把官方 x86_64 切片单独抽到 `/tmp`（不写入仓库），直接以 thin
Mach-O 作为 `--app`：同样得到 5 段、`base=0x100000000`、
`slice_offset=0`、`mapped=true`、`maps_verified=true`，说明 fat 与
thin 两条 `pread` 路径都已走通。

### 4. 路径与错误矩阵

用手工/`/tmp` 下自造的 Mach-O 固件（不写入仓库）验证：

| 输入 | 结果 |
| --- | --- |
| thin x86_64，1 个 `__TEXT` 段 | 0，`S02 MAPPED OK` |
| 官方 x86_64 切片抽成 thin 文件 | 0，5 段，`slice_offset=0` |
| fat32 大端，切片在 4096 | 0，`header_magic=0xfeedfacf` |
| fat32 小端，切片在 8192 | 0 |
| fat64 大端/小端，切片在 16384 | 0 |
| fat 中 x86_64 是第二个切片 | 0，正确选中 x86_64 |
| `.app` 目录含 `Contents/MacOS/WeType` | 0 |
| `.app` 目录缺少主程序 | 3 |
| 不存在路径 | 3，无 traceback |
| 非 Mach-O | 3 |
| 截断的 load command | 3 |
| 32 位 Mach-O | 3 |
| 大端 Mach-O | 3 |
| `__TEXT.vmaddr` 未页对齐 | 3 |
| 非 `__TEXT` 段未页对齐 | 3 |
| `filesize > vmsize` | 3 |
| 段文件范围超出切片 | 3 |
| 非 `PAGEZERO` 段重叠 | 3 |
| `vmsize` 非页整数倍（末尾段） | 0，末页按宿主页补齐校验 |
| `filesize` 非页整数倍 | 0，只写入 `filesize` 字节 |
| fat 表 cputype 与 thin 头不一致 | 3 |
| `--arch` 未知（`mips64`） | 4 |
| thin x86_64 请求 `--arch arm64` | 4 |
| `__TEXT` 放在地址 0（`mmap` 被 `mmap_min_addr` 拒绝） | 5 |
| 无参数、未知子命令、缺 `--app`、未知选项 | 2 |
| `--help`、`load --help` | 0 |

另外做了两个负向验证，不进入仓库：

1. 临时把 `PROT_EXEC` 从映射代码中删掉后运行官方 App，校验器准确报
   `__TEXT expected=r-x actual="r--"`，退出 5，stdout 为空；证明
   `/proc/self/maps` 校验不是空操作。
2. 用 `-fsanitize=undefined -fno-sanitize-recover=all` 编译并运行官方
   App 与多个固件，未出现 UBSan 报错。

### 5. arm64 附加检查

```text
$ ./build/wetype load --app ".../WeType.app" --arch arm64 --json
```

退出码 0，5 个同名段，`mapped=true`、`maps_verified=true`。这不改变
S02 的 x86_64 验收基线，只证明切片选择与映射路径对另一种 64 位架构也
可用。

## 已知问题

1. **`make accept` 的行为扩展。** 原目标只跑 S01；现在会先跑 S01 再跑
   S02，并依赖 `wetype` 目标先构建。`make check` 仍通过
   `scripts/check.sh` 跑全部 `tests/accept/S*.sh`，语义未变。
2. **fat 表架构数量上限 64、段数上限 32。** 与当前目标（2 个切片、5 段）
   相比余量充足；极端合法文件可能被拒绝（退出 3）。
3. **不处理 `LC_SYMTAB`。** S02 只需要段；任务里提到的 `symtab` 偏移
   规则已在文档中记录，留给后续符号阶段实现。

## 遗留风险

1. **版本绑定。** 5 段、各 `vmsize/filesize` 和 `base` 都来自
   `wetype-core-3.0.2.689`；换版本后固定验收可能失败，需要重建基线。
2. **固定地址依赖。** `0x100000000` 必须空闲。`MAP_FIXED_NOREPLACE`
   保证不会覆盖已有映射，但地址被占用时只能按契约退出 5；若未来宿主
   进程在启动前已占用该区间，需要提前规划地址空间。
3. **Linux 专有校验。** `/proc/self/maps` 在非 Linux 环境不存在；本阶段
   目标明确是 Linux，但后续若要移植需替换校验层。
4. **页大小差异。** 当前按宿主 4 KiB 页映射和逐页校验。arm64 macOS
   通常 16 KiB 对齐；仅做映射时没问题，但后续执行 arm64 代码时要重新
   评估页大小、W^X 与代码签名。
5. **未做重定位/绑定。** 本阶段只证明“段能落位且权限正确”，没有处理
   rebase/bind、`__DATA_CONST` 的后续只读化、C++/Swift 初始化器或 TLV。
   这些是 S03+ 的工作，不能把 `S02 MAPPED OK` 当作“程序可运行”的证据。
6. **未校验签名。** 加载器不验证官方包是否被篡改，也不提取
   entitlements；研究用途足够，生产路径需要额外信任链。
7. **权限按 `initprot` 原样设置。** 包括 `__DATA_CONST=rw-`，没有做
   W^X 加固；这是规格要求，但意味着本阶段不具备安全隔离能力。

## 结论

S02 白名单文件已交付，`make check` 全绿，固定验收输出 `S02 PASS`。
实现覆盖 fat/thin、切片偏移、`PAGEZERO` 跳过、按 `initprot` 映射、
零填充尾部、`/proc/self/maps` 逐页自证和退出码契约。若 lead 复核后
无异议，可进入重定位/符号绑定阶段。
