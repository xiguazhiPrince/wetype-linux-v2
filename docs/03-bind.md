# S03：重定位、符号绑定与陷阱

本文记录 `wetype bind` 的实现依据、数据流与统计口径。所有结论来自对官方
`WeType.app/Contents/MacOS/WeType` x86_64 切片的只读分析，不涉及腾讯二进制
或资源入库。

## 1. 数据来源

`wetype bind` 复用 S02 的 fat 切片定位、段表解析与映像映射，然后读取三类
load command：

| 命令 | 用途 | 本映像 |
|---|---|---|
| `LC_DYLD_INFO_ONLY` (`0x80000022`) | rebase / bind / weak_bind / lazy_bind 指令流 | 有 |
| `LC_SYMTAB` (`0x02`) | 未定义外部符号（`N_UNDF | N_EXT`） | 479715 条，其中未定义 4081 条 |
| `LC_LOAD_DYLIB` 及 weak/reexport/upward 变体 | 库序号到路径的映射 | 80 条 |

`LC_DYLD_INFO_ONLY` 里的 10 个偏移/长度和 `LC_SYMTAB` 的三个偏移都相对
**切片起点**，不是 fat 文件起点。读取时统一加 `wmacho.slice_offset`。

80 条 dylib 命令按加载命令顺序编号，序号 1 对应第一条。bind 流里的正数
库序号直接查这张表；0 表示自身，-1/-2/-3 是 dyld 的 special ordinal
（主程序、flat lookup、weak lookup）。

## 2. 指令流语义（容易踩坑的地方）

### 2.1 段下标

`SET_SEGMENT_AND_OFFSET_ULEB` 的立即数是**加载命令里的段下标**，
`__PAGEZERO` 也算一个。因此本映像：

```
0 __PAGEZERO   1 __TEXT   2 __DATA_CONST   3 __DATA   4 __LINKEDIT
```

bind 槽位落在 `__DATA_CONST`（`__got` 等）和 `__DATA`
（`__la_symbol_ptr`、`__data` 等），rebase 槽位落在 `__DATA_CONST` 与
`__DATA`。

### 2.2 负偏移

`ADD_ADDR_ULEB` 的 ULEB 可以是 64 位二补码形式的“负数”（10 字节编码，
最高字节为 `0x01`）。ld64 用它回跳到前面的槽位。实现里
`seg_offset` 是 `uint64_t`，加法按无符号回绕，随后再用段范围校验。

### 2.3 步进

`DO_*_ADD_ADDR_*` 和 `DO_*_ULEB_TIMES_SKIPPING_ULEB` 的步进是
**`8 + skip`**，不是 `skip`。这里写错会让后续槽位整体错位，表现为大量
“指针不在映像内”。`DO_BIND` 绑定成功后同样前进 8 字节；漏掉这一步会让连续 `DO_BIND` 全落到同一槽位（S03 曾出现，S04 已修复）。

### 2.4 DONE

- rebase / bind / weak_bind：遇到第一个 `DONE` 即结束；流尾的额外
  `DONE`/填充字节不再解析。
- lazy_bind：每个绑定项以 `DONE` 分隔，必须循环到流末尾。本映像
  2464 个 lazy 槽位、2468 个 `DONE`。

### 2.5 只支持指针类型

rebase 只接受 `REBASE_TYPE_POINTER(1)`，bind 只接受
`BIND_TYPE_POINTER(1)`；遇到其它类型按绑定失败处理（退出码 6）。

## 3. rebase

slide 固定为 0，所以 rebase 不修改内存，只做校验：

1. 逐条走到槽位地址；槽位必须完整落在所属段的虚拟范围内。
2. 读出 8 字节指针；为 0 跳过。
3. 位 63 是 ld64 的标记位（本映像 308 个，掩掉后指向 `__TEXT`）。
   校验时先掩掉该位。
4. 目标必须落在 `[base, base + reservation_size)`；否则计数并最终退出 6。

统计字段 `rebases` 是走过的 rebase 槽位数（本映像 197363），不是指令条数。

## 4. bind

三条流都**急切**处理：

| 流 | 行为 |
|---|---|
| `bind` | 解析成功写真实地址 + addend；未解析写陷阱桩 |
| `weak_bind` | 解析成功写真实地址；未解析写 0（弱定义不回落到陷阱） |
| `lazy_bind` | 与 `bind` 相同，本阶段不做惰性解析 |

每次写入前：

- 段下标必须有效，`offset + 8 <= vmsize`；
- 计算出的地址必须落在映像预留区内；
- 所在段必须可写（`initprot & VM_PROT_WRITE`）。

写入地址越出预留区才计入 `write_outside_image`，最终退出 6。映像内
不可写的槽位（见 §7）跳过，不伪造写入。

`bind` 流里 `BIND_OPCODE_SET_ADDEND_SLEB` 的 addend 会加到解析后的函数
地址上；本映像有 3818 个带 `addend=16` 的槽位。

## 5. 符号解析

未定义符号来自 `LC_SYMTAB`，按名字去重后 4081 个。解析顺序：

1. 去掉一个前导 `_`；
2. 截断第一个 `$` 及其后的 Darwin 后缀（`$INODE64`、`$1050`、
   Swift 的 `$s...` 等）；
3. 结果非空时调用 `dlsym(RTLD_DEFAULT, name)`；
4. 未命中进入陷阱。

为了看到主程序与 libc 的全局符号，链接时使用 `-rdynamic`；`dlsym` 需要
`-ldl`（glibc 2.34+ 已并入 libc，但保留 `-ldl` 兼容）。

`_malloc` → `malloc` 命中；`_dispatch_async` → `dispatch_async` 在 Linux
libc 中不存在，进入陷阱。Swift 符号（`_$s...`）去掉 `_` 后以 `$` 开头，
截断后为空，按未解析处理。

解析结果依赖宿主进程实际加载的库。正常构建只链接 libc/libdl，本映像
4081 个未定义符号中 242 个命中、3839 个进陷阱；验收只要求
`resolved + trapped == unique_symbols`。

## 6. 陷阱桩

每个未解析符号一个 32 字节桩：

```
49 BA <imm64 index>          movabs $index, %r10
48 B8 <imm64 trap_common>    movabs $trap_common, %rax
FF E0                        jmp *%rax
```

`trap_common` 是汇编入口：`endbr64; mov %r10,%rdi; jmp trap_dispatch`。
`trap_dispatch` 从 `%r10` 取下标，打印：

```
TRAP symbol=_dispatch_async lib=29 dylib="/usr/lib/libSystem.B.dylib" index=3780 caller=0x...
```

然后 `_exit(7)`。栈顶仍是调用桩的返回地址，因此 `caller` 是真实调用点。

桩区分配顺序：

1. `mmap(PROT_READ|PROT_WRITE|PROT_EXEC)`；
2. 失败则 `mmap(PROT_READ|PROT_WRITE)`，全部桩写完后 `mprotect(PROT_READ|PROT_EXEC)`。

每个未解析符号只建一个桩；`bind`、`weak_bind`、`lazy_bind` 共用。
降级路径已用“首次 RWX mmap 返回 EPERM”的预加载库验证过。

## 7. 8 个墓碑槽位

本映像的 `bind` 流里有 8 个槽位的段偏移是 `0xffffffffffffffc0`（-64），
符号是 `_$s12CoreGraphics...` 系列的 Swift 元数据。它们指向
`__DATA_CONST.vmaddr - 64`，即 `__TEXT` 最后 64 字节，只读。

实现把这类“在映像预留区内、但所属段不可写”的槽位记为 `skipped_slots`
（只在 `--verbose` 输出），不写入、不计入 `write_outside_image`。原因：
写入会 SIGSEGV，而该地址本身没有越出映像。`--dump-binds` 因而不含这 8 行，
其余 29070 个槽位全部输出。

这是 S03 对官方二进制的一处兼容处理，已记录在阶段报告中作为已知问题。

## 8. 统计口径

| 字段 | 含义 | 本映像 |
|---|---|---|
| `arch` | 切片架构 | `x86_64` |
| `unique_symbols` | `LC_SYMTAB` 未定义外部符号去重数 | 4081 |
| `binds` | `bind` 流槽位数 | 24774 |
| `weak_binds` | `weak_bind` 流槽位数 | 1840 |
| `lazy_binds` | `lazy_bind` 流槽位数 | 2464 |
| `rebases` | 走过的 rebase 槽位数 | 197363 |
| `resolved` | 4081 个符号中 dlsym 命中数 | 242 |
| `trapped` | 4081 个符号中进陷阱数 | 3839 |
| `all_targets_in_image` | rebase 目标与 bind 写入都在映像内 | true |
| `write_outside_image` | 越出映像预留区的写入数 | 0 |

不变量：

```
resolved + trapped == unique_symbols
binds + weak_binds + lazy_binds >= unique_symbols
```

## 9. CLI 与退出码

```
wetype bind --app <WeType.app> [--arch x86_64] [--json] [--verbose]
             [--dump-binds FILE] [--probe SYM]
```

- `--dump-binds FILE`：每个成功写入的槽位一行 JSON，字段
  `addr / symbol / lib / kind / target`；`target` 为 `"0x..."`、`"trap"`
  或弱绑定的 `"0x0"`。
- `--probe SYM`：按未定义符号表精确查找。
  - 陷阱符号：调用桩，打印 `TRAP ...` 并退出 7；
  - 已解析符号：打印 `PROBE ... status=resolved`，退出 3（真实调用留给 S04）；
  - 未知符号：退出 3。

退出码：0 成功、2 用法、3 输入、4 架构、5 映射、6 绑定失败、7 触发陷阱。
