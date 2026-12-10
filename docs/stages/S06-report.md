# S06 阶段报告：运行时适配

## 1. 状态

**通过（`S06 PASS`）**。

```
== 验收 tests/accept/S06.sh ==
ok   构建成功
ok   加载 libc++16
ok   init 成功
ok   运行时报告符合预期
ok   get_version 回归通过
ok   无网络系统调用
S06 PASS
```

- S01–S05 回归：`make check` → `check.sh: OK`，全绿。
- 本阶段定位为“运行时适配”；会话/候选（`create_session` 及之后的
  组件图）转入 S06b，说明书见 `docs/stages/S06b.md`。
- 按要求没有在 S06 收尾阶段再尝试 `create_session`。

## 2. 交付内容

### 2.1 libc++16 运行时

- `Makefile`：`LLVM16_PREFIX ?= $(HOME)/.local/opt/llvm16`，链接
  `-L$(LLVM16_LIBDIR) -Wl,-rpath,$(LLVM16_LIBDIR)
  -Wl,--no-as-needed -lc++ -lc++abi -lunwind -ldl`；缺
  `$(LLVM16_LIBDIR)/libc++.so` 时给出明确错误并退出 1。
- `tools/fetch-llvm16.sh`：下载/解包 `libc++1-16`、`libc++abi1-16`、
  `libunwind-16` 三个 deb 到 `LLVM16_PREFIX`；可重复执行；补
  `libc++.so`/`libc++abi.so`/`libunwind.so` 软链；支持
  `WETYPE_LLVM16_DEBS` 离线目录。
- 必要性：引擎镜像是 macOS libc++ 16（`[abi:v160006]`）编译的；宿主
  libc++ 22 的 `__thread_struct` 改成了 pimpl，`std::thread` 线程退出时
  TSD 析构与引擎内联的删除逻辑重叠，会崩在
  `__nptl_deallocate_tsd → pthread_mutex_unlock(NULL)`。
- `ldd build/wetype` 现在解析到
  `~/.local/opt/llvm16/.../libc++.so.1`（RUNPATH 写进 ELF，不依赖
  `LD_LIBRARY_PATH`）。

### 2.2 `wetype runtime-report --app <app> --json`

跑一次 initialize 后输出：

```json
{"libcxx":{"version":"16","path":"/home/x/.local/opt/llvm16/usr/lib/llvm-16/lib/libc++.so.1.0"},
 "shims":{"stack_guard":true,"stderr":true,"rune_locale":true},
 "log_appender":"patched","tlv":"tu-shared","network":"denied",
 "ctors":{"mode":"safe","executed":7,"skipped":0},"engine":{"initialized":true}}
```

- `libcxx.version` 不写死：`dlsym` 找
  `_ZNSt3__115__thread_structC1Ev` → `dladdr` → `realpath`，路径含
  `llvm-16`/`llvm16` 才报 `16`；不是 16 时以 9 退出。
- `ctors` 统计来自 `src/engine/init.c` 的全局计数；safe 模式
  `executed=7, skipped=0`，`WETYPE_CTOR_ALL=1` 时 `mode=all`，
  `executed/skipped` 是实际统计。

### 2.3 垫片与运行时补丁

- 日志 appender 运行时补丁：`Manager` 全局 `0x10273f628`、对象
  `0x10273f630`、`Impl+0x70` 换成宿主 no-op 假 appender（vtable 全指向
  `xor eax,eax; ret`），带 Manager/Impl 非空、槽位可读、回读校验。
  注意 getter `0x10114bfb0` 会直接返回镜像内静态 Manager，不一定写
  全局，必须用返回值。
- TLV：descriptor 按 `+0x08` 的 key 共享 64 KiB 块、`+0x10` 是块内
  offset（二进制 dump 确认 56 个 descriptor 的 key 全 0、offset
  0x0..0x548，等价于整个映像一块）。
- 网络拒绝桩（解析阶段直接绑定，不发真包）：
  `_socket`（ENETDOWN）、`_connect`（ECONNREFUSED）、
  `_bind`/`_listen`/`_accept`（ENETDOWN）、`_getaddrinfo`（EAI_FAIL，
  result=NULL）、`_gethostbyname`（NULL/ENETDOWN）、`_getnameinfo`
  （EAI_FAIL，清空输出）、`_sendto`/`_sendmsg`/`_send`（ENETDOWN）。
  每次拒绝在 `--verbose` 下记录 `phase=net denied=<name> caller=0x...`。
  实测 init/runtime-report 的 strace network 均为 0。
- 其余沿用 S05/S06 的垫片：Darwin `mmap` flags、pthread 静态初始化
  签名、`__chkstk_darwin`（保留 rax）、Darwin `struct stat`、kqueue/
  kevent、`open`/`fcntl` 转换、CF 时区 NULL、`CFRelease` no-op 等。

### 2.4 全量 ctor 实验结论（诊断入口）

`WETYPE_CTOR_ALL=1` 时容错执行全部 1675 个 `__mod_init_func`：

```
total=1675 ok=1664 trap=10 signal=1 timeout=0 spawn_fail=0
```

- 10 个 trap 全是 ObjC/Foundation（`_NSClassFromString`、
  `_objc_autoreleasePoolPush`、`_objc_msgSend`、`_objc_alloc_init`、
  `_objc_setHook_getClass`、`_mach_timebase_info`）。
- 1 个 signal：index 686（0x100ddf830），异常进入引擎 terminate 路径时
  全局 fatal handler 还是 NULL，`call *0` → SIGSEGV，被恢复循环记为 skip。
- 跑完全量 ctor 后 initialize 仍不能完成：`io_services.cpp`
  （index 1641）启动的线程退出时依旧走
  `__nptl_deallocate_tsd → __thread_struct::~__thread_struct →
  pthread_mutex_unlock(NULL)`；换成 libc++16 后在本机实测仍是同一
  落点（pc 在 glibc `___pthread_mutex_unlock+4`，gdb 栈显示
  libc++16 的 `~__thread_struct`）。跳过 `io_services` 会卡在等
  IO service future；跳过 `user_id.cpp` 会 `stoull("")`。
- 因此默认 `ctors.mode=safe`（loguru + TU67 + resources + 4 个
  user_dict 组件），全量执行只作诊断，不参与验收。

## 3. 验收与回归证据

- `tests/accept/S06.sh`：全部 ok，`S06 PASS`（见上）。
- `make check`：S01–S05 全 PASS，`check.sh: OK`。
- `ldd build/wetype`：`libc++.so.1 → ~/.local/opt/llvm16/...`。

## 4. S06b 的继续点

- 当前 `wetype type`（默认路径）能走完 initialize、config_dict、用户
  词典/热词加载；`create_session` 在会话适配器构造处崩溃：
  `pc=0x10099d59e/0x10099d5a1`，`rdi=*(adapter+0xb28)==NULL`。
- 该 shared_ptr 由 `SessionCreator` 在 `0x10095b691` 通过
  `virtual +0x5c8(id=0x86)` 生成，返回空；即资源/会话组件表里
  id `0x86` 的组件没有建出对象。
- `wxime_select_candidate`（0x1008fd7a0）的 6 寄存器 + 6 栈参数语义
  仍未确认；S06 里 `--select` 保持明确报错（返回 3），不猜测调用。
- 建议 S06b 先逆向 `Resources` 的组件注册表（id 0x86）和
  `0x10099d3f0` 适配器的依赖，再回来接 `process_input/candidate_next`。

## 5. 变更文件

- 新增：`src/engine/session.c|h`、`src/engine/type.c|h`、
  `tools/fetch-llvm16.sh`
- 修改：`Makefile`、`cli/main.c`、`src/engine/call.c|h`、
  `src/engine/init.c|h`、`src/shim/data.c|h`
- 文档：`docs/06-session.md`、本文件
- 未改：`tests/accept/**`、`scripts/check.sh`、`tests/accept/ACTIVE`、
  `docs/stages/S06.md`、`docs/stages/S06b.md`
- 未 commit。

## 6. 遗留事项（不阻塞 S06）

1. `--select` 参数语义（S06b）。
2. 用户词典根目录固定为 `<engine>/user_dict`，引擎在其下建
   `v5/<uid>`；如需更换根目录改 `wxime_config_dict` 第三个参数。
3. CF 时区两个符号用 NULL、`CFRelease` 用 no-op，均属非核心日志路径。
4. 全量 ctor 的 TSD 崩溃在 libc++16 下仍复现，S06b 如需全量启动
   再单独处理。