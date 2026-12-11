# 10 隔离、自愈与断网沙箱（`wetype host` 监督进程 + 引擎子进程）

S10 把常驻宿主拆成「监督进程 + 引擎子进程」：监督进程只持有 socket、
维护重启策略和 degraded 应答；引擎在 `wetype host-worker` 子进程里初始化，
默认跑在 bubblewrap 沙箱中，沙箱同时加载 cBPF seccomp 过滤器拒绝
`AF_INET`/`AF_INET6` 套接字。

## 1. 进程结构

```
wetype host（监督进程）
  │  创建并持有 AF_UNIX 监听 socket
  │  记录启动时刻、restarts、netns
  └── bwrap ...（沙箱壳，--unshare-net --unshare-pid）
        └── wetype host-worker --listen-fd 3 --status-fd 4 --pid-fd 5 ...
              │  prepared_open + wsession_api_resolve
              │  whost_engine_init（整个子进程只初始化一次）
              └── accept() / ndjson 协议
```

选择「子进程直接持有监听 fd 并 accept」的原因：监督进程完全不接触引擎映像，
崩溃隔离干净；重启只需要重新 fork/exec，不需要把连接、会话状态搬来搬去。
监听 socket 由监督进程创建后通过 `exec` 继承给子进程（fd 3），父进程自己
保留同一监听 fd 的副本，用于 degraded 状态下由监督进程亲自应答。

### fd 约定

| fd | 方向 | 用途 |
|----|------|------|
| 3 | 父 → 子 | 已 bind/listen 的 AF_UNIX 监听 fd |
| 4 | 子 → 父 | 就绪管道。子进程初始化完引擎后写一行 `ready <engine-version>`，随后关闭 |
| 5 | 父 → 子 | 宿主命名空间 pid 管道。父进程从 `/proc` 找到 worker 的宿主 pid 后写一行十进制 pid |

子进程在 `exec` 前把 3/4/5 的 `FD_CLOEXEC` 清掉；本机 bubblewrap 0.11.1
没有 `--preserve-fds` 选项，默认继承非 CLOEXEC 的 fd（实测 3~9 都会原样传进
沙箱）。引擎初始化会关闭它不认识的 fd，因此 **宿主 pid 必须在
`whost_engine_init` 之前读取**（实测 engine init 会关掉 fd 5）。

### 为什么 pid 要由父进程转交

引擎在 `--unshare-pid` 里，`getpid()` 得到的是 PID 命名空间内部 pid（通常
是 2），外部 `kill` 打不到。监督进程扫描 `/proc`：按 `host-worker` 的
argv[1] 匹配候选进程，再沿 `PPid` 链确认它是本次 bwrap 子进程的后代，
把宿主命名空间 pid 经 fd 5 交给子进程。`health.pid` 报的就是这个外部可
杀的真实 pid。找不到时回退 `getpid()`（此时 `pid` 是命名空间内部 pid）。

## 2. 重启策略

- 子进程退出码 0 = 正常关机（`shutdown` 协议、SIGTERM 转发后），监督进程
  同步退出 0 并 unlink socket；
- 任何信号/非 0 退出 = 崩溃。监督进程每 20ms `waitpid(WNOHANG)` 一次，
  发现后按 200ms 起步、逐次翻倍（上限 5s）的退避重启；
- **60 秒窗口内最多 5 次**崩溃：达到后进入 `degraded`，监督进程自己
  accept 连接并逐行回复 `{"ok":false,"error":"engine-unavailable"}`，
  每 30 秒再试一次启动；启动成功后回到正常模式；
- 崩溃计数只在「子进程曾经就绪且运行超过 10 秒」时重置退避，避免快速
  崩溃循环一直占用 CPU；
- 被 `kill -9` 的 worker 的 bwrap 退出码是 137，监督进程据此走重启路径。

## 3. 沙箱参数

```
bwrap --unshare-net --unshare-pid --die-with-parent --new-session
      --proc /proc --dev /dev --tmpfs /tmp
      --bind <HOME> <HOME>                     # 可写：用户词库/store
      [--bind <WETYPE_HOME> ...]
      [--bind <XDG_DATA_HOME> ...]
      --ro-bind /usr /usr --ro-bind /lib /lib --ro-bind /lib64 /lib64
      --ro-bind <WeType.app> <WeType.app>
      --ro-bind <libc++ 运行时目录公共父目录> ... # 见下
      --ro-bind <wetype 所在目录> ...
      --ro-bind <cwd> ...                      # --chdir 的目标
      --seccomp <fd>
      --chdir <cwd>
      -- <自身路径> host-worker --listen-fd 3 --status-fd 4 --pid-fd 5 ...
```

要点：

1. **`--tmpfs /tmp` 必须排在所有挂载在 `/tmp` 下的 bind 之前**。
   bwrap 按命令行顺序应用挂载；若先 `--bind /tmp/wetype-xxx/home ...`
   再 `--tmpfs /tmp`，整个 HOME 会被 tmpfs 盖掉（验收常用
   `HOME=/tmp/wetype-s10.xxx/home`，socket 和引擎目录都写不进去）。
2. **libc++16 运行时目录**：镜像的 RUNPATH 是
   `<llvm16>/usr/lib/x86_64-linux-gnu`，而该目录里的 `libc++.so.1` 等
   是指向 `../llvm-16/lib/...` 的符号链接。只挂 RUNPATH 目录会让
   `libunwind.so.1` 找不到（动态链接器报错退出 127）。实现用
   `dl_iterate_phdr` 拿到实际加载的库路径，再 `realpath` 解析符号链接，
   挂载两者的公共父目录（例如 `<llvm16>/usr/lib`）。
3. `--bind <HOME>` 等可写目录用于引擎状态、用户词库、store；app、
   wetype 自身、运行时、cwd 都是只读绑定。
4. 不挂 `/etc`、`/bin`、`/sbin`：引擎只需要 `/usr`、`/lib`、`/lib64`
   里的系统库和自身数据目录（本机实测可正常初始化并出「你好」）。

### seccomp

沙箱内必须加载 cBPF 过滤器：只拦截 `socket(AF_INET, ...)` 与
`socket(AF_INET6, ...)`，返回 `EPERM`；其它 domain（尤其 `AF_UNIX`）
放行。原因：`--unshare-net` 只是换网络命名空间，新建 netns 里仍能创建
AF_INET 套接字（只是没有可用接口），仅靠 netns 不能证明「发不出包」。
过滤器通过 `bwrap --seccomp <fd>` 传入（本机 bwrap 0.11.1 支持），
由监督进程用 `memfd_create` 写入编译好的 `struct sock_filter` 数组。

### 降级

`bwrap` 不存在、预检（同一套挂载 + `--unshare-net` + seccomp 加载，
执行 `wetype --help`）失败时：stderr 打 WARN，按 `--no-sandbox` 语义继续，
子进程不加 `--sandbox-launched`，`health.sandbox=false`。不伪装成功。

## 4. `health` 协议与 CLI

```json
{"op":"health"}
{"ok":true,"pid":1234,"uptime_ms":5231,"restarts":0,
 "sandbox":true,"netns":"net:[4026532XXX]","inet_probe_errno":1}
```

每个字段的来源：

| 字段 | 来源 |
|------|------|
| `pid` | 父进程扫 `/proc` 得到的宿主命名空间 pid（fd 5 转入），否则 `getpid()` |
| `uptime_ms` | 子进程启动时记一次 `CLOCK_MONOTONIC`，请求时作差 |
| `restarts` | 父进程在每次重启时递增，启动子进程时经 `--restarts N` 传入 |
| `sandbox` | 子进程 `readlink /proc/self/ns/net` 与父进程传入的 `--host-netns` 不同 |
| `netns` | 子进程 `readlink /proc/self/ns/net` 的原始字符串 |
| `inet_probe_errno` | **首次 health 请求**时真实执行一次 `socket(AF_INET, SOCK_STREAM, 0)`，失败取 errno，成功为 0（沙箱内为 1/EPERM） |

探测延迟到首次 health，是为了不改变 S07–S09 的启动/网络断言路径
（那些阶段不调 health，就不会产生 AF_INET 系统调用）。

CLI：

```
wetype host --app <WeType.app> [--socket <path>] [--sandbox|--no-sandbox] [--json]
wetype health --socket <path> [--json]
```

`health --json` 原样打印响应行；不带 `--json` 打印一行可读的 `key=value`。
连接失败或 `ok:false` 返回退出码 9。

## 5. 已知限制

- 宿主 pid 发现依赖 `/proc` 可读且 worker 的 argv[1] 是 `host-worker`
  （内部调用约定）；极端 /proc 受限环境会回退成命名空间内部 pid。
- degraded 状态只逐行回 `engine-unavailable` 后关闭连接，不做完整协议会话。
- 沙箱只读挂载最小集合，未挂 `/etc`；若未来引擎需要 NSS/证书等再补。
- `fnctl(5, ...)` 管道读必须在 engine init 之前完成（见上文），这是引擎
  会关闭未知 fd 的既成事实，不是刻意规避观测。
