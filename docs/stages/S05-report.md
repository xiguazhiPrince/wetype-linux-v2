# S05 阶段报告：wxime_initialize 初始化

## 1. 状态

**完成。** `bash tests/accept/S05.sh` 输出 `S05 PASS`；`make check`
（单元测试 + S01–S04 固定验收）全绿。

- 调用地址：`0x1008ec630`（`_wxime_initialize`，来自 dyld export trie）
- 调用结果：正常返回到 `ret`，对外 `{"initialized": true, "ret": 0}`
- 官方引擎自报：`Init done, engine ver:0.45.0.weekly_release/2026.09.23.b2f7520b2`
- 官方函数实际是 `void`：返回瞬间 `%eax` 是 canary（`___stack_chk_guard`），
  调用方也没有读取。对外 `ret=0` 的判据是“完整执行到 ret”，不是寄存器值。
  详见 `docs/05-init.md` 2.3。
- 网络：`strace -f -e trace=network` 跑 init，0 条 socket/connect 记录。

## 2. 配置结构体字段表

结构体 0xd0 字节、41 个具名成员（含 padding）。来源：反汇编
`0x1002b5260..0x1002b5e50` 里写回 `rbp-0x100..rbp-0x00` 的指令；
完整字段表与证据在 `docs/05-init.md` 第 2 节。

initialize **直接读取**的字段只有 7 个：

| 偏移 | 类型 | 语义 | 证据 |
|---|---|---|---|
| `0x018` | `const char *` | 引擎数据目录 | `strlen` + `std::__fs::filesystem::__status/__create_directories` |
| `0x029` | `bool` | safe mode | 日志 `", safe mode:"` 后 `elsEb` |
| `0x038` | `int32` | device pref | 日志 `", device pref:"` 后 `elsEi` |
| `0x03c` | `bool` | test mode | 日志 `", test mode:"` 后 `elsEb` |
| `0x088` | 指针 | unique_ptr，交给 `~unique_ptr<CallStack>` | `mov 0x88(%rax),%rdi; call …` |
| `0x0b8` | `float` | wevis_device_score cpu | `movss 0xb8(%rax),%xmm0` |
| `0x0bc` | `float` | wevis_device_score gpu | `movss 0xbc(%rax),%xmm0` |

另有 `0x000` 被 initialize 间接读取（`&config` 传给 `0x1008ed050`，后者
`mov (%rsi),%rcx`）。

本阶段默认值：全零 + `engine_path=<engine-dir>` + `0x04c=2` + `0x0c0=3`
（后两个是官方正常路径上的常量，见 `0x1002b5db8/0x1002b5dc2`）。

## 3. 新增的垫片 / 运行时修正

| # | 对象 | 类型 | 修法 | 不修的后果 |
|---|---|---|---|---|
| 1 | libc++ / libc++abi | 链接依赖 | `-Wl,--no-as-needed -lc++ -lc++abi`（保留 `-rdynamic`） | `recursive_mutex::lock`、`ios_base::init`、`filesystem` 全进陷阱 |
| 2 | `___stack_chk_guard` | 数据 | 宿主 `uintptr_t` canary（getrandom，低字节 0） | GOT 指向陷阱桩，读到桩内机器码，栈保护语义错误 |
| 3 | `___stack_chk_fail` | 函数 | 打印后 `abort()` | 栈被踩坏时进陷阱，没有诊断 |
| 4 | `__DefaultRuneLocale` | 数据 | 宿主 `_RuneLocale`，`__runetype` 在 0x3c，ASCII 表 | GOT 指向桩，`mov 0x3c(%rcx,%rax,4)` 读到狗屎 |
| 5 | `___stderrp` | 数据 | `&(FILE *stderr)` | `mov (%rax),%rdi` 得到桩内字节 `0x29cba49`，`fprintf` 崩 |
| 6 | `___stdoutp` | 数据 | `&(FILE *stdout)` | 同上，stdout 路径 |
| 7 | `__ZTS…` typeinfo 名字 | 数据（合成） | `shim_weak_lookup()` 返回内容为 mangled name 的持久字符串 | `typeid(std::string).name()` 为 NULL → `strdup(NULL)` 崩 |
| 8 | weak_bind 本映像定义 | 绑定语义 | 一次建“定义符号名→地址”哈希，weak 回落先查它 | 386 个 weak 符号被写 0 |
| 9 | weak_bind 同槽保护 | 绑定语义 | weak 未命中但有陷阱桩时保留桩并 `WARN` | `__Znwm/__Znam/__ZdaPv` 被覆盖成 0 |
| 10 | loguru 静态构造 | 初始化 | 只执行 `__mod_init_func[1656]`（`0x101216a30`），带“条目存在 + 序言”双校验 | 全局 `recursive_mutex` 零初始化（非递归），`futex` 永久等待 |
| 11 | 进程退出 | 生命周期 | init 末尾 `fflush(NULL); _exit(rc)` | 引擎 `__cxa_atexit` 回调指向已 `munmap` 的映像，退出时 SIGSEGV |

**没有做**：执行其余 1674 个 mod_init 项、ObjC/CF/dispatch/mach 垫片、
伪造返回值、跳过 canary 校验。

## 4. 改动文件

新增：

| 文件 | 内容 |
|---|---|
| `src/shim/data.c/.h` | 数据符号垫片、`_RuneLocale`、typeinfo 名字合成 |
| `src/engine/config.h` | `wengine_config` 布局（`_Static_assert` 钉死偏移/大小） |
| `src/engine/init.c/.h` | trie 查符号、默认配置、bootstrap、调用 |
| `src/macho/export.c` | dyld export trie 遍历 |
| `tools/disasm.py` | 按 vmaddr 反汇编切片的小工具（可选工程工具） |
| `docs/05-init.md` | 本阶段实现文档 |
| `docs/stages/S05-report.md` | 本报告 |

修改：

| 文件 | 改动 |
|---|---|
| `Makefile` | 加 `src/macho/export.c`、`src/engine/init.c`、`src/shim/data.c`；链 libc++/libc++abi |
| `cli/main.c` | `init` 子命令、`--engine-dir`、SIGNAL+寄存器快照、`_exit` |
| `src/macho/macho.h`、`loadcmd.c` | 保存 section 表；`macho_find_section()` |
| `src/macho/symtab.c` | `macho_find_defined_symbol()`、定义符号哈希索引 |
| `src/image/bind.c` | weak_bind 三处修正（保留陷阱桩 / 本映像定义 / 动态回落） |
| `src/shim/resolver.c/.h` | 垫片优先解析、`shim_data`/`shim_hit` 标记 |
| `src/engine/call.c/.h` | `wcall_int_arg()`、16 个通用寄存器快照 |
| `src/common/log.c/.h` | `wlog_warn()` |

未修改（约束要求）：`tests/accept/**`、`scripts/check.sh`、
`tests/accept/ACTIVE`、`docs/stages/S05.md`。

说明：工作区里 `docs/03-bind.md` 有一处未提交改动（DO_BIND 步进结论），
是我开始前就存在的，不是本阶段改的，我也没有动它。

## 5. 命令结果

```
$ bash tests/accept/S05.sh
ok   构建成功
ok   wxime_initialize 成功
ok   get_version 回归通过
ok   未知参数退出 2
S05 PASS
```

```
$ make check
Ran 20 tests ... OK
S01 PASS / S02 PASS / S03 PASS / S04 PASS
check.sh: OK
```

```
$ ./build/wetype init --app "$APP" --json
{"initialized": true, "ret": 0}
退出码 0

$ ./build/wetype init --app "$APP"
S05 INIT OK
退出码 0

$ ./build/wetype init --app "$APP" --no-such-flag
退出码 2

$ ./build/wetype load --app "$APP" --engine-dir /tmp
退出码 2（--engine-dir 只属于 init）

$ ./build/wetype init --app "$APP" --arch arm64
退出码 4（init 只执行 x86_64 切片）
```

引擎日志（stderr）：

```
WARN| { wxime_initialize
WARN| .   Init done, engine ver:0.45.0.weekly_release/2026.09.23.b2f7520b2,
      cell dict ver:15, wubi ver:4, stroke ver:3, commit date:202610141144,
      wevis_device_score cpu:0, wevis_device_score gpu:0,
      device pref:0, test mode:0, safe mode:0
WARN| } 0.000 s: wxime_initialize
```

崩溃路径（临时把调用地址改成 `0x123456789` 验证，验证后已移除）：

```
SIGNAL sig=11 addr=0x123456789 pc=0x123456789 phase=call
REGS rax=… rbx=… rcx=… rdx=… / rsi=… rdi=… rbp=… rsp=… /
     r8=… r9=… r10=… r11=… / r12=… r13=… r14=… r15=…
退出码 8
```

绑定统计（`bind --json` / `--verbose`，修复后）：

```
unique_symbols=4081 resolved=622 trapped=3459
binds=24774 weak_binds=1840 lazy_binds=2464
resolved_slots=6920 trap_slots=22158 zero_slots=0 skipped=0
all_targets_in_image=true
```

对照 S04 结束时的 `zero_slots=1830`，weak 回落修好后 `zero_slots=0`
（与 lead 预期一致）。

网络：

```
$ strace -f -e trace=network ./build/wetype init --app "$APP" --json
127608 +++ exited with 0 +++
（除退出记录外没有 socket/connect/getaddrinfo）
```

## 6. 撞到的崩溃与解决过程（按顺序）

1. **`futex` 永久等待**（不是崩溃）：loguru 全局 `recursive_mutex` 没跑
   静态构造 → glibc 默认非递归 mutex 上递归加锁。解决：执行
   `__mod_init_func[1656]`。先试过执行全部 1675 项，第 0 项就
   `TRAP _NSClassFromString`（退出 7），因此改为单点 + 双校验。
2. **`strdup(NULL)`**：`typeid(std::string).name()` 的 weak 导入被绑成 0。
   解决：`__ZTS` 名字合成。
3. **`fprintf(0x29cba49, …)`**：`___stderrp` 是数据导入，被绑到陷阱桩，
   解引用读到桩内 `49 ba …`。解决：stdio 数据垫片。
4. **退出时 SIGSEGV**：`__run_exit_handlers` 跳到已卸载的映像。解决：
   init 路径 `_exit`。
5. 每一步的地址、寄存器、反汇编都记进了 `docs/05-init.md`。

## 7. 已知问题

1. **bootstrap 是构建相关常量。** `0x101216a30` 只对应本机
   `WeType 3.0.2 (689)` x86_64。运行时校验“在 mod_init 数组里 + 序言
   `55 48 89 e5`”失败会退出 3，不会盲调。换版本需要重新定位。
2. **配置默认值不完整。** 官方默认配置来自 ObjC 方法返回的 0xd0 字节
   对象；当前全零 + 两个常量能完成 initialize，但不保证与官方默认值
   逐字段一致（`context`、`device_pref`、`object_88/90` 等）。
3. **引擎目录是空的。** 包内没有 engine 词库目录；initialize 只创建
   目录。S06 要出候选，得先确定词库文件来源。
4. **`_exit` 跳过 atexit。** 单进程 CLI 无影响；同进程多阶段需要改成
   保留映射 + 受控 teardown。
5. **`___stack_chk_fail` 触发时是 `abort()`（SIGABRT）**，不在
   SIGSEGV/SIGBUS/SIGILL 保护窗口内，退出码不是 8；符合规格“打印后
   abort”。
6. **返回码语义**：官方函数是 void，`ret=0` 是“正常返回到 ret”的归一化；
   如果 lead 希望 JSON 里暴露 `raw_ret`（canary），需要改契约。

## 8. 风险

1. **bootstrap 常量随版本失效**：已用双校验把它变成“可诊断失败”，但
   根治要等 ObjC/CF 运行时或动态发现。
2. **同进程二次初始化**：官方可能有全局状态，重复 `wetype init` 是
   独立进程，没有验证同进程二次调用。
3. **信号保护只覆盖单线程**：引擎当前没在 init 路径创建线程（`ps` 只
   看到主线程），但 loguru/async 的静态构造若在别的版本里起线程，
   `siglongjmp` 跨线程不安全。
4. **弱绑定语义改动影响面**：`zero_slots` 从 1830 变 0，S03 的统计
   断言仍通过；但如果后续依赖“弱符号缺失=0”的代码路径，行为会变
   （现在会得到本映像定义或陷阱桩）。
5. **`_exit` 掩盖 teardown 问题**：真实 teardown 未验证；S06 若需要在
   退出前落盘，必须重新设计生命周期。

## 9. 请 lead 决策

1. **是否接受“单点执行 loguru 构造函数”**，还是希望 S05 之后单独拆一段
   “运行时垫片（ObjC/CF/dispatch）+ 完整 __mod_init_func”？
2. **`ret` 契约**：维持“void 函数正常返回即 ret=0”，还是 JSON 里额外
   暴露 `raw_ret`？
3. **引擎数据目录**：S06 的词库来自哪里？当前 `engine_path` 是空目录，
   initialize 能过，但建会话大概率需要真实数据文件。
4. `docs/03-bind.md` 的未提交改动（DO_BIND 步进）是否随本阶段一起提交。
