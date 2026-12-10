# S05：让官方引擎的 wxime_initialize 在 Linux 进程里返回

本文记录 `wetype init` 的实现：配置结构体从哪来、初始化一路撞到哪些
运行时障碍、每个障碍的最小修法，以及怎么验证。所有结论来自对本机
`WeType.app` x86_64 切片的只读反汇编和实测，不复制腾讯文件、不联网。

## 1. 用法与契约

```
wetype init --app <WeType.app | Mach-O>
            [--arch x86_64|arm64] [--json] [--verbose]
            [--engine-dir DIR]
```

| 参数 | 说明 |
|---|---|
| `--app` | `.app` 目录或直接给 Mach-O 文件 |
| `--engine-dir` | 传给官方 `wxime_initialize` 的引擎数据目录；缺省是 `$XDG_DATA_HOME/wetype-linux/engine`，回退 `$HOME/.local/share/wetype-linux/engine`，再回退 `/tmp/wetype-linux-<uid>/engine` |
| `--json` | stdout 只输出 `{"initialized": true, "ret": 0}` |
| `--verbose` | 分段映射、垫片解析、bootstrap 细节写 stderr |

成功时 stdout 只有一行：人读模式 `S05 INIT OK`，JSON 模式
`{"initialized": true, "ret": 0}`。引擎自己的日志（loguru）走 stderr，
不影响管道。

退出码沿用 S04：0 成功、2 用法、3 输入、4 架构、5 映射、6 绑定、7 陷阱、
8 调用崩溃、9 非法返回值。

## 2. 配置结构体：从官方调用点反推

`_wxime_initialize` 位于 `0x1008ec630`，只出现在 dyld export trie 里，
不在 `LC_SYMTAB`（S04 的 `macho_find_export` 因此找不到它）。本阶段新增
`macho_find_export_trie()` 按 dyld 语义遍历 trie 拿到地址。

反汇编切片用本阶段新增的小工具（按 vmaddr 截取 fat 切片的原始字节，
再交给 `objdump -b binary --adjust-vma`）：

```
python3 tools/disasm.py --app "$APP" --va 0x1002b5260 --length 0xc00
python3 tools/disasm.py --app "$APP" --va 0x1008ec630 --length 0x500
```

官方唯一调用点在 `0x1002b5260` 这个函数里：

```
1002b5e49: lea -0x100(%rbp),%rdi     ; rdi = config
1002b5e50: call 0x1008ec630          ; _wxime_initialize
```

结构体基址 `rbp-0x100`，长度从 `rep movsq` 的 26 个 qword（0xd0 字节）
可以直接量出来：调用前把 `-0x1d0..-0x108` 的临时结构按 0xd0 字节复制到
栈参数区，再逐字段写回 `-0x100..-0x00`。把 `0x1002b5c9f..0x1002b5dc2`
这段“写回”指令按目标偏移整理，得到字段表。

### 2.1 字段表

| 偏移 | 宽度 | 成员 | 来源（官方构造） | initialize 是否读取 |
|---|---|---|---|---|
| `0x000` | 8 | `context` | 默认配置对象 | 间接：`&config` 传给 `0x1008ed050`，后者读 `*(uint64_t*)config` |
| `0x008` | 1 | `flag_08` | 默认配置 | 未观察到 |
| `0x009` | 7 | padding | 0 |  |
| `0x010` | 8 | `value_10` | 默认配置 | 未观察到 |
| `0x018` | 8 | `engine_path` | Swift 侧拼出的 `<数据目录>/engine` | **是**：先 `strlen`，再 `std::__fs::filesystem::__status` / `__create_directories` |
| `0x020` | 8 | `value_20` | 默认配置 | 未观察到 |
| `0x028` | 1 | `flag_28` | 默认配置 | 未观察到 |
| `0x029` | 1 | `safe_mode` | 默认配置 | **是**：日志 `safe mode:` |
| `0x02a` | 6 | padding | 0 |  |
| `0x030` | 8 | `value_30` | 默认配置 | 未观察到 |
| `0x038` | 4 | `device_pref` | 默认配置 | **是**：日志 `device pref:`（`elsEi`） |
| `0x03c` | 1 | `test_mode` | 默认配置 | **是**：日志 `test mode:`（`elsEb`） |
| `0x03d` | 1 | `flag_3d` | 默认配置 | 未观察到 |
| `0x03e` | 2 | padding | 0 |  |
| `0x040` | 8 | `value_40` | 默认配置 | 未观察到 |
| `0x048` | 4 | `value_48` | 默认配置 | 未观察到 |
| `0x04c` | 4 | `mode_4c` | 正常路径 `movl $2`；检测到调试环境变量时 `movl $0` | initialize 内未观察到读取 |
| `0x050` | 4 | `value_50` | 默认配置 | 未观察到 |
| `0x054` | 4 | padding | 0 |  |
| `0x058` | 8 | `value_58` | 默认配置 | 未观察到 |
| `0x060` | 4 | `value_60` | 默认配置 | 未观察到 |
| `0x064` | 4 | padding | 0 |  |
| `0x068` | 8 | `value_68` | 默认配置 | 未观察到 |
| `0x070` | 4 | `value_70` | 默认配置 | 未观察到 |
| `0x074` | 4 | padding | 0 |  |
| `0x078` | 8 | `value_78` | 默认配置 | 未观察到 |
| `0x080` | 4 | `value_80` | 默认配置 | 未观察到 |
| `0x084` | 4 | padding | 0 |  |
| `0x088` | 8 | `object_88` | 默认配置（unique_ptr） | **是**：`mov 0x88(%rax),%rdi; call unique_ptr<CallStack>::~unique_ptr` |
| `0x090` | 8 | `object_90` | 默认配置 | 未观察到 |
| `0x098` | 1 | `flag_98` | 默认配置 | 未观察到 |
| `0x099` | 7 | padding | 0 |  |
| `0x0a0` | 8 | `value_a0` | 默认配置 | 未观察到 |
| `0x0a8` | 8 | `value_a8` | 默认配置 | 未观察到 |
| `0x0b0` | 4 | `value_b0` | 默认配置 | 未观察到 |
| `0x0b4` | 4 | padding | 0 |  |
| `0x0b8` | 4 | `wevis_cpu` | 默认配置（float） | **是**：日志 `wevis_device_score cpu:`（`elsEf`） |
| `0x0bc` | 4 | `wevis_gpu` | 默认配置（float） | **是**：日志 `wevis_device_score gpu:`（`elsEf`） |
| `0x0c0` | 4 | `value_c0` | 正常路径 `movl $3` | initialize 内未观察到读取 |
| `0x0c4` | 4 | `value_c4` | 默认配置 | 未观察到 |
| `0x0c8` | 8 | `value_c8` | 默认配置 | 未观察到 |

结构体共 **0xd0 字节、41 个具名成员**（含 padding 数组）。`initialize`
直接读取 7 个字段（`0x18/0x29/0x38/0x3c/0x88/0xb8/0xbc`），并通过
`0x1008ed050` 间接读取 `0x00`。

反汇编里还能读到日志字符串，它们反过来印证了字段语义：

```
"Init done, engine ver:" "…
", cell dict ver:" ", wubi ver:" ", stroke ver:"
", commit date:" ", wevis_device_score cpu:" ", wevis_device_score gpu:"
", device pref:" ", test mode:" ", safe mode:"
```

其中 cell dict/wubi/stroke 版本和 commit date 是编译进代码的常量
（`15 / 4 / 3 / 202610141144`），不来自配置。

### 2.2 默认值

`src/engine/config.h` 用显式 padding 定义结构体，并用
`_Static_assert` 钉死关键偏移与总大小。`wengine_config_init()` 填：

- 全零；
- `engine_path = <engine-dir>`；
- `mode_4c = 2`、`value_c0 = 3`（官方正常路径上的两个常量）。

实测这组默认值足以让 initialize 走完并打印
`Init done, engine ver:0.45.0.weekly_release/2026.09.23.b2f7520b2 …`。

### 2.3 返回值语义（重要）

官方函数是 **void**。结尾是：

```
1008ecc27: mov ___stack_chk_guard(%rip),%rax
1008ecc2e: mov (%rax),%rax
1008ecc31: cmp -0x28(%rbp),%rax
1008ecc35: jne __stack_chk_fail
...
1008ecc46: ret
```

返回瞬间 `%rax` 是 canary；调用方 `0x1002b5e55` 紧接着就覆盖了 `%rax`，
没有读取返回值。因此本阶段把“正常返回到达 ret”定义为成功，对外 `ret`
恒为 0；机器码里的 `%eax` 只记在 `wengine_init_result.raw_ret` 里做诊断。
这不是伪造：初始化成功的判据是官方函数完整执行完自己的收尾（包括
`LogScopeRAII` 析构和 canary 校验），而不是拿一个无意义的寄存器值。

## 3. 运行时障碍与修法（按撞到的顺序）

### 3.1 libc++：链接进来，且不能被 --as-needed 丢掉

初始化路径第一批调用是 `std::__1::recursive_mutex::lock`、
`std::__1::ios_base::Init`、`std::__fs::filesystem`、`basic_ostream` 等，
宿主原来只链 libc/libdl，全部落到陷阱桩。

Makefile 改为：

```
$(CC) ... -rdynamic -o build/wetype $(WETYPE_OBJS) \
    -Wl,--no-as-needed -lc++ -lc++abi -ldl
```

`--no-as-needed` 必须有：wetype 自身没有 libc++ 符号引用，Ubuntu 默认的
`--as-needed` 会把 `-lc++` 直接丢掉。校准结果见 `docs/stages/S05-report.md`。

### 3.2 数据符号垫片（src/shim/data.c）

官方机器码对数据导入是“两段式”：

```
mov  <got>(%rip),%rax    ; 绑定阶段写进 GOT 的值
mov  (%rax),%rax         ; 真正取变量内容
```

把陷阱桩地址写进 GOT 不会崩（桩是可读的 RX 内存），但读到的是桩里的
机器码，语义完全错误。本阶段补的宿主变量：

| Mach-O 符号 | 类型 | 内容 |
|---|---|---|
| `___stack_chk_guard` | 数据 | 宿主 `uintptr_t` canary；`getrandom` 生成，低字节清零 |
| `___stack_chk_fail` | 函数 | `write(2, …)` 后 `abort()` |
| `__DefaultRuneLocale` | 数据 | `_RuneLocale`：`__runetype` 在 `0x03c`，ASCII 分类表 + maplower/mapupper |
| `___stderrp` | 数据 | 宿主变量 `FILE *`，值为 glibc `stderr` |
| `___stdoutp` | 数据 | 同上，`stdout` |

`_RuneLocale` 的布局不是猜的：反汇编里直接能看到
`mov 0x3c(%rcx,%rax,4),%eax`（rcx = 本变量地址）和
`testb $4,0x3d(%rdi,%rdx,4)`（测 `_CTYPE_D`=0x400），因此
`__runetype[256]` 从 `0x3c` 起、每项 4 字节；`__maplower`/`__mapupper`
顺延在 `0x43c`/`0x83c`。`data.c` 用 `_Static_assert` 钉死这三个偏移。

解析器侧（`src/shim/resolver.c`）先查垫片表、再 `dlsym`，日志里用
`source=shim-data|shim-function|dlsym|unresolved` 与 `kind=data|function`
把两类符号分开。

### 3.3 weak_bind：三处修正

S04 的 weak 策略是“未命中写 0”。初始化路径踩到两个后果：

1. **`std::string` 的 typeinfo 名字被写成 0。** loguru 打印
   `std::string` 时会 `typeid(T).name()` 再 `__cxa_demangle`；Linux
   libc++ 不导出 `__ZTSNSt3__112basic_stringIcNS_11char_traitsIcEENS_9allocatorIcEEEE`
   这个 typeinfo 名字对象，于是 `strdup(NULL)` → SIGSEGV。
   修法：`shim_weak_lookup()` 对 `__ZTS<mangled>` 形式合成一个内容为
   `<mangled>` 的持久字符串（正是 typeid(T).name() 的语义）。
2. **本映像自己的 weak 定义被忽略。** dyld 的 `WEAK_LOOKUP` 会搜索所有
   已加载映像，包括主程序自己。386 个 weak 符号在本映像 `LC_SYMTAB`
   里有 `N_SECT` 定义，却因为不在“未定义表”里而被写 0。
   修法：`macho_defined_index_build()` 一次建好“定义符号名 → 地址”的
   哈希（`macho_defined_index_find()` O(1)），weak 未命中时先查它。
3. **bind/weak 同槽被覆盖。** `__Znwm/__Znam/__ZdaPv` 同时出现在 bind
   和 weak 流里，weak 未命中写 0 会把先绑好的陷阱桩覆盖掉，调用直接跳
   地址 0。修法：weak 未命中但已有陷阱桩时保留陷阱桩，并打
   `WARN phase=bind stream=weak …`（`bind --json` 统计口径不变）。

weak 回落的完整顺序（与 dyld 一致）：本映像定义 → `__ZTS` 合成 →
`dlsym` → 0。

### 3.4 loguru 全局递归锁：静态构造必须跑（但不是全部 1675 个）

前两步修完后 initialize 不再崩，但会**永久挂住**。`strace` 显示：

```
futex(0x102743288, FUTEX_WAIT_PRIVATE, 2, NULL
```

`0x102743288` 是 loguru 的全局 `std::recursive_mutex`，由
`__DATA_CONST,__mod_init_func` 第 1656 项 `0x101216a30` 的静态构造函数
初始化。不跑构造函数时它是全零的 `pthread_mutex_t`：glibc 默认属性是
**非递归**，loguru 在已持锁路径里再次 `lock()` 就自己等自己。

为什么不能把 1675 项全部执行：第一项 `__sparklePatch`
（`0x1000082e2`）就会调用 Foundation 的 `_NSClassFromString`，S05 没有
ObjC/CF 运行时，立刻 `TRAP symbol=_NSClassFromString`（实测退出 7）。
所以本阶段只执行初始化路径真正需要的 loguru 构造函数，并且做了两道
运行时校验，避免把任意地址当代码执行：

1. 该地址必须出现在 `__mod_init_func` 数组里；
2. 该地址开头必须是 `push rbp; mov rsp,rbp`（`55 48 89 e5`）。

任一不满足就报输入错误退出 3，而不是盲调。

### 3.5 退出阶段：`_exit` 跳过指向已卸载映像的 atexit

initialize 返回后 stdout 已经正确，但进程仍以 139 退出。gdb 显示：

```
__run_exit_handlers → 0x1008e0f70 (image) → SIGSEGV
```

官方初始化会用 `__cxa_atexit` 注册函数体在映像里的清理回调；
`prepared_free()` 已经把映像 `munmap`，正常 `return` 会让 glibc 在退出时
跳到未映射地址。`init` 子命令的语义是“跑完初始化并报告结果”，因此在
`run_init` 末尾显式 `fflush(NULL); _exit(rc);`，跳过进程级 atexit。
这不是掩盖崩溃：崩溃点在进程拆除，且官方函数已经完整返回。

### 3.6 不需要的东西（明确没做）

- 没有执行 `__mod_init_func` 的其余 1674 项；
- 没有实现 Objective-C / CoreFoundation / dispatch / mach 垫片；
- 没有为了“返回 0”去改官方返回值或跳过 canary 校验。

## 4. 验收与实测

```
$ bash tests/accept/S05.sh
ok   构建成功
ok   wxime_initialize 成功
ok   get_version 回归通过
ok   未知参数退出 2
S05 PASS
```

```
$ ./build/wetype init --app "$APP" --json
{"initialized": true, "ret": 0}

$ ./build/wetype init --app "$APP"
S05 INIT OK
```

引擎日志（stderr，loguru 原样输出）：

```
WARN| { wxime_initialize
WARN| .   Init done, engine ver:0.45.0.weekly_release/2026.09.23.b2f7520b2,
      cell dict ver:15, wubi ver:4, stroke ver:3, commit date:202610141144,
      wevis_device_score cpu:0, wevis_device_score gpu:0,
      device pref:0, test mode:0, safe mode:0
WARN| } 0.001 s: wxime_initialize
```

`--verbose` 能看到垫片命中：

```
VERBOSE phase=resolver symbol="___stack_chk_guard" lookup="__stack_chk_guard" source=shim-data kind=data ...
VERBOSE phase=resolver symbol="__DefaultRuneLocale" lookup="_DefaultRuneLocale" source=shim-data kind=data ...
VERBOSE phase=bootstrap mod_init_index=1656 address=0x101216a30
```

崩溃路径用临时构造验证过（调用未映射地址）：

```
SIGNAL sig=11 addr=0x123456789 pc=0x123456789 phase=call
REGS rax=0x... rbx=0x... rcx=0x... rdx=0x...
...
退出码 8
```

网络：`strace -f -e trace=network` 跑 `init`，除进程退出记录外 **0 条**
socket/connect/getaddrinfo。

## 5. 已知限制与风险

1. **bootstrap 地址是构建相关的。** `0x101216a30`（mod_init 第 1656 项）
   对应本机 `WeType 3.0.2 (689)` 的 x86_64 切片；换版本后两道校验会失败
   并退出 3，不会盲调。根治办法是补齐 ObjC/CF 后执行完整
   `__mod_init_func`，或按“谁构造了被 lock 的 recursive_mutex”做动态
   发现。
2. **配置只覆盖了能证实的字段。** 官方默认配置来自一个 ObjC 方法返回的
   0xd0 字节对象；S05 用全零 + 两个常量。initialize 能完整返回，但不
   保证所有子系统都拿到官方默认值（例如 `context`、`device_pref` 等）。
   S06 建会话时若行为异常，优先回来补字段。
3. **引擎目录是空的。** initialize 只负责创建目录；真正的词库文件不在
   包内（`WeType.app/Contents/Resources` 没有 engine 目录）。S06 要出
   候选，需要先解决数据文件从哪来。
4. **`_exit` 跳过引擎 atexit。** 单次 CLI 进程无影响；如果将来要在同一
   进程里跑多个阶段，需要保留映像映射直到真正退出，或者实现受控的
   teardown。
5. **只支持 x86_64 切片。** arm64 切片在 x86 宿主上不能执行；`init`
   会在调用前直接返回退出码 4（架构不支持），而不是执行到 SIGILL。
6. **栈保护 canary 是宿主值。** 官方代码的 canary 校验只可能因为栈真的
   被踩坏而触发，触发时 `___stack_chk_fail` 打印后 `abort()`（SIGABRT
   不在 SIGSEGV/SIGBUS/SIGILL 保护窗口内），退出码不是 8。

## 6. 相关文件

- `src/engine/config.h` / `src/engine/init.c` / `src/engine/init.h`：
  字段布局、默认值、trie 查找、bootstrap
- `src/engine/call.c` / `call.h`：通用 `wcall_int_arg()`、寄存器快照
- `src/shim/data.c` / `data.h`：数据符号与 weak typeinfo 合成
- `src/shim/resolver.c`：垫片优先的符号解析
- `src/macho/export.c`：dyld export trie 查找
- `src/macho/loadcmd.c` / `macho.h`：section 表与 `macho_find_section()`
- `src/image/bind.c`：weak_bind 三处修正
- `cli/main.c`：`init` 子命令
- `tools/disasm.py`：按 vmaddr 反汇编切片的小工具
- `tests/accept/S05.sh`：本阶段固定验收
