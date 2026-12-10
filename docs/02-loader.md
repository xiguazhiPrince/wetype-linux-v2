# S02 加载器：把官方 Mach-O 段映射进进程

本文记录 S02 阶段用 C 实现的 `build/wetype load`：它读取官方
`WeType.app` 的 x86_64 切片，按 `LC_SEGMENT_64` 的 `vmaddr`/`fileoff`
把各段映射进当前 Linux 进程，并用 `/proc/self/maps` 自证地址范围与权限。
本阶段**不**做重定位、符号绑定、dyld 模拟，也不执行目标代码。

## 1. 代码结构

| 文件 | 职责 |
| --- | --- |
| `cli/main.c` | 子命令与参数解析、JSON/人读输出、退出码 |
| `src/common/log.[ch]` | `LEVEL key=value` 格式的 stderr 日志；`--verbose` 开关 |
| `src/common/util.[ch]` | 大小端读取、溢出安全运算、页大小、`pread` 读满、`.app` 路径解析 |
| `src/macho/macho.h` | 段/映像数据结构、`werr` 退出码枚举 |
| `src/macho/fat.c` | 打开文件、fat 头解析与切片选择、thin/fat 分发、fd 生命周期 |
| `src/macho/loadcmd.c` | `mach_header_64` 与 `LC_SEGMENT_64` 解析、段表合法性校验 |
| `src/image/image.h` | `wimage` 预留区状态与映射/校验接口 |
| `src/image/map.c` | `mmap` 预留、逐段 `pread`/`mprotect`、`/proc/self/maps` 逐页校验、`munmap` |

只依赖 Linux 内核接口和 libc；没有第三方库、没有联网。

## 2. 输入与切片选择

### 2.1 `.app` 目录或 Mach-O 文件

`--app` 的处理规则：

- 如果路径是目录，主程序固定为 `<dir>/Contents/MacOS/WeType`；
- 如果路径是普通文件，直接作为 Mach-O 读取；
- 其他类型（FIFO、设备、不存在的路径等）以退出码 3 结束。

相对路径按当前工作目录解析；支持开头的 `~/`。

### 2.2 fat / thin

加载器识别以下 fat 头，并按需处理大小端：

| 文件开头字节 | 含义 | 表项大小 |
| --- | --- | ---: |
| `ca fe ba be` | fat，32 位表项，大端 | 20 |
| `be ba fe ca` | fat，32 位表项，小端 | 20 |
| `ca fe ba bf` | fat，64 位表项，大端 | 32 |
| `bf ba fe ca` | fat，64 位表项，小端 | 32 |

thin 只接受 64 位小端 Mach-O（`cf fa ed fe`，即 `MH_MAGIC_64`）。
32 位、大端、非 Mach-O 输入都以退出码 3 拒绝。`--arch` 支持
`x86_64`（默认）和 `arm64`；fat 中找不到请求的 cputype、或 thin 的
cputype 与请求不一致时，以退出码 4 结束。

### 2.3 fileoff 相对切片，而不是相对整个文件

这是 S02 最容易写错的一层：

- fat 表项里的 `offset` 是切片在**整个文件**中的绝对偏移；
- 切片内部 load command 记录的所有文件偏移（`segment.fileoff`、
  `LC_SYMTAB.symoff/stroff` 等）都**相对切片起点**。

因此实际读文件时必须做一次换算：

```text
absolute_file_offset = slice_offset + segment.fileoff
```

`fat.c` 把 `slice_offset` 保存在 `wmacho` 中；`image/map.c` 在每次
`pread` 前加上它。官方 x86_64 切片的 `slice_offset` 是 `16384`，
`__TEXT.fileoff = 0`，所以 `__TEXT` 实际从文件偏移 16384 开始读。

可以用 `--verbose` 的这行日志自查换算是否生效：

```text
VERBOSE phase=map segment=__TEXT header_magic=0xfeedfacf
```

映射后的 `__TEXT` 起点应当正好是 thin Mach-O 头。若漏加
`slice_offset`，这里会读到 fat 头或文件开头的字节，魔数就不会是
`0xfeedfacf`。

## 3. 段解析与校验

`loadcmd.c` 读取 `mach_header_64` 后遍历全部 load command，只处理
`LC_SEGMENT_64`（`0x19`），并做以下检查：

1. `slice_size >= 32`，切片范围在文件内；
2. `ncmds` 在 1..10000，`sizeofcmds` 不超过切片剩余空间和 16 MiB；
3. 每个命令 `cmdsize >= 8` 且不越界；
4. `LC_SEGMENT_64` 的 `cmdsize >= 72`，section 表
   `72 + nsects * 80` 不超过命令长度；
5. `fileoff + filesize <= slice_size`（使用溢出安全加法）；
6. `filesize <= vmsize`；
7. 至少有一个 `__TEXT` 段，`base = __TEXT.vmaddr`；
8. 所有非 `__PAGEZERO` 段的 `vmaddr` 页对齐，且不重叠、不低于 `base`。

段表最多保存 32 段（`WMACHO_MAX_SEGMENTS`）。官方程序只有 5 段，
该上限对当前目标足够，同时避免恶意输入无限占用内存。

原始段表如下（`__PAGEZERO` 的 `vmsize` 是 4 GiB）：

| 段 | vmaddr | vmsize | fileoff | filesize | initprot |
| --- | ---: | ---: | ---: | ---: | --- |
| `__PAGEZERO` | `0x0` | 4294967296 | 0 | 0 | `---` |
| `__TEXT` | `0x100000000` | 38150144 | 0 | 38150144 | `r-x` |
| `__DATA_CONST` | `0x102462000` | 1208320 | 38150144 | 1208320 | `rw-` |
| `__DATA` | `0x102589000` | 1998848 | 39358464 | 1556480 | `rw-` |
| `__LINKEDIT` | `0x102771000` | 29638656 | 40914944 | 29626144 | `r--` |

注意 `__DATA_CONST` 的 `initprot` 就是 `3`（`rw-`），不是按名字推断的
只读段。实现完全以 `initprot` 为准。

## 4. 映射流程

### 4.1 计算并预留区间

```text
base = __TEXT.vmaddr
end  = max(所有非 __PAGEZERO 段的 vmaddr + vmsize)
size = round_up(end - base, page_size)
```

官方目标得到：

```text
base = 0x100000000
end  = 0x1043b5000
size = 0x43b5000        # 70995968 字节
```

`__PAGEZERO` 只出现在报表里，**不映射、不预留**。它不在 `end` 的计算
范围内，因此不会产生 4 GiB 的地址空间占用。

预留使用：

```c
mmap((void *)base, size, PROT_NONE,
     MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
```

- 固定地址、不覆盖已有映射；若 `base` 已被占用，内核返回
  `EEXIST`，进程以退出码 5 结束；
- 返回值必须精确等于 `base`，否则同样视为映射失败；
- `PROT_NONE` 先占住整块区间，避免逐段映射时被其他分配插入。

### 4.2 逐段 pread 与 mprotect

对每个非 `__PAGEZERO` 段：

1. 目标地址 `dest = reservation + (segment.vmaddr - base)`；
2. 如果 `filesize > 0`，先把 `round_up(filesize, page)` 改为
   `PROT_READ|PROT_WRITE`，否则无法 `pread` 写入匿名页；
3. `pread(fd, dest, filesize, slice_offset + segment.fileoff)`，循环读满；
4. `mprotect(dest, round_up(vmsize, page), initprot 对应的保护位)`；
5. `filesize < vmsize` 的尾部不做任何写入，保持匿名页的零值。

官方目标的零填充尾部（`--verbose` 会打印）：

```text
__DATA      zero_tail = 442368      # 1998848 - 1556480
__LINKEDIT  zero_tail = 12512       # 29638656 - 29626144
```

`mprotect` 的地址和长度都按宿主页大小对齐；当前 Linux 页大小为
4096 字节。所有失败路径都打印系统调用名、地址/长度、`errno` 和
`strerror` 文本，并以退出码 5 结束。

### 4.3 释放

映射和校验完成后、打印结果之前调用 `munmap(reservation, size)`；
成功时 `--verbose` 会输出 `phase=unmap ... status=ok`。`munmap` 失败
按映射失败处理，退出码 5。

## 5. 用 /proc/self/maps 自证

`image_verify()` 打开 `/proc/self/maps`，解析每一行的
`start-end perms ...`，然后对每个非 `__PAGEZERO` 段逐页检查：

- 该页必须落在某个映射区间内；
- 该区间的权限字符必须等于 `initprot` 推出的三字符形式；
- 任一页缺失或权限不符，立即以退出码 5 失败，不打印成功标记。

按页而不是按段检查，是因为相邻的 `__DATA_CONST` 与 `__DATA` 都是
`rw-`，内核会把它们合并成一个 VMA；按段假设“一段一个 maps 条目”
会误判。逐页检查同时能发现段中间被拆开或部分未映射的情况。

权限位映射：

| initprot | 位含义 | 三字符 | `mprotect` |
| ---: | --- | --- | --- |
| 0 | 无 | `---` | `PROT_NONE` |
| 1 | read | `r--` | `PROT_READ` |
| 3 | read + write | `rw-` | `PROT_READ\|PROT_WRITE` |
| 5 | read + execute | `r-x` | `PROT_READ\|PROT_EXEC` |

官方目标校验通过时的页数：

```text
__TEXT        9314 页  r-x
__DATA_CONST   295 页  rw-
__DATA         488 页  rw-
__LINKEDIT    7236 页  r--
```

## 6. 输出契约

### 6.1 人读输出

段表打印到 stdout，日志打印到 stderr；成功时最后一行必须是：

```text
S02 MAPPED OK
```

示例：

```text
arch: x86_64
base: 0x100000000
slice: offset=16384 size=70541088 is_fat=1
segments:
  name             vmaddr                   vmsize      fileoff     filesize  prot mapped
  __PAGEZERO       0x0                  4294967296            0            0  ---  no
  __TEXT           0x100000000            38150144            0     38150144  r-x  yes
  __DATA_CONST     0x102462000             1208320     38150144      1208320  rw-  yes
  __DATA           0x102589000             1998848     39358464      1556480  rw-  yes
  __LINKEDIT       0x102771000            29638656     40914944     29626144  r--  yes
mapped=true maps_verified=true
S02 MAPPED OK
```

### 6.2 JSON

`--json` 时 stdout 只有 JSON，日志全部走 stderr。字段名、层级和十六进制
格式固定：

```json
{
  "arch": "x86_64",
  "base": "0x100000000",
  "segments": [
    {"name": "__PAGEZERO", "vmaddr": "0x0", "vmsize": 4294967296, "fileoff": 0, "filesize": 0, "initprot": "---"},
    {"name": "__TEXT", "vmaddr": "0x100000000", "vmsize": 38150144, "fileoff": 0, "filesize": 38150144, "initprot": "r-x"},
    {"name": "__DATA_CONST", "vmaddr": "0x102462000", "vmsize": 1208320, "fileoff": 38150144, "filesize": 1208320, "initprot": "rw-"},
    {"name": "__DATA", "vmaddr": "0x102589000", "vmsize": 1998848, "fileoff": 39358464, "filesize": 1556480, "initprot": "rw-"},
    {"name": "__LINKEDIT", "vmaddr": "0x102771000", "vmsize": 29638656, "fileoff": 40914944, "filesize": 29626144, "initprot": "r--"}
  ],
  "mapped": true,
  "maps_verified": true
}
```

**关于 `__PAGEZERO`：** 它的原始 `vmsize` 是 `4294967296`（4 GiB），
`filesize` 是 0；JSON 与人读输出都报真实值，与 S01 的
`machoinspect` 保持一致。它只出现在报表里，**不映射、不预留**，
也不参与 `end` 与 `size` 的计算；`mapped` 字段同样不计它。

### 6.3 日志

统一格式 `LEVEL key=value ...`，写到 stderr：

- `ERROR`：可预期错误，必须带 `errno` 与 `strerror()` 文本；
- `INFO`：切片、完成等摘要；
- `VERBOSE`：仅在 `--verbose` 时输出，逐段打印 fat 表项、映射、零尾、
  权限校验与 `munmap`。

### 6.4 退出码

| 退出码 | 含义 |
| ---: | --- |
| 0 | 成功，映射与 `/proc/self/maps` 校验均通过 |
| 2 | 用法错误（缺少子命令/参数、未知选项等） |
| 3 | 输入无效（路径不存在、非 Mach-O、截断、段越界、未页对齐等） |
| 4 | 架构不支持（未知 `--arch`、fat/thin 中无对应切片） |
| 5 | 映射失败（`mmap`/`mprotect`/`pread`/`munmap` 失败、maps 校验失败） |

## 7. 构建与运行

```bash
make wetype

./build/wetype load --app "/home/x/文档/wetype-core-3.0.2.689/WeType.app"
./build/wetype load --app "/home/x/文档/wetype-core-3.0.2.689/WeType.app" --json
./build/wetype load --app "/home/x/文档/wetype-core-3.0.2.689/WeType.app" --verbose
./build/wetype load --app "/home/x/文档/wetype-core-3.0.2.689/WeType.app" --arch arm64 --json
```

编译参数包含 `-std=c11 -Wall -Wextra`，并定义 `_GNU_SOURCE` 以使用
`MAP_FIXED_NOREPLACE`，定义 `_FILE_OFFSET_BITS=64` 以保证 64 位文件偏移。

## 8. 目标实测

WeType 3.0.2.689 / x86_64：

```text
fat slice offset  = 16384
fat slice size    = 70541088
base              = 0x100000000
reservation end   = 0x1043b5000
reservation size  = 0x43b5000
segments          = 5（含不映射的 __PAGEZERO）
mapped            = true
maps_verified     = true
```

`__TEXT` 映射后的头 4 字节为 `0xfeedfacf`，证明 `slice_offset` 已正确
加入 `pread` 偏移。

`--arch arm64` 也能成功映射 5 个同名段，但本阶段验收基线只针对 x86_64；
arm64 的数字不能与 S01 的 x86_64 统计混用。

## 9. 已知边界

- 只支持 64 位小端 Mach-O；32 位、大端输入退出 3。
- 只解析 `LC_SEGMENT_64`，不处理 32 位 `LC_SEGMENT`。
- 不做重定位、rebase/bind、弱符号、TLV、C++ 静态构造、ObjC/Swift
  runtime 初始化，也不执行任何目标代码。
- 不解析代码签名、entitlements、chained fixups；`LC_SYMTAB` 在 S02
  只作为格式知识记录，未参与映射。后续阶段读取符号表时同样要遵守
  “`symoff`/`stroff` 相对切片”的规则。
- `/proc/self/maps` 是 Linux 专有接口；本阶段目标是 Linux 宿主。
- 固定地址 `0x100000000` 必须空闲；`MAP_FIXED_NOREPLACE` 保证不覆盖
  已有映射，冲突时按契约退出 5。
- 权限完全按 `initprot` 设置，不做 W^X 加固；本阶段只是把官方映像
  放进进程，不开始执行。
- 宿主页大小为 4 KiB；arm64 macOS 通常按 16 KiB 对齐。当前仅做映射
  与校验时 4 KiB 页足够（16 KiB 的地址仍按 4 KiB 对齐），但后续若要在
  arm64 上执行，需要重新评估页大小与代码签名约束。
