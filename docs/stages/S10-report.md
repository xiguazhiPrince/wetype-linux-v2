# S10 实现报告：隔离、自愈与断网沙箱

tree：`tree-dedc828b592897c2`　task：`s10`

## 1. 结果

- `bash tests/accept/S10.sh` → `S10 PASS`
- `make check` → `check.sh: OK`（S01–S09 全绿，日志见下）

## 2. 架构：监督进程 + 引擎子进程

```
wetype host（监督进程）
  ├─ 创建 AF_UNIX 监听 socket（自己留一份 fd）
  ├─ 预检 bwrap/seccomp、读取自身 netns
  ├─ fork/exec 引擎子进程（默认 bwrap；失败时 WARN 后走 --no-sandbox 语义）
  │    fd 3 = 监听 socket（子进程 accept）
  │    fd 4 = 就绪管道（子 → 父："ready <engine-version>"）
  │    fd 5 = 宿主 pid 管道（父 → 子，十进制 pid）
  ├─ 等就绪 → 打 ready 行 → waitpid 看护
  └─ 崩溃 → 退避重启；60s 内 5 次 → degraded（自己应答 engine-unavailable）
```

选择「子进程持监听 fd 并 accept」而不是「父 accept + SCM_RIGHTS 转发」：监督进程
完全不接触引擎映像，崩溃隔离干净；重启不需要搬运连接/会话状态。监听 fd 经
exec 继承，父进程保留副本用于 degraded 应答。

### 关键实现点

1. **宿主命名空间 pid**：引擎在 `--unshare-pid` 里，`getpid()` 是命名空间内部
   pid（实测为 2），外部 `kill` 打不到。监督进程扫描 `/proc`：按 argv[1] ==
   `host-worker` 找候选，再沿 `PPid` 链确认是本次 bwrap 子进程的后代，把宿主
   pid 经 fd 5 交给子进程。`health.pid` 因此是可被外部杀死的真实 pid。
2. **fd 5 必须在 engine init 之前读**：实测引擎初始化会关闭它不认识的 fd
   （包括 fd 5）。worker 在 `whost_engine_init` 前读 pid 管道，读不到回退
   `getpid()`。
3. **bwrap 0.11.1 没有 `--preserve-fds`**：ubuntu 这个构建的 `bwrap --help`
   无此选项（实测 `Unknown option`），但默认继承所有非 CLOEXEC fd（实测
   3~9 号 fd 原样进入沙箱），因此子进程 exec 前清 3/4/5 的 CLOEXEC 即可。
4. **父子双保险防孤儿**：exec 前给 bwrap/worker 设 `PR_SET_PDEATHSIG(SIGKILL)`；
   worker 自己再设 `PR_SET_PDEATHSIG(SIGTERM)`。监督进程被 `kill -9` 后，
   `--sandbox` 与 `--no-sandbox` 都不会留下占着监听 fd 的引擎孤儿（实测）。
5. 重启退避：200ms 起、逐次翻倍（上限 5s）；60s 窗口内第 5 次崩溃后进入
   degraded，每 30s 重试；degraded 期间监督进程 accept 并回
   `{"ok":false,"error":"engine-unavailable"}`。子进程退出码 0 视为正常关机。
6. 就绪语义：worker 初始化引擎并写入 ready 后，父进程才打印宿主 ready 行；
   S07 的「Init done 只出现一次」仍然成立（预检只跑 `--help`，不初始化引擎）。

## 3. 沙箱参数

```
bwrap --unshare-net --unshare-pid --die-with-parent --new-session
      --proc /proc --dev /dev --tmpfs /tmp
      --bind <HOME> <HOME>                     # 及 WETYPE_HOME/XDG_DATA_HOME
      --ro-bind /usr /usr --ro-bind /lib /lib --ro-bind /lib64 /lib64
      --ro-bind <WeType.app> <WeType.app>
      --ro-bind <llvm16 运行时公共父目录> <同路径>
      --ro-bind <wetype 所在目录> <同路径>
      --ro-bind <cwd> <同路径>
      --seccomp <fd>
      --chdir <cwd>
      -- <自身路径> host-worker --listen-fd 3 --status-fd 4 --pid-fd 5 ...
```

- **`--tmpfs /tmp` 必须排在所有 `/tmp` 下的 bind 之前**：bwrap 按参数顺序
  应用挂载；验收里 `HOME=/tmp/wetype-s10.xxx/home`，顺序反了会把 HOME 整个
  盖掉（socket/引擎目录都写不进去）。已写进 `docs/10-sandbox.md`。
- **运行时目录**：镜像 RUNPATH 是 `<llvm16>/usr/lib/x86_64-linux-gnu`，但该目录
  里的 `libc++.so.1` 等是指向 `../llvm-16/lib/...` 的符号链接。只挂 RUNPATH
  目录会让 `libunwind.so.1` 找不到（动态链接器退出 127）。实现用
  `dl_iterate_phdr` 取实际加载路径 + `realpath` 解符号链接，挂载两者的公共
  父目录（本机为 `<llvm16>/usr/lib`）。
- **seccomp**：cBPF（`struct sock_filter`，`memfd_create` 传入）
  - `ld arch; jeq AUDIT_ARCH_X86_64`
  - `jeq SYS_socket`，否则 ALLOW
  - `ld args[0]`，等于 `AF_INET(2)` 或 `AF_INET6(10)` 时
    `SECCOMP_RET_ERRNO | EPERM`，否则 ALLOW
  - 通过 `bwrap --seccomp <fd>` 安装；AF_UNIX 不受影响。
  这样 `inet_probe_errno` 在沙箱内真实为 1(EPERM)，并且从内核层面真正阻止
  INET socket 创建（netns 本身只隔离接口，不阻止 `socket(AF_INET)`——实测）。
- **降级**：bwrap 不存在或预检失败（预检在同一套挂载/命名空间/过滤器参数下
  执行 `wetype --help`）→ stderr WARN，按 `--no-sandbox` 语义启动，
  `health.sandbox=false`，不伪造成功。

## 4. `health` 字段来源（全部真实观测）

| 字段 | 来源 |
|------|------|
| `pid` | 监督进程扫 `/proc` 得到的宿主命名空间 pid（fd 5 交给 worker）；找不到才回退 `getpid()` |
| `uptime_ms` | worker 启动时 `clock_gettime(CLOCK_MONOTONIC)`，请求时作差 |
| `restarts` | 监督进程累计重启数，`--restarts N` 启动参数传入 |
| `sandbox` | worker `readlink("/proc/self/ns/net")` ≠ 监督进程 `--host-netns` |
| `netns` | 同上 `readlink` 的原始字符串 |
| `inet_probe_errno` | 首次 `health` 时真实执行 `socket(AF_INET, SOCK_STREAM, 0)` 的 errno（成功为 0；沙箱内 1） |

`health` 由 worker 在正常事件循环里应答；degraded 时由监督进程回
`{"ok":false,"error":"engine-unavailable"}`。

## 5. 改动文件

| 文件 | 职责 |
|------|------|
| `src/host/sandbox.h` / `sandbox.c` | bwrap 参数与挂载、seccomp BPF、预检、fork/exec、PDEATHSIG |
| `src/host/supervisor.c` | 监听 socket、就绪/pid 管道、重启与退避、degraded 应答、宿主 pid 发现、默认 socket 路径 |
| `src/host/server.c` | 拆出 `whost_worker_run`（原 `whost_run` 去掉建 socket）；新增 `health` op；健康状态与懒探测 |
| `src/host/host.h` | `whost_worker_options`、`whost_worker_run`、`whost_supervise`、默认 socket 路径 |
| `cli/main.c` | `host` 改为监督入口；新增 `host-worker`、`health` 子命令与选项 |
| `src/client/client.c` / `.h` | `wclient_health`（`--json` 原样输出 / 可读输出） |
| `Makefile` | 加入 `sandbox.c`、`supervisor.c` |
| `docs/10-sandbox.md` | 架构、挂载顺序、seccomp、health 字段、限制 |

未改：`tests/accept/**`、`scripts/check.sh`、`tests/accept/ACTIVE`、
`docs/stages/S10.md`（S10.md 与 S10.sh 由 lead 维护/修改）。

## 6. 验收输出

`bash tests/accept/S10.sh`：
```
ok   构建成功
ok   沙箱宿主就绪
ok   health：sandbox=true netns=net:[4026533333] inet_errno=1
ok   沙箱内正常输入并上屏「你好」
ok   health.pid=832833
ok   引擎子进程被杀后自动重启（restarts>=1，pid 变化）
ok   自愈后仍能输入并出「你好」
ok   --no-sandbox 时 health.sandbox=false
ok   监督进程无网络系统调用
S10 PASS
```

`make check`：`S01`–`S09` 全部 PASS，`check.sh: OK`。

## 7. 实现中发现的环境/规格问题（已与 lead 确认）

1. **`--unshare-net` 不会让 `socket(AF_INET)` 失败**：新建 netns 里仍可创建
   INET 套接字（只是没有接口）。仅靠 netns 不足以满足规格里「沙箱内 errno 非 0」
   和「发不出包」的意图，因此按确认改为加 seccomp（见上）。
2. **原验收脚本第 6 步 `strace -f` 会跟到引擎子进程**：而 `health` 按规格必须
   真实调用 `socket(AF_INET)`，在 `-f` 下必然命中 `socket(AF_INET` 的 grep。
   已由 lead 改为只跟踪监督进程（不加 `-f`），规格第 6 条同步措辞为
   「监督进程本身」。实现侧把探测延迟到首次 `health`，从而 S07/S08 的
   `strace -f` 断言不受影响。
3. **bwrap 0.11.1 没有 `--preserve-fds`**：已改为依赖该版本默认继承非 CLOEXEC fd。
4. **PID 命名空间使 `getpid()` 不是宿主 pid**：新增 `/proc` 发现 + fd 5 转交，
   保证 `health.pid` 可被外部 kill（验收自愈步骤依赖这一点）。

## 8. 已知限制

- `/proc` 不可读或 worker argv 被改写时，宿主 pid 发现会回退到命名空间内部 pid。
- degraded 只逐行回 `engine-unavailable` 后断开，不做完整协议会话。
- 沙箱未挂 `/etc`；当前引擎初始化不需要（实测），以后有依赖再补。
- worker 启动需等父进程把宿主 pid 写进 fd 5（通常几十毫秒，超时 2s 回退），
  这是 engine init 会关闭未知 fd 的直接结果。
