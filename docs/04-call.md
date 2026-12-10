# S04：在 Linux 进程里调用官方导出函数

本文记录 `wetype call` 的实现：怎么在 symtab 里定位一个官方导出、怎么把
官方 x86-64 机器码真的跑起来、以及怎么把崩溃和非法返回值收敛成确定的退出码。
所有结论都来自对 `WeType.app/Contents/MacOS/WeType` x86_64 切片的只读分析和
本机实测，不复制腾讯文件，不联网。

## 1. 用法

```
wetype call --app <WeType.app | Mach-O> <SYMBOL>
            [--arch x86_64|arm64] [--json] [--verbose] [--init none]
```

| 参数 | 说明 |
|---|---|
| `<SYMBOL>` | 导出符号名，带不带前导 `_` 都行：`wxime_get_version` 等价于 `_wxime_get_version` |
| `--app` | `.app` 目录（拼 `Contents/MacOS/WeType`）或直接给 Mach-O 文件 |
| `--arch` | 默认 `x86_64`；本机只能执行 x86_64 切片 |
| `--json` | 输出 `{"symbol": "...", "result": "..."}` |
| `--verbose` | 打开分段映射、符号解析、陷阱安装的逐步日志（stderr） |
| `--init` | 本阶段只接受 `none`；`all` 退出 2，等待 S05 实现初始化器 |

成功时 **stdout 只有结果本身**：人读模式是一行字符串，`--json` 模式是一行
JSON；所有诊断日志都走 stderr，方便管道使用。

## 2. 符号查找规则

`macho_find_export()`（`src/macho/symtab.c`）遍历 `LC_SYMTAB` 的 `nlist_64`，
只接受同时满足下面三条的符号：

1. `n_type` 是外部定义符号：`(n_type & N_TYPE) == N_SECT` 且
   `(n_type & N_EXT) != 0`（本映像导出函数的典型值是 `0x0f`）；
2. 不是 stab 符号；
3. `n_value` 落在 `__TEXT` 段 `[vmaddr, vmaddr + vmsize)` 内。

名字匹配先按用户输入的原样找，再按“加/去一个前导下划线”的另一种写法找，
所以 `wxime_get_version` 和 `_wxime_get_version` 解析到同一条符号。

本映像 x86_64 切片的规模：

| 项目 | 数量 |
|---|---|
| `LC_SYMTAB.nsyms` | 479715 |
| 外部定义且落在 `__TEXT` 的符号 | 16980 |
| 外部定义但落在 `__DATA_CONST` / `__DATA` 的符号 | 3846（调用会被拒绝，退出 3） |
| 名字形如 `wxime_*` 的 C ABI 导出 | 49 |

`_wxime_get_version` 的符号表项：index 475047，`n_type=0x0f`，`n_sect=1`
（`__TEXT.__text`），`n_value=0x100904130`。

**函数地址就是 `n_value`，不要再加 base。** 本映像 `__TEXT.vmaddr=0x100000000`，
slide=0；S02 用 `MAP_FIXED_NOREPLACE` 把映像精确映射到 0x100000000，所以
`n_value` 就是可以直接 `call` 的绝对地址。

## 3. 调用前的准备

`call` 与 `bind` 共用同一条准备流水线（`cli/main.c` 的 `prepared_open()`）：

1. `macho_open`：定位 fat 切片、解析段表；
2. `image_map` + `image_verify`：按各段 `initprot` 映射，并逐页对照
   `/proc/self/maps` 校验权限；
3. `macho_read_undefined` + `resolver_build`：读出未定义符号并做
   `dlsym(RTLD_DEFAULT)`；
4. `trap_init / trap_install / trap_seal`：每个未解析符号分到一个 32 字节
   陷阱桩（`movabs $index, %r10; movabs $trap_common, %rax; jmp *%rax`）；
5. `image_rebase` + `image_bind_all`：应用 rebase 与 bind/weak_bind/lazy_bind，
   每个写目标都校验在映像范围内。

把这些抽成一个共享函数，是为了保证“能调用的前提”只有一份实现，`bind` 的
统计输出和 `call` 的绑定语义不会漂移。

## 4. 信号保护

`src/engine/call.c` 负责建立保护窗口：

- 安装 `SIGSEGV / SIGBUS / SIGILL` 处理器，`SA_SIGINFO | SA_ONSTACK`，
  另外挂一个 64 KiB 的备用信号栈（被调函数把主栈踩穿时处理器仍然有栈用）；
- `sigsetjmp(env, 1)` 建立返回点；处理器记录 `sig`、`si_addr`、`pc`
  （x86_64 取 `ucontext_t.uc_mcontext.gregs[REG_RIP]`）后 `siglongjmp`；
- 保护范围覆盖“函数执行”和“读取返回值”两段；
- 触发时打印一行
  `SIGNAL sig=<n> addr=<hex> pc=<hex> phase=call|read`，退出 8；
- 保护窗口之外发生的同类信号会恢复默认动作重新抛出，保持进程原本语义。

如果被调用的机器码碰到陷阱桩，`trap_dispatch` 会打印
`TRAP symbol=…… lib=… dylib="…" index=… caller=…` 并 `_exit(7)`；
这是正常路径，不会被信号处理器截获。

## 5. 返回值校验

`wxime_get_version` 的签名按 `const char *(*)(void)` 处理。结果校验规则：

1. 返回 NULL → `RESULT … detail="null"`，退出 9；
2. 先用 `/proc/self/maps` 查该指针所在映射是否可读，并且只读“连续可读区间”
   内的字节（最多 257 字节）。因此野指针不会真的触发缺页，读数本身也不会
   把进程打死；
3. 长度必须在 1..256 之间；
4. 每个字节都必须是可打印 ASCII（`0x20..0x7e`）；
5. 失败原因枚举：`null` / `unmapped` / `empty` / `not-printable` /
   `too-long` / `unterminated`，错误行同时打印指针和最多 32 字节十六进制
   预览，退出 9。

## 6. 实测

```
$ ./build/wetype call --app "$APP" wxime_get_version
0.45.0.weekly_release/2026.09.23.b2f7520b2

$ ./build/wetype call --app "$APP" wxime_get_version --json
{"symbol": "wxime_get_version", "result": "0.45.0.weekly_release/2026.09.23.b2f7520b2"}

$ ./build/wetype call --app "$APP" _wxime_get_version
0.45.0.weekly_release/2026.09.23.b2f7520b2
```

`wxime_get_version` 的机器码（切片内偏移 `0x904130`，fat 文件绝对偏移
`0x908130`；文件头是 fat，x86_64 切片从 `0x4000` 开始）：

```
100904130: 55                    push   %rbp
100904131: 48 89 e5              mov    %rsp,%rbp
100904134: 48 8d 05 20 11 87 01  lea    0x1871120(%rip),%rax   # 0x10217525b
10090413b: 5d                    pop    %rbp
10090413c: c3                    ret
```

这 14 个字节是 `55 48 89 e5 48 8d 05 20 11 87 01 5d c3`。它只做一件事：
把 `0x10217525b` 放进 `%rax` 返回。

`0x10217525b` 在 `__TEXT.__cstring`（section addr `0x10216f860`，
fileoff `0x216f860`，绝对偏移 `0x2173860`）里，内容是：

```
30 2e 34 35 2e 30 2e 77 65 65 6b 6c 79 5f 72 65 6c 65 61 73 65 2f 32 30 32 36 2e 30 39 2e 32 33 2e 62 32 66 37 35 32 30 62 32 00
```

即 `0.45.0.weekly_release/2026.09.23.b2f7520b2`（42 字节 + NUL）。

函数不引用任何外部符号、没有栈保护取数、也没有需要构造的全局对象，所以
调用全程没有触发陷阱，也不需要任何垫片。`--verbose` 能看到
`phase=call symbol=_wxime_get_version address=0x100904130 result=0x10217525b
length=42`，返回值指针正好落在映射进来的 `__cstring` 上。

注意：目录名 `wetype-core-3.0.2.689` 是发行包版本（`Info.plist` 里
`CFBundleShortVersionString=3.0.2`、`CFBundleVersion=689`），不是这个函数
的返回值；引擎自报版本是上面的 `0.45.0.weekly_release/…`。

## 7. 退出码

| 码 | 含义 | 典型触发 |
|---|---|---|
| 0 | 成功 | `wxime_get_version` |
| 2 | 用法错误 | 缺符号名、`--init all`、给 `bind` 传 `--init` |
| 3 | 输入错误 | 未知符号、符号不在 `__TEXT`、路径/架构不对 |
| 4 | 架构不支持 | `--arch mips64` 等 |
| 5 | 映射失败 | 保留区冲突、段权限校验失败 |
| 6 | 绑定失败 | 越界写入、陷阱区申请失败 |
| 7 | 陷阱 | 调用路径踩到未解析符号 |
| 8 | 调用崩溃 | 调用/读数期间触发信号 |
| 9 | 返回值非法 | NULL / 不可读 / 空 / 超长 / 不可打印 / 未终止 |

## 8. 限制与注意

1. **`--init none` 是唯一可用选项。** 本阶段不执行 `__mod_init_func`
   （本映像有 1675 项），也不处理静态构造。因此“可调用”目前只覆盖不依赖
   全局构造的纯函数；其余入口会先踩到 libc++ 符号陷阱（退出 7）。
2. **本阶段只应调用纯函数。** S03 的绑定阶段用 `dlsym` 解析导入符号，
   `_socket / _connect / _getaddrinfo / _send / _recv` 这类网络函数是**真实
   libc 实现**而不是陷阱桩。调用引擎里触网逻辑会真的发起连接。验收只调用
   `wxime_get_version`，并用 `strace -f -e trace=network` 确认全程 0 个
   `socket`/`connect`。
3. **CET/IBT。** 本机默认没有启用（`/proc/self/status` 的
   `x86_Thread_features` 为空）。若用户通过 `GLIBC_TUNABLES` 打开 IBT，
   官方函数入口没有 `endbr64`，间接调用会触发 #CP（表现为 SIGSEGV），
   会被信号保护转成退出 8。
4. **没有超时和隔离。** 调用是同步的；引擎里若有阻塞或死循环，进程会挂住。
   后续阶段如果要调更复杂的入口，需要加超时或子进程隔离。
5. 返回值校验只支持 C 字符串。返回 `std::string`、Objective-C 对象的函数
   需要 ABI 适配，不在本阶段。

## 9. 相关文件

- `src/engine/call.c` / `src/engine/call.h`：信号保护、读返回值、校验
- `src/macho/symtab.c`：`macho_find_export`、`wsymtab_view`
- `src/macho/macho.h`：`wmacho_symbol`、退出码 8/9
- `cli/main.c`：`call` 子命令、`prepared_image` 共享准备流程
- `tests/accept/S04.sh`：本阶段验收