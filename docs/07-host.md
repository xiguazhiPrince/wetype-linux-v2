# 07 常驻宿主与本地 IPC（`wetype host`）

S07 把一次性 CLI 变成常驻进程：引擎只初始化一次，通过 Unix socket 的 ndjson
协议收按键、回候选、回上屏结果。它是 S08（fcitx5 前端）的前置条件。

## 1. 命令

```
wetype host --app <WeType.app> [--socket <path>] [--json] [--verbose]
```

- `--socket`：Unix socket 路径。缺省 `$XDG_RUNTIME_DIR/wetype-linux/host.sock`；
  没有 `XDG_RUNTIME_DIR` 时回退 `$HOME/.local/share/wetype-linux/run/host.sock`。
- `--json`：保留位（ready 行始终是 JSON）。
- `--verbose`：把 `wlog` 诊断打开。

启动顺序：

1. `prepared_open`：映射并绑定官方 Mach-O（libc++16 运行时）。
2. `wtype_install_global_user_id`：把合法 UserID 写进引擎全局槽。
3. `wengine_install_session_hook` / `wengine_install_fatal_hook`。
4. `wengine_initialize`：**整个进程只调一次**。
5. `wengine_apply_patches`、`wtype_patch_log_appender`。
6. `wengine_start_io_loops`：Main/SessionMgr 两个 asio `run()` 线程。
7. `wtype_load_dicts`：按 `index.json` 装全部非 cell 词典 + 合成词典。
8. `wxime_group_sync_info_changed({unknown=1,...})`：与会话 `+0xf8` 对齐。
9. 创建监听 socket，向 stdout 打一行
   `{"ready":true,"socket":"...","engine":"<version>"}` 并 flush。
10. `poll()` 事件循环，串行处理请求。

用户词库/模型是异步加载的，官方 App 会等 `User hot word loaded`。宿主的 loguru
appender 已被替换，读不到该文本，因此用 200ms 的固定宽限再开始接请求；这是
S07 的已知折衷。

## 2. ndjson 协议

一行一个 JSON 请求，一行一个 JSON 响应，同一连接内严格顺序。

| op | 请求字段 | 响应 |
|----|----------|------|
| `ping` | — | `{"ok":true,"op":"ping","engine":"...","sessions":N}` |
| `open` | — | `{"ok":true,"op":"open","session":N}` |
| `key` | `session`,`key`（单字节可打印 ASCII） | `preedit` + `candidates[]` |
| `select` | `session`,`index`（1 基）或 `text` | `committed` |
| `reset` | `session` | 清空组合 |
| `set_option` | `session`,`key`（int）`,`value`（bool） | 透传 `wxime_session_set_bool_option` |
| `close` | `session` | 销毁会话 |
| `shutdown` | — | 响应后退出 0 |

错误响应：`{"ok":false,"op":"<op>","error":"bad json|unknown op|bad session|..."}`，
连接保持，宿主不退出。

## 3. 会话与候选

- 会话 id 从 1 递增，映射到引擎句柄（`whost_session`），最多 32 个。
- 每个会话由创建它的连接拥有；连接断开时关闭该连接的全部会话，宿主存活。
- `key`：宿主维护 `preedit` 字符串，调用
  `wxime_process_input(session, &ch, 1, nullptr, 0)`（逐键、result=NULL、flags=0）。
- 候选在 `key` 处理期间由监听器收集：`CandidateUpdatedEvent`（type 0）的
  `payload[0]` 是 iterator（`payload+0x10` 是 cloud iterator），逐条
  `wxime_candidate_next(iterator, record)` 读 512 字节记录，读完删 iterator。
- `select`：用候选的 text 与 id 调 12 参数的 `wxime_select_candidate`；上屏文本
  来自 type 2 事件（payload 是 text + length），随后清空 preedit/候选。
- 所有引擎调用都在事件循环线程里串行执行；会话 id 与事件用全局 `active` 指针
  对齐（一次只处理一个请求）。

## 4. 退出

- `shutdown`、SIGTERM、SIGINT 都置退出标志；事件循环退出后关闭客户端、销毁会话、
  unlink socket，`_exit(0)`（不走 atexit：引擎 worker 线程与 loguru 的析构会卡住）。
- 退出码沿用全局约定（0/2/3/4/5/6/7/8/9/10）。

## 5. 工程原则：不感知、不规避外部观测

宿主**不得**为了让某个测试/观测通过而改变真实行为：

- 不检测自己是否被 `strace`/调试器跟踪，也不因此切换实现；
- 不隐藏、过滤或改写引擎日志；loguru 的输出原样透传到 stderr；
- 只创建自己需要的 `AF_UNIX` 监听 socket，不做任何“把系统调用藏起来”的处理；
- 可观测行为就是真实行为：外部工具看到的就是引擎实际做的事情。

由此带来的直接结果：`strace -e trace=network` 会如实记录宿主自己的
`socket(AF_UNIX, ...)`、`bind`、`accept` 等调用；验收脚本对“网络调用”的断言必须
只针对 `AF_INET`/`AF_INET6`/`connect(`，不能把本地监听算进去。

## 6. 诊断环境变量

| 变量 | 作用 |
|---|---|
| `WETYPE_INPUT_LEGACY` | 回退旧的整串输入分支（仅对比） |
| `WETYPE_CORE_CTORS=0` | 不跑核心静态构造器（仅对比） |
| `WETYPE_IO_LOOPS` | 选择驱动哪些 io_context（main/session/both/all） |
| `WETYPE_MSG_PROBE` | 打印两处消息点探针 |

默认行为不依赖任何环境变量。

## 7. 已知限制

- 用户词库加载用固定 200ms 宽限，未真正等待 `User hot word loaded`。
- 云候选/联网未接（网络符号仍拒绝）。
- 特殊候选（日历/待选/pending input）未验证。
