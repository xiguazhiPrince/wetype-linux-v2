# 06 运行时适配与会话（S06 记录；会话部分转入 S06b）

本文记录 S06 阶段的运行时适配（libc++16、垫片、全量 ctor 结论）以及为
S06b 准备的 `create_session / process_input / candidate_next /
select_candidate` 逆向结论与宿主结构体。

**S06（运行时适配）已通过验收**：`tests/accept/S06.sh` 全部 ok。
**会话/候选**（`create_session` 及之后的组件图）转入 S06b，说明书见
`docs/stages/S06b.md`；本文第 8 节保留 S06b 的继续点。

## 0. libc++16 运行时（必须）

引擎镜像是 macOS libc++ 16 编译的（符号带 `[abi:v160006]`），宿主自带
的 libc++（Ubuntu 24.04 是 22）在 `std::thread` 的 `__thread_struct`
上 ABI 不兼容：线程退出时 `__nptl_deallocate_tsd` 会调用到已释放的
impl，表现为 `pthread_mutex_unlock(NULL)` 或 `free(): invalid pointer`。

宿主固定链接 LLVM 16 运行时：

```
LLVM16_PREFIX ?= $(HOME)/.local/opt/llvm16
-L$(LLVM16_PREFIX)/usr/lib/x86_64-linux-gnu
-Wl,-rpath,$(LLVM16_PREFIX)/usr/lib/x86_64-linux-gnu
-Wl,--no-as-needed -lc++ -lc++abi -lunwind
```

`tools/fetch-llvm16.sh` 负责下载/解包 `libc++1-16`、`libc++abi1-16`、
`libunwind-16` 三个 deb（可重复执行，补 `libc++.so` 等无版本号软链）。
`make wetype` 在缺运行时的时候给出明确错误并退出 1。

`wetype runtime-report --app <app> --json` 会跑一次 initialize，输出：

```json
{"libcxx":{"version":"16","path":"/home/x/.local/opt/llvm16/usr/lib/llvm-16/lib/libc++.so.1.0"},
 "shims":{"stack_guard":true,"stderr":true,"rune_locale":true},
 "log_appender":"patched","tlv":"tu-shared","network":"denied",
 "ctors":{"mode":"safe","executed":7,"skipped":0},"engine":{"initialized":true}}
```

`libcxx.version` 不是写死的：用 `dladdr` 取实际加载的
`_ZNSt3__115__thread_structC1Ev` 所在库路径，再 `realpath`，路径里含
`llvm-16`/`llvm16` 才报 `16`；不是 16 时 runtime-report 以 9 退出。

## 1. 结论摘要

- `wxime_initialize` 之外还缺三块**全局单例/注册表**，宿主必须显式建出来：
  1. 服务注册表（`0x102740238`，初始化函数 `0x101181510`）；
  2. 词典 loader 工厂表（`0x10273f658`，初始化函数 `0x101162fd0`）；
  3. 全局 UserID（`0x102740240`，构造器 `0x101182860`）。
- 资源管理器（ResourceMgr）只有在跑过一次 `wxime_config_dict` 后才进入
  “ready”状态；`wxime_add_cell_dict` 在此之前一律返回错误并打印
  `Resource not init ,invoke config dict first`。
- `wxime_config_dict` 的参数不是 JSON，而是
  `{0x18 字节条目数组, 条目数, 用户词典根目录}`；条目按 0x18 字节排布。
- 引擎在当前状态下能完成：初始化、加载 5 本核心词典（含 HyperParams）、
  用户词典目录与锁、UserID 构造；`create_session` 内部仍有空指针。

## 2. `wxime_create_session` 的配置结构（0x138 字节）

`_wxime_create_session = 0x1008f4c40`，唯一直接调用点 `0x1002b02ab` 前
`memcpy` 长度是 `0x138`（`0x1002b0438`）。`llvm-nm -C` 在镜像里能看到
`wxime::session_config` 与 `wxime::config` 的符号关系
（`wxime_session_config13_wxime_config`），并且 UserID 配置组件的
`operator()`（`0x1011823e0`）把 `wxime_config` 的 0xd0 字节整体复制到栈上，
随后按 `+0x40/+0x48`、`+0x58/+0x60`、`+0x68/+0x70`、`+0x78/+0x80`
读取四个 `string_view`。

因此本阶段把 `wsession_config` 建模为：

```
0x000..0x0cf   wxime::config（公共配置，0xd0 字节；+0x00 是指向真正
               0xd0 配置的指针，+0x18 是 work_dir/engine_path）
0x0d0..0x137   会话选项（0x68 字节）
```

S05 文档里“0x000 async、0x001 flag_01……”的字段表，实际对应的是
**0x0d0 之后的会话选项**，不是配置起点。本阶段的结构体保留 0x138 尺寸、
用 `_Static_assert` 钉住关键偏移，并在 `wsession_config_init()` 里：

- 公共配置的四个 string_view 填 `"0"`（libc++ 短字符串，首字节 0x02）；
  第 4 个（`+0x78`）会被 UserID 构造器 `stoull`，空串会抛
  `std::invalid_argument`。
- 会话选项的 `flag_01 = 1`、`flag_128 = 1`（官方构造点写入的两个常量）。

`+0x00` 自指会破坏用户词典路径，已回退；目前保持 0。

## 3. `wxime_process_input` 参数

`_wxime_process_input = 0x1008fb3f0`，唯一直接调用点 `0x1002b1ae9` 前：

```
rdi = session
rsi = 文本指针
rdx = UTF-8 字节长度（低 32 位；高 32 位非零则 ud2）
rcx = &本地结果结构（rbp-0x58）
r8  = 0x10
```

即 `(session, const char *text, int len, void *result, int flags)`。
宿主侧：

- 整串模式：`flags = 0x10`，`text = --text` 整串；
- 逐键模式（`--keys`）：`flags = 0`，每次送 1 字节；
- 第 4 参是官方未初始化的结果结构，宿主给一个 0x200 字节清零缓冲。

## 4. 监听器与候选

`_wxime_add_session_listener = 0x1008fa8a0`，官方调用点 `0x1002b04ce` 注册的
是一个 0x810 字节的适配器对象：函数指针在 `+0xb30`，上下文在 `+0xb38`；
事件到达时以 `(sessid, payload, event_type, 1, adapter_this)` 调用。
宿主当前的 `session_event` 只做取证（`--dump-events` 时打印 a2/a3 的前 64
字节），不依赖它做同步。

候选的兜底路径是 `wxime_candidate_next(session, &record)`：

- 第一个参数是**会话**，不是迭代器；
- 第二个参数是 0x70 字节候选记录；
- 记录布局：`+0x00 text 指针`、`+0x08 text 长度 int32`、`+0x10 comment
  指针`、`+0x18 comment 长度 int32`；
- 返回 bool，逐条取到 false 为止，最多 64 条。

`wxime_select_candidate = 0x1008fd7a0` 有两个官方调用点
（`0x100169f3f`、`0x10016aa0b`），都是 6 个寄存器参数 + 6 个栈参数，
两个调用点传的结构体不同。**参数语义尚未确认**，本阶段不猜测调用；
`--select` 会打印明确错误并返回 3，待下一阶段补齐。

## 5. 数据目录结论

- `engine_path` 指向 `state/engine` 即可，必须真实存在且可写；
  用户词典根目录是 `<engine>/user_dict`，由宿主创建。
- 词典目录只认 `WeType.app/Contents/Resources/imeData.bundle`（或显式
  `--dict-dir`）。`Contents/Resources` 本身也可以，但 `index.json` 在
  bundle 里，优先 bundle。
- 空目录只能过 `initialize`，`config_dict` 会因为拿不到词典条目而失败。
- 用户数据全部落在 `~/.local/share/wetype-linux/state/engine`（或
  `$XDG_DATA_HOME`），不写 App 目录。
- `wxime_config_dict` 的第三个字段是**用户词典根目录**，不是 JSON；
  传 `"{}"` 时引擎真的会 `openat("{}/v5/.user_dict_repair.lock")`。
  必须传 `<engine>/user_dict`。

## 6. 调用顺序（宿主实现）

```
prepare/map/bind
  → 服务注册表 0x101181510
  → 配置组件 TU（resources / user_dict / 全局 config）
  → 词典工厂表 0x101162fd0
  → wxime_initialize(engine_path)
  → wxime_config_dict(词典条目[], 条数, <engine>/user_dict)
  → UserID 构造器 0x101182860 → 写 0x102740240
  → wxime_create_session(&config 0x138)
  → wxime_add_session_listener
  → wxime_process_input (整串 flags=0x10 / 逐键 flags=0)
  → wxime_candidate_next 循环收候选
  → fflush(NULL); _exit(0)
```

其中 `wxime_config_dict` 收尾阶段可能抛 `wxime::base::Exception`
（“no hyper_params_” 等）；宿主用 `sigsetjmp/siglongjmp` 把 fatal handler
变成可逃逸窗口，词典已经 mmap/注册的部分继续保留。`hpmac_base.bin`
（`type=0x40000`，`dict_type=6`）是 HyperParams 词典，必须放进条目表，
否则收尾检查会抛 “no hyper_params_”。

## 7. 垫片清单（本阶段新增）

| Mach-O 符号 | 宿主实现 | 原因 |
| --- | --- | --- |
| `__tlv_bootstrap` / `__tlv_atexit` | 每描述符 64 KiB 块 / 记录后返回 | 静态 TLS 与线程退出注册 |
| `___error` | 返回 `&errno` | Darwin errno 访问器 |
| `_mmap` | 翻译 `MAP_ANON(0x1000) → MAP_ANONYMOUS(0x20)` | Darwin 的 MAP_ANON 在 Linux 是 MAP_EXECUTABLE，tcmalloc 直接 EBADF |
| `_pthread_mutex_*` / `_pthread_cond_*` / libc++ `std::mutex` | 首次使用时把 Darwin 签名 `0x32AAABA7`/`0x3CB0B1BB` 清零 | Darwin 静态初始化器在 glibc 眼里是“已加锁”，会死锁 |
| `_pthread_mutexattr_settype` | Darwin NORMAL/ERRORCHECK/RECURSIVE → Linux | 常量顺序不同 |
| `____chkstk_darwin` | naked 汇编按页探测、原样保留 rax | 调用方用 rax 做 `sub rsp`，C 版本会破坏栈对齐 |
| `_stat$INODE64` / `_lstat$INODE64` / `_fstat$INODE64` | 翻译成 Darwin `struct stat`（144 字节，`st_size @0x60`） | 引擎直接读 `+0x60`，Linux 布局在 `+0x30` |
| `_kqueue` / `_kevent` | eventfd + poll，注册请求返回 0 | asio 初始化不中断 |
| `_open` | Darwin open flags → Linux，用户词典锁父目录补建 | 常量不同；恢复锁在清理后、建目录前打开 |
| `_fcntl` | `F_GETLK/F_SETLK/F_SETLKW` 7/8/9 → 5/6/7，`struct flock` 布局转换 | 文件锁否则报 “No such process” |
| `_CFTimeZoneCopyDefault` / `_CFTimeZoneGetName` | 返回 NULL（调用点有 NULL 检查） | 日志时区名需要 CoreFoundation |
| `_CFRelease` | no-op | 与上面的 NULL 时区配套 |

### 6.1 网络拒绝桩（启动期安全要求）

批量执行 ctor 等于跑 App 启动代码，里面可能有 Sentry/遥测/云同步
初始化。所有这些导入在解析阶段直接绑到拒绝桩，不会发真包：

| 符号 | 行为 |
| --- | --- |
| `_socket` | `errno=ENETDOWN`，返回 -1 |
| `_connect` | `errno=ECONNREFUSED`，返回 -1 |
| `_bind` / `_listen` / `_accept` | `errno=ENETDOWN`，返回 -1 |
| `_getaddrinfo` | `*result=NULL`，返回 `EAI_FAIL` |
| `_gethostbyname` | `errno=ENETDOWN`，返回 NULL |
| `_getnameinfo` | 清空 host/service，返回 `EAI_FAIL` |
| `_sendto` / `_sendmsg` / `_send` | `errno=ENETDOWN`，返回 -1 |

每次拒绝按 `--verbose` 记录 `phase=net denied=<name> caller=0x...`，
caller 是引擎里的返回地址。实测全量 ctor + 默认路径都没有触发过联网
调用（0 条 denied），`strace -f -e trace=network` 也保持 0 条
socket/connect。

### 7.1 日志 appender 运行时补丁（lead 给的线索，已实现）

`wxime::logging::Manager` 的全局槽在 `0x10273f628`，对象本体在
`0x10273f630`，getter 是 `0x10114bfb0`；布局 `Manager+0x08 = Impl`，
`Impl+0x70 = appender`。用户词典第一条带 KV 的日志会走：

```
0x10114bf29  rax = *(Manager+8)       ; Impl
0x10114bf2d  rdi = *(Impl+0x70)       ; appender
0x10114bf3e  rax = *(rdi)             ; vtable
0x10114bf45  call *0x18(%rax)         ; appender->Log(...)
```

App 的日志初始化没跑，`Impl+0x70` 为 NULL。`src/engine/type.c:
patch_log_appender()` 在 `wxime_initialize` 之后：

1. 先读 `0x10273f628`，为空再调 getter（getter 可能直接返回
   `0x10273f630`，不一定写全局，必须用返回值）；
2. 校验 Manager/Impl 非空、`Manager+8` 与 `Impl+0x70` 可读；
3. 槽位为空时写入宿主自建的假 appender：对象首字段是 vtable，
   vtable 32 项全部指向 `xor eax,eax; ret` 的空实现；
4. 写入后回读校验；失败按版本不匹配返回 3（`WERR_INPUT`）。

这一步之后日志空指针崩溃消失，config_dict 能继续走完。

### 7.2 TLV 块必须按 TU 共享

早期实现按 descriptor 各分配 64 KiB，导致同一 TU 的两个 TLV 变量看到
不同内存；asio 线程池的 TLS 指针因此读到 `0x4e` 这种垃圾值，崩在
`0x10121179e`（`async::threadpool_scheduler::schedule`）。现在按
descriptor+0x08 的 key 共享块，同一 key 复用一块、offset 取块内偏移。

> 后来用二进制 dump 确认：本映像 56 个 TLV descriptor 的 key 全是 0，
> offset 是 0x0..0x548 的块内偏移，等价于“整个映像一块存储”。按 key
> 共享与按 descriptor 分块在 offset 唯一时行为相同，当前实现保留按 key
> 共享。

### 7.3 全量 `__mod_init_func` 实验（诊断用，`WETYPE_CTOR_ALL=1`）

按 lead 的方案实现了容错批量执行：每个 ctor 用 `sigsetjmp` 保护，
SIGSEGV/SIGBUS/SIGILL 与陷阱桩命中都 `siglongjmp` 回来记 skipped；
`WETYPE_CTOR_THREAD=1` 时改独立线程 + 2 秒 `pthread_timedjoin_np`。

实测（默认主线程模式）：

```
phase=bootstrap ctors total=1675 ok=1664 trap=10 signal=1 timeout=0 spawn_fail=0
```

10 个 trap 全部是 ObjC/Foundation（`_NSClassFromString`、
`_objc_autoreleasePoolPush`、`_objc_msgSend`、`_objc_alloc_init`、
`_objc_setHook_getClass`、`_mach_timebase_info`）；1 个 signal 在
index 686（0x100ddf830，进入引擎 terminate 路径时全局 fatal handler
还是 NULL，`call *0` → SIGSEGV，被恢复循环记为 skip）。

跑完全量 ctor 后 `wxime_initialize` **不能完成**，两种失败：

1. 包含 `io_services.cpp`（index 1641，0x101181910）：
   `__nptl_deallocate_tsd → std::__1::__thread_struct::~__thread_struct →
   pthread_mutex_unlock(NULL)`，pc 在宿主 libc 的
   `___pthread_mutex_unlock+4`。根因是 **libc++ ABI 代差**：引擎镜像按
   macOS libc++ 16（`[abi:v160006]`）内联 `std::thread` 的 TSD 逻辑，
   宿主是 libc++ 22（`__thread_struct` 改成 pimpl，构造时 new 0x30 字节
   impl）；线程退出时 TSD 析构与引擎的 unique_ptr 删除重叠，读到已释放
   impl，拼出空 mutex。这不是补一个符号能解决的，需要 v16 版 libc++
   运行时。
2. 跳过 `io_services`：initialize 会卡住（rc=124，等 IO service 的
   future 永不完成）；再跳过 `user_id.cpp` 则会在 initialize 里出现
   `stoull("")`（该 TU 的配置组件从 `wxime_config` 的四个 string_view
   取 uin）。给 `wengine_config` 的 +0x40/+0x58/+0x68/+0x78 填 `"0"`
   之后 stoull 消失，但仍卡在缺 IO service 的等待上。

结论：全量 ctor 路线在当前宿主（libc++ 22）不可用。默认回到安全清单
（loguru + TU67 + resources + 4 个 user_dict 组件），全量执行只保留为
`WETYPE_CTOR_ALL=1` 诊断入口，skip 清单与统计见运行日志。

另外，`__DATA_CONST,__mod_init_func` 里只跑“配置组件注册”那一批 TU，不是
全部 1675 个（全部跑会撞 ObjC/CF/kqueue）。必需清单在
`src/engine/init.c:g_required_initializers`，含 loguru、resources、
user_dict 四个组件；`WETYPE_EXTRA_INIT=0x...` 可临时追加诊断。

## 8. S06b 继续点（S06 不阻塞）

日志 appender 补丁之后，默认路径已经能走完 `config_dict`（用户词典、
热词、恢复锁都通过）。S06b 要从 `create_session` 内部的会话适配器构造
继续，当前崩点：

- 会话适配器构造器 `0x10099d3f0`（0x810 字节对象）；
- 它把第 2 个参数 `shared_ptr` move 到 `adapter+0xb28`；
- 结束时 `rdi = *(adapter+0xb28)`、`rax = *(rdi)`、`call *0x2a0(%rax)`；
  `rdi == NULL` → `pc=0x10099d5a1` SIGSEGV。
- 该 `shared_ptr` 由 `SessionCreator` 在 `0x10095b691` 通过
  `virtual +0x5c8(id=0x86)` 生成到 `-0x330`，返回的是空指针。

即：会话工厂里 id 0x86 的组件没有建出非空对象。这仍属于 App 启动编排
缺失，需要继续确认 `0x5c8` 这个虚函数属于哪个服务、id 0x86 对应哪个
组件。

已经排除/修掉的前置崩溃（按出现顺序）：

1. `initialize` 的 `work_dir` 为空 → ResourceMgr 抛 `Work dir empty!`；
2. Darwin 静态 mutex 签名导致 futex 死锁；
3. tcmalloc `mmap` EBADF；
4. `__chkstk_darwin` 把 rax 破坏导致 rsp 未对齐；
5. `fstat` 布局导致词典 `mmap size:0`；
6. `add_cell_dict` 时资源未 init → 改走 `config_dict`；
7. `hpmac_base.bin` 未加载 → `no hyper_params_`；
8. 全局 UserID 为空 → `stoull("")`；
9. `CFTimeZoneCopyDefault` 陷阱。

默认路径的 logging appender 已经补掉；剩余阻塞是会话工厂里 id 0x86 的
组件为空。

剩下的空指针在会话构造内部，可能还需要：
- 全局配置组件（TU `0x101182d40`）注册后提供的其他单例；
- 或 `wxime_select_candidate` 之前的会话选项/资源字段。

## 9. 复现

```sh
make wetype
./build/wetype type --app "/home/x/文档/wetype-core-3.0.2.689/WeType.app" \
  --text nihao --verbose
bash tests/accept/S06.sh
```

`--select` 目前返回 3（参数语义未确认），`--json` 会输出
`{"input":"nihao","candidates":[...],"committed":null}` 的候选部分（如果
create_session 成功）。
