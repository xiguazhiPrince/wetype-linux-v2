# Mach-O 侦察笔记

本文记录 S01 用到的 Mach-O 知识、`tools/machoinspect.py` 的判定规则，以及
官方微信输入法 3.0.2.689 包的实测基线。文中只包含文件结构、符号名和统计
数字，不包含腾讯二进制或词典内容。

## 1. 为什么先做侦察

微信输入法在 macOS 上是原生 Mach-O 程序。要评估它在 Linux 上原生运行的
路径，第一步不是写代码，而是把目标程序“看清楚”：

- 它是什么架构（universal 还是 thin，x86_64 还是 arm64）；
- 依赖哪些系统动态库；
- 导入/导出规模有多大；
- 有多少 C++ 静态初始化器和线程局部变量（TLV）；
- 对外的稳定 C ABI（本项目关注 `wxime_*`）有多少个。

S01 的工具只读文件，不加载、不执行、不联网。它同时是后续阶段
（符号提取、ABI 映射、宿主实现）的可复跑基线。

## 2. 两层文件结构

### 2.1 universal（fat）头

`WeType` 主程序是 universal 二进制，文件以 fat 头开始：

```text
offset 0   uint32   magic = 0xcafebabe（大端）
offset 4   uint32   nfat_arch
offset 8   fat_arch[nfat_arch]
```

每个 32 位 `fat_arch` 为 20 字节：

| 字段 | 大小 | 含义 |
| --- | ---: | --- |
| `cputype` | 4 | CPU 类型，x86_64 = `0x01000007`，arm64 = `0x0100000C` |
| `cpusubtype` | 4 | CPU 子类型 |
| `offset` | 4 | 切片在文件中的绝对偏移 |
| `size` | 4 | 切片字节数 |
| `align` | 4 | 对齐的 2 的幂次 |

64 位 fat 头的 magic 是 `0xcafebabf`，表项为 32 字节（`offset`/`size` 变成
64 位）。`machoinspect` 同时识别大端与小端存放的 fat 头。

关键细节：**fat 表里的 offset 是相对整个文件的，而切片内部 load command
记录的文件偏移（`symoff`、`stroff`、段的 `fileoff`）都是相对切片起点的。**
工具内部用 `_SliceView` 统一处理这一层换算，避免把 16 KB 的文件偏移重复
加一次。

### 2.2 thin Mach-O 64 头

选中一个切片后，切片开头是 32 字节的 `mach_header_64`：

| 偏移 | 大小 | 字段 | WeType x86_64 实测 |
| ---: | ---: | --- | ---: |
| 0 | 4 | `magic`（小端 `0xfeedfacf`） | `0xfeedfacf` |
| 4 | 4 | `cputype` | `0x01000007` |
| 8 | 4 | `cpusubtype` | `3` |
| 12 | 4 | `filetype`（2 = executable） | `2` |
| 16 | 4 | `ncmds` | `101` |
| 20 | 4 | `sizeofcmds` | `11744` |
| 24 | 4 | `flags` | `0x00a18085` |
| 28 | 4 | `reserved` | `0` |

`sizeofcmds` 是全部 load command 的总字节数。所有 command 都从偏移 32
开始依次排列，每个 command 的前 8 字节固定为 `cmd` 和 `cmdsize`。

## 3. 本工具解析的 load command

| 常量 | 值 | 用途 |
| --- | ---: | --- |
| `LC_SEGMENT_64` | `0x19` | 段与 section |
| `LC_SYMTAB` | `0x02` | `nlist_64` 符号表 + 字符串表 |
| `LC_DYSYMTAB` | `0x0b` | 动态符号分组（本阶段只校验并记录，不参与统计） |
| `LC_DYLD_INFO` | `0x22` | 旧式 dyld 信息 |
| `LC_DYLD_INFO_ONLY` | `0x80000022` | rebase/bind/weak/lazy/export 的偏移与长度 |
| `LC_LOAD_DYLIB` | `0x0c` | 普通依赖 |
| `LC_LOAD_WEAK_DYLIB` | `0x80000018` | 弱依赖 |
| `LC_REEXPORT_DYLIB` | `0x8000001f` | 重导出依赖 |
| `LC_ID_DYLIB` | `0x0d` | 自身 install name（不参与 `dylibs` 计数） |
| `LC_DYLD_EXPORTS_TRIE` | `0x80000033` | 新版独立 export trie（作为兜底） |

所有 command 都做边界校验：`cmdsize >= 8`、不越过 `sizeofcmds`、section
数量与 `cmdsize` 相容。损坏输入会变成可读错误，而不是 traceback。

## 4. 段与 section

`segment_command_64` 的关键字段：

| 字段 | 与本项目的关系 |
| --- | --- |
| `segname` | `__TEXT` / `__DATA` 等 |
| `vmaddr` / `vmsize` | 虚拟地址与大小；`base` 取 `__TEXT.vmaddr` |
| `fileoff` / `filesize` | 文件内偏移与大小 |
| `initprot` | 初始内存保护位 |
| `nsects` | 后面的 `section_64` 数量 |

保护位按 POSIX `VM_PROT_*` 解释：读 = `1`，写 = `2`，执行 = `4`。工具输出
三字符形式，例如 `5 → r-x`、`3 → rw-`、`1 → r--`、`0 → ---`。

`section_64` 的名字是判断初始化器和 TLV 的依据：

- `__mod_init_func`：C/C++ 静态构造函数的函数指针数组；
- `__thread_vars`：线程局部变量的 `tlv_descriptor` 数组。

## 5. 符号表

`LC_SYMTAB` 给出 `symoff`、`nsyms`、`stroff`、`strsize`。每个 64 位
`nlist_64` 为 16 字节：

| 字段 | 大小 | 含义 |
| --- | ---: | --- |
| `n_strx` | 4 | 字符串表下标 |
| `n_type` | 1 | 符号类型位 |
| `n_sect` | 1 | 所在 section 序号 |
| `n_desc` | 2 | 描述位 |
| `n_value` | 8 | 地址或值 |

判定规则：

- `N_STAB = 0xe0`：调试符号，全部跳过（WeType 的 479715 个符号中有
  277699 个属于此类）；
- `N_TYPE = 0x0e`、`N_UNDF = 0`、`N_EXT = 0x01`；
- **未定义导入**：`(n_type & N_TYPE) == N_UNDF` 且 `n_value == 0`；
- **已定义外部符号**：`(n_type & N_TYPE) != 0` 且 `(n_type & N_EXT) != 0`。

WeType x86_64 的 `LC_SYMTAB` 实测值：

```text
symoff = 42159960   nsyms = 479715
stroff = 49866000   strsize = 20108928
```

由此得到 4081 个未定义符号和 20826 个已定义外部符号。

### 导入分类

按符号名前缀分类，顺序与规格一致：

| 类别 | 前缀 | 数量 |
| --- | --- | ---: |
| `swift` | `_$s` | 2173 |
| `objc` | `_OBJC_` | 258 |
| `cxx` | `__Z` | 332 |
| `cf` | `_CF` | 61 |
| `security` | `_Sec` 或 `_kSec` | 32 |
| `c` | 其余 | 1225 |
| 合计 | | **4081** |

## 6. dyld 信息与 export trie

`LC_DYLD_INFO_ONLY` 有 10 个 uint32 字段：`rebase_off/size`、
`bind_off/size`、`weak_bind_off/size`、`lazy_bind_off/size`、
`export_off/size`。JSON 里的 `dyld_info` 直接使用这五组 size（字节数）：

| 名称 | 字节数 |
| --- | ---: |
| `rebase` | 80112 |
| `bind` | 97888 |
| `weak_bind` | 112560 |
| `lazy_bind` | 115376 |
| `export` | 696256 |

### export trie 编码

导出表是一棵前缀树，每个节点：

```text
terminalSize   ULEB128
terminal[terminalSize]   终端数据（flags、地址或重导出信息）
childCount     uint8
childCount × { 边名（以 NUL 结尾）, 子节点偏移 ULEB128 }
```

工具递归/迭代遍历所有节点，**终端节点数就是导出数**，终端对应的路径就是
导出名。这里 20826 个终端与符号表中的 20826 个已定义外部符号完全一致，
互为交叉验证。`wxime` 列表取导出名中 `_wxime_` 前缀的项，去掉一个前导
下划线后排序，共 49 个。

注意：本阶段只统计终端与名字，不解释终端里的地址、重导出序号或
stub/resolver 信息；后续做 ABI 绑定时需要继续解析。

## 7. 初始化器与 TLV

- 初始化器数量 = `__mod_init_func` section 大小 / 8。x86_64 上每个函数
  指针 8 字节；WeType 实测 section 大小 13400 → **1675**。
- TLV 数量 = `__thread_vars` section 大小 / 24。x86_64 上
  `tlv_descriptor` 为 3 个指针（24 字节）；WeType 实测 1344 → **56**。

这两个 section 不一定在 `__TEXT` 或 `__DATA`，工具按 section 名跨段求和，
避免假设段布局。

## 8. WeType 3.0.2.689 实测基线

文件：`WeType.app/Contents/MacOS/WeType`，总大小 164703056 字节。

| 切片 | 文件偏移 | 大小 |
| --- | ---: | ---: |
| x86_64 | 16384 | 70541088 |
| arm64 | 70565888 | 94137168 |

x86_64 切片有 5 个段（`__TEXT` 25 个 section，`__DATA_CONST` 11 个，
`__DATA` 18 个）：

| 段 | vmaddr | vmsize | fileoff | filesize | initprot |
| --- | ---: | ---: | ---: | ---: | --- |
| `__PAGEZERO` | `0x0` | 4294967296 | 0 | 0 | `---` |
| `__TEXT` | `0x100000000` | 38150144 | 0 | 38150144 | `r-x` |
| `__DATA_CONST` | `0x102462000` | 1208320 | 38150144 | 1208320 | `rw-` |
| `__DATA` | `0x102589000` | 1998848 | 39358464 | 1556480 | `rw-` |
| `__LINKEDIT` | `0x102771000` | 29638656 | 40914944 | 29626144 | `r--` |

其中 `__DATA.vmsize = 1998848 = 0x1e8000`，`__DATA` 的 filesize 小于
vmsize 是因为包含零填充的未初始化尾部。

核心统计：

```text
base            = 0x100000000
dylibs          = 80
undefined       = 4081
exports         = 20826
wxime_exports   = 49
inits           = 1675
tlv             = 56
```

arm64 切片的数字不同（例如 `dylibs = 81`、`undefined = 4199`、
`exports = 23076`、`inits = 1741`、`tlv = 82`），因此后续阶段如果以 arm64
为目标，必须重新建立基线，不能沿用 x86_64 的数字。

## 9. 复现

```bash
# 人类可读
python3 tools/machoinspect.py inspect \
  --app "/home/x/文档/wetype-core-3.0.2.689/WeType.app"

# 固定 JSON 契约
python3 tools/machoinspect.py inspect \
  --app "/home/x/文档/wetype-core-3.0.2.689/WeType.app" --json

# 只跑固定验收
bash tests/accept/S01.sh
```

## 10. 已知边界

- 只支持 64 位小端 Mach-O；32 位或大端输入会以退出码 3 报错。
- 只解析 `LC_DYLD_INFO(_ONLY)` 与 `LC_DYLD_EXPORTS_TRIE`；不解析 chained
  fixups、ObjC/Swift 元数据、代码签名和 entitlements。
- 导出统计不区分普通导出、重导出、stub/resolver，只数终端。
- 工具把整个文件读入内存（约 165 MB），在开发机上开销可接受；后续若要
  批量扫描，可改为 mmap 或按需 seek。
- 本阶段不执行目标程序，也不做任何 macOS API 兼容层；这些属于后续阶段。
