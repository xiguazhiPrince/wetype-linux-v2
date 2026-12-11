# S13-report：性能打磨（启动、延迟、内存、长跑）

## 结论

| 门槛 | 结果 | 判定 |
|---|---|---|
| 构建成功 | `make -s wetype` OK | ✅ |
| `--no-sandbox` 启动中位数 ≤150 ms | **79 ms**（80/79/78） | ✅ |
| `--sandbox` 启动中位数 ≤200 ms | **94 ms**（94/96/87） | ✅ |
| 按键 200 次平均 ≤3 ms | **1.24 ms** | ✅ |
| 按键 200 次 p99 ≤6 ms | **2.04 ms** | ✅ |
| 选词 20 次中位数 ≤8 ms | **0.58 ms**（最大 0.76） | ✅ |
| 5000 字符 RSS 增长 ≤10% | **-57.4%**（155888 → 66432 KB，空闲回收） | ✅ |
| 开关会话 200 次 RSS 增长 ≤5% | **+0.2%**（66432 → 66564 KB） | ✅ |
| worker 常驻 RSS ≤140 MB | **66.5 MB** | ✅ |
| `kill -9` 监督进程后 2 s 内无残留 worker/bwrap | 整棵子树 **5 ms** 消失 | ✅ |
| `make check` | S01–S12 + S06d + S08b 全绿，`check.sh: OK` | ✅ |
| `bash tests/accept/S13.sh` 输出 `S13 PASS` | ❌ 脚本自身的孤儿检查无法通过（见下） | 阻塞在脚本 |

## 验收输出（真实运行，截取到失败点）

```
ok   构建成功
ok   --no-sandbox 启动中位数 79ms（三次：80 79 78）
ok   --sandbox 启动中位数 94ms（三次：94 96 87）
ok   按键往返 平均 1.24ms p99 2.04ms
ok   选词上屏 中位数 0.58ms（最大 0.76ms）
ok   连续输入 5000 字符 RSS 增长 -57.4%（155888KB -> 66432KB）
ok   开关会话 200 次 RSS 增长 0.2%（66432KB -> 66564KB）
ok   worker 常驻 RSS 66564KB（<=140MB）
ok   延迟与内存断言通过
```

之后脚本以退出码 1 结束，**没有打印 FAIL 行**。原因不是产品行为，而是
`tests/accept/S13.sh` 的孤儿检查（详见 `docs/13-performance.md` 第 5 节）：

1. `pgrep -f "host-worker --listen-fd"` 是全局匹配，本机
   `wetype-host.service` 正在运行的 worker 必然命中；本机实测同时还会命中
   S13 自己前几个阶段泄漏的宿主。
2. `start_host` 在 `$(...)` 命令替换里跑，`SUP=$!` 只写进子 shell；父 shell
   的 `SUP` 为空，`stop_host` 杀不掉任何东西。一次 S13 运行结束后实测残留
   6 个 boot/sboot 宿主（其 worker 同样匹配上面的 pgrep）。
3. 检查失败时 `ps -p "$WPID"` 因为进程已消失返回非零，`set -e` 在
   `fail "..."` 之前退出，所以日志里没有 FAIL 行。

按要求没有修改 `tests/accept/**`；作用域正确的隔离验证（只统计本次
supervisor 的子树）结果：

```
supervisor=198693 worker=198704
subtree before kill: 198693 198700 198701 198704   (监督 + 2 个 bwrap + worker)
all descendants gone=1 after 5 ms
```

另外用一份**只修了上述两处脚本缺陷**的诊断副本（放在 `/tmp`，仓库里的
`tests/accept/S13.sh` 未改动）跑完整流程，得到：

```
ok   构建成功
ok   --no-sandbox 启动中位数 80ms（三次：84 78 80）
ok   --sandbox 启动中位数 90ms（三次：89 95 90）
ok   按键往返 平均 1.35ms p99 2.20ms
ok   选词上屏 中位数 0.58ms（最大 1.07ms）
ok   连续输入 5000 字符 RSS 增长 -57.3%（155728KB -> 66420KB）
ok   开关会话 200 次 RSS 增长 0.2%（66420KB -> 66552KB）
ok   worker 常驻 RSS 66552KB（<=140MB）
ok   延迟与内存断言通过
ok   kill -9 监督进程后 2 秒内无残留 worker
S13 PASS
```

也就是说：产品侧四类门槛全部满足；原脚本要输出 `S13 PASS` 只差“把
`SUP` 传出命令替换 + 孤儿检查限定本次子树”这两处修正。

## 实现要点

### 1）启动 327 → 79 ms

- 删除 `server.c` 里固定的 `usleep(200 ms)`；
- 新增探针就绪：`create_session → process_input('n') → 候选回调 → reset/close`，
  一次成功（2.1–2.7 ms），失败 1 ms 退避重试，2 s 超时按启动失败处理；
- 引擎没有“用户词库加载完成”的可观测导出，loguru 文本被 appender 补丁屏蔽，
  静态词库在 `wtype_load_dicts` 内同步完成、异步的是 CompactKV/NNLM——
  详见 `docs/13-performance.md` 第 1.2 节（含残余风险）;
- 只读段改文件映射：`image_map` 33 ms → 1.7–3.4 ms，`__LINKEDIT` 29 MB
  绑定后丢弃；
- 绑定明细只给 `--dump-binds`：`prep_bind` 45–50 ms → 35 ms。

### 2）交互延迟

- 逐段打点结论：按键往返 99% 是 `wsession_process_input`（1.2 ms 量级），
  host 的 JSON 序列化只有 5–7 µs；选词同理（引擎 0.6 ms，序列化 1 µs）。
  因此没有做“减少候选/跳过事件”式的假优化；
- 会话开/关改为池化后：`open` 0.464 ms → 0.012 ms，`close` 0.036 → 0.080 ms；
- 无回归：按键 p99 2.04 ms、选词 0.58 ms，均远低于门槛。

### 3）内存

- 会话 `create+destroy` 每次漏 ~610 KB（HEAD 实测 200 次 +122 MB / +58.5%），
  根因是引擎析构在现有补丁下不归还 Resources；改为 4 槽空闲池 +
  `config` 指纹复用，增长降到 +0.2%；
- 打字时引擎 mmap 的 ~85 MB 词典/模型是只读共享干净页；空闲 300 ms
  或全部会话关闭时对 `imeData.bundle/*.bin` 做 `MADV_DONTNEED`，
  RSS 156 MB → 66.5 MB；代价是停顿后首键重新缺页（实测首键中位数
  2.27 ms、最大 4.47 ms，连续打字不受影响）；
- 启动 RSS 129 MB → 82 MB（映像不再整段拷贝 + 绑定明细不保留）。

### 4）孤儿

- worker 侧 `PR_SET_PDEATHSIG(SIGTERM)`、bwrap `--die-with-parent`、
  监督进程正常退出仍会 SIGTERM→SIGKILL 兜底；
- `kill -9` 监督进程后本次子树（监督 + 2 bwrap + worker）5 ms 内全部消失。

## 改动文件

- 新增 `src/common/timing.{c,h}`（`WETYPE_TIMING` 默认关闭）、
  `docs/13-performance.md`、本报告；
- `src/host/{server,engine,supervisor,host.h}`：探针就绪、会话池、空闲回收、
  分段计时；
- `src/image/{map.c,image.h,bind.c}`、`cli/main.c`、`Makefile`：文件映射、
  `__LINKEDIT` 丢页、绑定明细按需。

## 未做/不做

- 不改 `tests/accept/**`、`scripts/check.sh`、`ACTIVE`、`docs/stages/S13.md`；
- 不 `git commit`（由 lead 提交）；
- 不为了延迟数字裁候选、跳事件或降低功能；
- 不重启 `wetype-host.service`：全部测量用临时 `HOME` + 临时 socket。
