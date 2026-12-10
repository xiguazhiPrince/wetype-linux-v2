# S04 阶段报告：在进程内调用官方导出函数

## 1. 状态

**通过（待 lead 复核，未提交）。**

| 验收 | 命令 | 结果 |
|---|---|---|
| 本阶段固定验收 | `bash tests/accept/S04.sh` | `S04 PASS`，rc=0 |
| 全量回归 | `bash scripts/check.sh` | `check.sh: OK`，rc=0（S01/S02/S03 + 单元测试全绿） |

关于版本断言：S04.sh 原本断言返回值匹配 `[0-9]+(\.[0-9]+)+`，但该二进制
`wxime_get_version` 的真实返回值含字母、下划线和斜杠（见 §4），脚本必然失败。
lead 在本阶段把断言放宽为「1..64 字节可打印 ASCII 且以数字点版本前缀开头」，
实现保持原样输出真实返回值，没有对结果做任何“规范化”。

## 2. 改动文件

| 文件 | 类型 | 说明 |
|---|---|---|
| `src/engine/call.h` | 新增 | `wcall_result`/`wcall_fault`、`wcall_cstring`、`wcall_readable_span` |
| `src/engine/call.c` | 新增 | 信号保护（sigsetjmp + 备用信号栈）、返回值读取与校验 |
| `src/macho/macho.h` | 修改 | 退出码 `WERR_CALL=8`/`WERR_RESULT=9`；`wmacho_symbol`；`macho_find_export` |
| `src/macho/symtab.c` | 修改 | 抽出 `wsymtab_view`；实现 `macho_find_export` |
| `src/macho/dyldinfo.c` | 修改 | **修复 S03 缺陷**：`DO_BIND` 绑定后必须前进 8 字节（见 §6） |
| `cli/main.c` | 修改 | `call` 子命令、`--init`、`prepared_image` 共享准备流程、usage |
| `Makefile` | 修改 | 加入 `src/engine/call.c` |
| `docs/04-call.md` | 新增 | `wetype call` 的使用与实现说明 |
| `docs/stages/S04-report.md` | 新增 | 本报告 |

未改动：`tests/accept/**`（其中 S04.sh 的断言由 lead 本人放宽）、
`scripts/check.sh`、`tests/accept/ACTIVE`、`docs/stages/S04.md`。

## 3. 命令结果

```
$ bash scripts/check.sh
== 单元测试 ==
Ran 20 tests ... OK
== 验收 tests/accept/S01.sh ==   S01 PASS
== 验收 tests/accept/S02.sh ==   S02 PASS
== 验收 tests/accept/S03.sh ==   S03 PASS
check.sh: OK
(rc=0)
```

```
$ bash tests/accept/S04.sh
ok   构建成功
ok   wxime_get_version 返回 0.45.0.weekly_release/2026.09.23.b2f7520b2
ok   JSON 断言通过
ok   未知符号退出 3
ok   无网络系统调用
S04 PASS
(rc=0)
```

补充的实测（全部在本机真实执行）：

| 场景 | 命令 | 结果 |
|---|---|---|
| 成功 | `call wxime_get_version` | rc=0，stdout 一行版本串 |
| 带下划线 | `call _wxime_get_version` | rc=0，同上 |
| JSON | `call … --json` | `{"symbol": "wxime_get_version", "result": "0.45.0.…"}` |
| 未知符号 | `call _wetype_no_such_symbol` | rc=3 |
| 数据符号 | `call _$s10Foundation10URLRequestV…DWP` | rc=3，`segment="__DATA_CONST"` |
| 缺符号名 | `call --app …` | rc=2 |
| `--init none` | `call … --init none` | rc=0 |
| `--init all` | `call … --init all` | rc=2，提示「初始化器执行由 S05 提供」 |
| `--init foo` | `call … --init foo` | rc=2 |
| `bind --init` | `bind … --init none` | rc=2，只有 call 支持 |
| 无网络 | `strace -f -e trace=network` | 0 条 socket/connect |
| 调用耗时 | 三次 `call` | 0.05–0.06 s |

## 4. 真机执行结论

`_wxime_get_version` 的符号表项：index 475047，`n_type=0x0f`
（`N_SECT|N_EXT`），`n_sect=1`（`__TEXT.__text`），`n_value=0x100904130`。

机器码（切片内偏移 `0x904130`，fat 文件绝对偏移 `0x908130`；x86_64 切片从
文件 `0x4000` 开始）：

```
100904130: 55                    push   %rbp
100904131: 48 89 e5              mov    %rsp,%rbp
100904134: 48 8d 05 20 11 87 01  lea    0x1871120(%rip),%rax   # 0x10217525b
10090413b: 5d                    pop    %rbp
10090413c: c3                    ret
```

字节序列：`55 48 89 e5 48 8d 05 20 11 87 01 5d c3`（14 字节）。
函数只把 `0x10217525b` 放进 `%rax` 返回。

`0x10217525b` 在 `__TEXT.__cstring`（section addr `0x10216f860`，
fileoff `0x216f860`）里，文件内容为：

```
30 2e 34 35 2e 30 2e 77 65 65 6b 6c 79 5f 72 65 6c 65 61 73 65 2f
32 30 32 36 2e 30 39 2e 32 33 2e 62 32 66 37 35 32 30 62 32 00
```

即 `0.45.0.weekly_release/2026.09.23.b2f7520b2`（42 字节 + NUL）。

结论：

1. 官方 x86-64 机器码确实在本进程里执行了：返回值指针 `0x10217525b` 落在
   我们按 S02 映射的 `__TEXT` 里，`--verbose` 打印
   `phase=call … address=0x100904130 result=0x10217525b length=42`；该地址
   的文件字节与返回值逐字节一致。
2. 不引用任何外部符号：没有栈保护取数、没有 GOT/PLT 访问、没有全局对象，
   所以本阶段 **0 条陷阱、0 个垫片**。
3. 目录名 `wetype-core-3.0.2.689` 是发行包版本（`Info.plist`：
   `CFBundleShortVersionString=3.0.2`、`CFBundleVersion=689`），不是该函数
   的返回值；二进制里搜索不到 `3.0.2.689`。引擎自报的是
   `0.45.0.weekly_release/2026.09.23.b2f7520b2`。

## 5. 陷阱清单

本阶段 `wxime_get_version` 调用路径 **没有触发任何陷阱**，也没有新增垫片。

其他导出（未初始化状态下）的实测，用于说明 S04 只是“闸门”而不是“可用引擎”：

| 导出 | rc | 第一条诊断 |
|---|---|---|
| `wxime_initialize` | 7 | `TRAP symbol=__ZNSt3__115recursive_mutex4lockEv lib=1 dylib="/usr/lib/libc++.1.dylib" index=2887` |
| `wxime_config_dict` | 7 | 同上 |
| `wxime_finalize` | 7 | 同上 |
| `wxime_get_most_commonly_used_punctuations` | 7 | 同上 |
| `wxime_warm_up_session` | 7 | 同上 |
| `wxime_delete_candidate_iterator` | 7 | 同上 |
| `wxime_clear_cell_dicts` | 7 | 同上 |
| `wxime_network_logout` | 7 | 同上 |
| `wxime_report` | 7 | `TRAP symbol=__ZNSt3__18ios_base4initEPv … index=2188 caller=0x100900b40` |
| `wxime_destroy_session` | 7 | `TRAP symbol=__ZNSt3__16chrono12system_clock3nowEv … index=527` |
| `wxime_reset_internal_cursor` | 7 | 同上 |

也就是说：一旦越过 `wxime_get_version` 这种纯函数，第一批拦路的是 libc++
运行时符号（`libc++.1.dylib`），而不是“缺少静态初始化器”本身。这正说明
S05 的初始化器执行必须和垫片/库加载一起做。

崩溃路径（退出 8）的实测：在修复 §6 的绑定缺陷之前，上面这些导出会在入口
不远处解引用空 GOT 槽；修复后它们改成命中陷阱桩（退出 7）。用临时 harness
直接调用引擎也能复现信号保护：

```
SIGNAL sig=11 addr=0x0 pc=0x… phase=call
```

返回值非法路径（退出 9）用临时 harness（不进仓库）逐一验证过：

| 返回值 | rc | detail |
|---|---|---|
| `NULL` | 9 | `null` |
| `""` | 9 | `empty` |
| `"abc\ndef"` | 9 | `not-printable` |
| 300 字节 | 9 | `too-long` |
| `0xdeadbeef` | 9 | `unmapped` |
| 可读区间内无 NUL | 9 | `unterminated` |
| 正常 `"3.0.2.689"` | 0 | — |

## 6. 过程中发现并修复的 S03 缺陷（重要）

### 6.1 现象

用 `call` 调 `wxime_initialize` 等导出时，修复前全部是：

```
SIGNAL sig=11 addr=0x0 pc=0x1008ec64c phase=call
```

故障指令是入口后第 5 条：

```
1008ec645: 48 8b 05 0c a9 b7 01  mov    0x1b7a90c(%rip),%rax   # 0x102466f58
1008ec64c: 48 8b 00              mov    (%rax),%rax            <-- 这里崩
```

即从一个 `__got` 槽读出 0 再解引用。按 dyld 语义，`0x102466f58` 应该是
`___stack_chk_guard` 的槽位，但绑定的 dump 里它被绑在 `0x102466f30`。

### 6.2 根因

`src/macho/dyldinfo.c` 的 `walk_bind_blob()` 只在
`DO_BIND_ADD_ADDR_ULEB / IMM_SCALED / ULEB_TIMES_SKIPPING_ULEB` 上推进
`seg_offset`，而 **dyld 的 `DO_BIND` 本身在绑定后也要前进一个指针宽度**。
该映像的非 lazy bind 流大量使用“连续 `DO_BIND`”来填 GOT/`__objc_data` 等
连续槽位，于是我们把这些绑定全部落在了同一个地址：`__got` 2664 个槽位里
只有 202 个不同地址被写到，其余保持 0。

### 6.3 独立验证

写了一个一次性的 Python 解码器（不进仓库），严格按 dyld 语义解释指令流：
`DO_BIND` +8、`DO_BIND_ADD_ADDR_ULEB` +8+delta、`DO_BIND_ADD_ADDR_IMM_SCALED`
+8+imm*8、`DO_BIND_ULEB_TIMES_SKIPPING_ULEB` 每项 +8+skip，地址按 64 位回绕。
结果：

| 流 | 绑定数 | 不同地址数 | 落点 |
|---|---|---|---|
| bind | 24774 | 24774 | `__objc_data` / `__data` / `__const` / `__cfstring` / `__got` / `__objc_classrefs` / `__thread_vars` / `__objc_const` |
| weak_bind | 1840 | 1840 | `__const` / `__got` / `__data` |
| lazy_bind | 2464 | 2464 | `__la_symbol_ptr`（该 section 正好 2464 槽） |

没有一条落在 section 之外，说明解码语义正确。

### 6.4 修复与效果

修复是一行语义修正（`case 0x90` 的 `advance` 改为 `true`），外加注释说明。
修复前后对比：

| 指标 | 修复前 | 修复后 |
|---|---|---|
| bind dump 记录数 | 29070 | 29078 |
| 不同槽位地址 | 20116 | 29068（10 个是 bind/weak 同槽的正常重叠） |
| `__got` 记录 / 不同地址 | 1721 / **202** | 1729 / **1719** |
| `___stack_chk_guard` 槽位 | 错绑到 `0x102466f30` | 正确 `0x102466f58` |
| `skipped` 槽位 | 8 | 0 |
| 调 `wxime_initialize` | SIGSEGV(8) 空 GOT | TRAP(7) libc++ 符号 |

修复后 S01/S02/S03/S04 全部通过，`bind --json` 的统计口径不变
（`binds=24774`、`weak=1840`、`lazy=2464`、`rebases=197363`、
`resolved=242`、`trapped=3839`）。

**注意：** `docs/03-bind.md` 第 2.3 节写着「`DO_BIND` 本身不移动偏移」，
这个结论是错的，应该改成「`DO_BIND` 也前进 8 字节」。该文件不在本阶段
文档白名单里，我没有改，请 lead 决定是否随本阶段一起更新。

## 7. 垫片清单

本阶段 **未新增任何垫片**。`wxime_get_version` 用不到，补了也只是死代码。

S05 的第一批需求（供参考）：

| 符号 | 现状 | 建议 |
|---|---|---|
| `__ZNSt3__115recursive_mutex4lockEv` 等 libc++ 符号 | 陷阱（index 2887） | 宿主已装 `libc++.so.1` / `libc++abi.so.1`，`nm -D` 能查到这些符号；建议 dlsym 失败后回退 `dlopen` libc++ |
| `__ZNSt3__18ios_base4initEPv` | 陷阱（index 2188） | 同上 |
| `__ZNSt3__16chrono12system_clock3nowEv` | 陷阱（index 527） | 同上 |
| `___stack_chk_guard` | 陷阱；glibc **不导出** `__stack_chk_guard` | 必须做数据符号垫片：给一个 8 字节可写变量，所有槽位指向它 |
| `___cxa_guard_acquire` / `___cxa_atexit` | 陷阱 | libc++abi 或垫片 |
| `__error` | 陷阱 | 垫片（返回 `&errno`） |

关于 `___stack_chk_guard` 的一个实测更正（S05 规划时容易踩）：

- 修复前该槽位从未被绑定（值为 0），`mov (%rax),%rax` 才崩；
- 修复后槽位指向陷阱桩（可读的 RX 内存），该指令**不会崩**，它会读到
  桩内前 8 个字节当作 canary；`wxime_initialize` 已经越过这一条、走到
  libc++ 的 `recursive_mutex::lock` 陷阱（rc=7）。
- 所以 S05 需要真实数据垫片的原因不是“这里会崩”，而是栈保护语义要求一个
  真正的 canary 变量，并且 `___stack_chk_fail` 也需要真实实现；不要按
  “先修空指针崩溃”去定位。

## 8. 已知问题

1. **`--init all` 目前退出 2**。实现只接受 `none`；`all` 会打印
   「初始化器执行由 S05 提供，本阶段只接受 none」并返回 2。本映像
   `__DATA_CONST.__mod_init_func` 有 **1675 项**（0x3458 字节 / 8），
   S05 接入后需要按顺序执行。
2. **weak_bind 的 0 会覆盖同槽的 trap**（S03 既有策略）。全量 10 个槽位同时
   出现在 bind 和 weak_bind 流里（例如 `__Znwm`、`__Znam`、`__ZdaPv`、
   `__ZTISt12length_error`），`image_bind_all` 顺序是 bind → weak → lazy，
   后跑的 weak 把未解析符号写成 0。调用 `operator new` 系列会跳到 0。
   本阶段没有改（属 S03 语义决策），需要 lead 决定 S05 是否改成
   “weak 未命中时保留 trap 或回退 libc++”。
3. 其余导出仍不可用：缺 libc++ 垫片和静态初始化，均退出 7。
4. 返回值校验只支持 C 字符串；`std::string` / Objective-C 返回值未适配。
5. 信号保护只覆盖 `SIGSEGV/SIGBUS/SIGILL`（规格要求），不含
   `SIGFPE/SIGTRAP/SIGABRT`。
6. 调用没有超时/隔离，若引擎阻塞会挂住进程。

## 9. 风险

1. **网络风险**：`_socket/_connect/_getaddrinfo/_send/_recv` 在 S03 绑定阶段
   被 `dlsym` 解析成**真实 libc 实现**，不是陷阱桩。任何调用触网逻辑的导出
   都可能真的发起连接。本阶段只调 `wxime_get_version`（无导入），并用
   `strace -f -e trace=network` 断言 0 个 `socket`/`connect`；没有对另外
   48 个导出做遍历调用，避免在初始化器/垫片补齐前产生真实网络流量。
2. **CET/IBT**：本机默认未启用（`x86_Thread_features` 为空）。若通过
   `GLIBC_TUNABLES` 打开 IBT，官方函数入口没有 `endbr64`，间接调用会触发
   #CP（表现为 SIGSEGV），会被信号保护转成退出 8。
3. **依赖 `/proc/self/maps`**：返回值可读性判断依赖它。若 `/proc` 不可读，
   回退为“假定可读”，此时跨页野指针会走信号保护并以 8 结束（而不是 9）。
4. **只覆盖主线程**：信号处理器按进程安装，但若后续阶段在调用中创建线程，
   其他线程的同类信号也会进入同一个 handler；需要 S05+ 重新评估。
5. **绑定修复的连带影响**：S03 的写入地址变正确后，之前“写错位置”掩盖的
   问题会暴露（例如 weak 覆盖、libc++ 依赖）。这是好事，但 S05 要以修复后
   的绑定结果为准重新评估“哪些符号真能解析”。

## 10. 给 S05 的输入

1. 初始化器：`__DATA_CONST.__mod_init_func` 1675 项；另有
   `__DATA.__thread_vars` 56 个绑定槽。
2. 首批陷阱符号（按出现频率）：libc++ 的
   `recursive_mutex::lock`、`ios_base::init`、`chrono::system_clock::now`。
3. 宿主库可用性：`libc++.so.1`、`libc++abi.so.1` 已安装且导出上述符号；
   `__stack_chk_guard` 需要自造数据垫片。
4. 建议把 `wetype call` 当作“单函数可用性探针”反复使用：它能给出
   `TRAP symbol=…`（缺垫片）、`SIGNAL … pc=…`（真崩溃）、`RESULT … detail=…`
   （返回值异常）三类确定信号，便于逐符号推进。
5. 建议给 `call` 增加 `--timeout` 或子进程隔离，再开始执行初始化器
   （1675 个构造里大概率有阻塞/长循环）。