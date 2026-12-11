# S13 性能：启动、交互延迟、内存与孤儿进程

本文记录 S13 的测量方法、每一处改动的依据与残余风险。所有数字都来自本机
真实运行（`docs/stages/S13.sh` 的手法：临时 `HOME` + 临时 socket，不碰
`wetype-host.service`），没有推算或伪造。

复现命令：

```sh
make wetype
bash tests/accept/S13.sh                # 验收（见文末“验收脚本问题”）
WETYPE_TIMING=1 ./build/wetype host --app "$APP" --socket /tmp/t.sock --no-sandbox
#   → stderr 里出现 TIMING scope=... step=... us=... 的分段耗时
```

| 指标 | S13 前（HEAD） | S13 后 | 门槛 |
|---|---|---|---|
| 启动到 ready，`--no-sandbox` 中位数 | 286–352 ms | **79 ms**（三次 80/79/78） | ≤150 ms |
| 启动到 ready，`--sandbox` 中位数 | 392 ms | **94 ms**（三次 94/96/87） | ≤200 ms |
| 按键 200 次平均 / p99 | 1.27 / 2.27 ms | **1.24 / 2.04 ms** | ≤3 / ≤6 ms |
| 选词上屏 20 次中位数 | 0.60 ms | **0.58 ms** | ≤8 ms |
| worker 常驻 RSS | 209 MB（打字后）/ 331 MB（200 次开关后） | **66.5 MB**（空闲）/ 156 MB（打字中峰值） | ≤140 MB |
| 连续输入 5000 字符 RSS 增长 | +0.6% | **0%（净减少 57%：空闲回收）** | ≤10% |
| 开关会话 200 次 RSS 增长 | **+58.5%（+122 MB）** | **+0.2%（+132 KB）** | ≤5% |
| `kill -9` 监督进程后 worker/bwrap 消失 | 依赖 bwrap，未单独验证 | **5 ms 内整棵子树消失** | ≤2 s |

> 规格里的“按键平均 2.0 ms、长句最高 9 ms、选词 13.5 ms”在本仓库当前 HEAD
> 上已不能复现：用 HEAD 二进制在同样的临时 HOME 下测得按键 1.27/2.27 ms、
> 选词 0.60 ms。那组数字应来自更早的构建或不同输入（长句候选图更大）。
> S13 的门槛按验收脚本的实际输入（26 字母轮转 200 键、`jintiantianqihenhao`
> 选第 1 项）本来就已达标；真正不达标的是启动、内存和孤儿。
> 我们仍然做了逐段打点，结论见“2. 交互延迟”。

## 1. 启动：200 ms 盲等换成探针就绪

### 1.1 先量清楚 327 ms 花在哪

用 `WETYPE_TIMING=1` 在 `supervisor` / `worker` 两侧打点（默认关闭，见
`src/common/timing.c`），HEAD 的 `--no-sandbox` 启动拆解：

| 阶段 | 耗时 |
|---|---|
| supervisor 建 socket / spawn | <0.3 ms |
| worker：Mach-O 映像准备（`image_prepare`） | **93–100 ms** |
| 　└ `image_map`（70 MB `pread` 进匿名页） | 25–34 ms |
| 　└ `prep_undefined`（读 symtab/strtab + 去重） | 13–16 ms |
| 　└ `prep_bind`（24 774 个 bind + 197 363 个 rebase 校验） | 45–50 ms |
| 　└ 其余（parse/resolver/trap/rebase） | 3–5 ms |
| `wsession_api_resolve`（12 个导出符号走 export trie） | 11–12 ms |
| 引擎初始化（store/initialize/词典/版本） | 9–10 ms |
| **`usleep(200 * 1000)` 盲等** | **200 ms** |
| 监督进程扫描 `/proc` 找 worker 宿主 pid | 3–9 ms |

所以“引擎初始化 117 ms”里有一大半其实是映像准备；200 ms 盲等是最大单项，
扫描 `/proc` 也不是零成本。

### 1.2 为什么不能简单删掉 sleep：先找“就绪”信号

引擎没有公开“用户词库加载完成”的状态：

- 导出表（export trie）里只有 `wxime_get_user_hot_word` / `import` / `set` /
  `reset_user_dict` / `add_fetch_user_hot_word_detection` 这些增删查，
  没有 `is_ready` / `get_state`；
- 官方 App 等的 loguru 日志 `User hot word loaded, key size:` 是
  `user_dict_v2 / recoverable_leveldb` 打给 App 日志管线的文本；宿主早就把
  `Manager::Impl+0x70` 的 appender 换成 no-op（`wtype_patch_log_appender`），
  拿不到文本；
- 用户词库的**静态索引**本来就是在 `wtype_load_dicts()` 里同步加载完的
  （日志 `Load user dict static index[...]` 在 `engine_init` 内完成）；
  异步的是 `CompactKVLargeDict` / NNLM 模型，它们跑在引擎自己的 io 线程里，
  不阻塞 `create_session` / `process_input`。

因此按规格给的退路做**自适应探测**：以“引擎能完整走通一次真实按键请求”
为就绪判据，而不是等某个内部标志。

`src/host/engine.c:whost_engine_wait_ready()`：

1. 建探针会话（`wxime_create_session`）；
2. 喂一个按键 `n`（`wxime_process_input`，真实用户第一次按键走的就是这条）；
3. 校验同步回调里确实收到了预编辑串（引擎事件回调/候选迭代器都跑过了）；
4. 关掉探针会话（复位后进空闲池，见第 3 节）；
5. 成功即 ready；失败按 1 ms 退避重试，2 s 后仍失败就按启动失败退出，
   交给监督进程重启，绝不带着半初始化的引擎对外服务。

实测探针一次成功（`attempts=1 candidates=32`），耗时 2.1–2.7 ms。原来的
200 ms 盲等整个删掉。

**残余风险**（如实记录）：

- 探针只证明“会话/按键/候选回调可用”。如果将来引擎版本把用户词库改成
  “会话创建后才异步载入”，探针无法区分“已载入”与“稍后才载入”；
  届时正确做法是找到该版本的可观测状态，而不是加回盲等。
- 探针按键会触发一部分懒加载（实测首键让 RSS +6.8 MB、首个 NNLM 模型
  开始加载）。这本来就会发生在用户第一键上，放到 ready 之前反而让
  “第一个真实按键”更稳。
- 2 s 超时会延长真正坏掉的引擎的失败时间；监督进程的退避重启策略不变。

### 1.3 顺带修掉第二处浪费：映像不再整段拷贝

`image_map` 原来把每个段的文件内容 `pread` 到匿名页：
`__TEXT 38 MB + __DATA 2.8 MB + __LINKEDIT 30 MB ≈ 70 MB`，每次启动都
拷贝一遍（25–34 ms，且全部计入 RSS）。

改为能对齐就 `mmap(MAP_PRIVATE | MAP_FIXED)` 文件映射（`src/image/map.c`）：

- **只读段**（`__TEXT`、`__LINKEDIT`）走文件映射，按需缺页；
- **可写段**（`__DATA_CONST`、`__DATA`，共 2.8 MB）仍 `pread` 到匿名页：
  它们马上要被 rebase/bind 写，文件映射会为每页付一次 COW 缺页；
- `filesize` 不是整页时，把尾部文件填充字节显式清零，保持 Mach-O 语义
  （`__LINKEDIT` 末尾就是这种情况）；
- 对齐不满足或 `mmap` 失败时自动退回原来的 `pread`，行为不变。

`__LINKEDIT` 只在 `image_bind_all` 里经 **fd** 读取 fixup 指令流，内存里的
映射没有任何读者，所以绑定完成后 `madvise(MADV_DONTNEED)`
（`image_advise_dontneed`）把它的页从 RSS 里丢掉——文件映射丢页后真有人读
会重新缺页读入，匿名映射则不丢，函数内部按 `file_backed_mask` 判断。

结果：`image_map` 33 ms → **1.7–3.4 ms**；`__LINKEDIT` 常驻 29 MB → **0**。

### 1.4 绑定明细不再无条件下沉

`image_bind_all` 原来给 24 774 个槽位每个 `strdup` 符号名并保存明细
（约 2–3 MB + 8–10 ms），但只有 `wetype bind --dump-binds` 用得到。
新增 `keep_records` 参数：只有 `--dump-binds` 打开；宿主/`type` 路径关闭。
`prep_bind` 45–50 ms → **35 ms**。

启动最终拆解（`--no-sandbox`，WETYPE_TIMING，热缓存）：

```
socket_setup   0.04 ms
spawn          0.15 ms
image_prepare 51–58 ms   (undefined 16 + bind 35 + map 2 + 其余 3)
api_resolve    8–9 ms
engine_init    7–9 ms
ready_probe    2.2 ms
start_total   72–78 ms
```

验收脚本按 5 ms 轮询 + 进程启动开销量到 **79 ms**（`--sandbox` 94 ms）。

## 2. 交互延迟：打点结论是“引擎调用占绝对大头，序列化可以忽略”

`WETYPE_TIMING=1` 下 worker 会为每类请求记录“引擎调用 / 序列化”两段，
退出时打印分位数（`src/host/server.c` 的 `timing_report`）。典型结果
（同一进程，200 键 + 20 次选词）：

```
op_key    engine avg 1217us  p50 1100us  p99 2460us  max 4577us
op_key    serialize avg   5us p50    5us  p99    7us
op_select engine avg  560us  p50  560us
op_select serialize avg  1us
```

- 按键往返的 99% 是 `wsession_process_input`（引擎内部的音节图、词典查找、
  候选生成），我们这层的 JSON 序列化只有 5–7 µs；
- 选词同理，`wsession_select` 占 550–700 µs，响应序列化 1 µs；
- 所以**没有**通过裁剪候选数量或跳过事件去“优化”延迟——那是把测量值
  做小、把功能做没；S13 的延迟门槛在当前 HEAD 上本来就已满足。

真正改掉的、与延迟相关的浪费是会话生命周期：

| | HEAD | S13 后 |
|---|---|---|
| `open` 中位数 / p99 | 0.464 / 1.066 ms | **0.012 / 0.046 ms** |
| `close` 中位数 / p99 | 0.036 / 0.291 ms | 0.080 / 0.221 ms（多了复位） |

IBus/fcitx5 每切一次焦点就会 `open`/`close` 一个会话；HEAD 每次都要真的
`create_session`（~0.46 ms）并（在关闭时）泄漏资源。现在关闭 = 复位 + 入池，
打开 = 从池里取，开消息从 0.46 ms 降到 0.012 ms。

打点本身默认关闭：`wtiming_enabled()` 读 `WETYPE_TIMING`，关闭时每个计时点
只多一次 `clock_gettime`（纳秒级），不产生格式化和输出。

## 3. 内存：mmap 与堆各占多少，泄漏在哪

### 3.1 HEAD 的构成与两处真实泄漏

HEAD 在 `--no-sandbox`、临时 HOME 下：

- 启动 ready：RSS **129 MB** = 映像 70 MB（`pread` 到匿名页，全部 resident）
  + 引擎堆 **37 MB** + 词典 mmap ~7 MB + 其他 ~15 MB；
- 200 键后：209 MB（引擎开始 mmap `imeData.bundle/*.bin` 的 NNLM/词典，
  这些是**只读共享文件映射**，干净可回收）；
- 再 20 次选词：+15 MB（`nlrgpt2_nnlm.bin`）；
- 再 200 次 open/close：**+122 MB，线性增长 ≈ 610 KB/次**
  （`smaps_rollup` 里全是 `[heap]`，即引擎会话销毁不归还内存）。

泄漏根因：引擎的 `destroy_session` 在当前补丁/宿主环境下不释放会话
持有的 Resources（`src/engine/patch.c` 里三条“受控泄漏”补丁就是为此存在：
直接走官方析构会在引擎线程仍在使用时 UAF）。实测把第三条 shared_ptr
控制块补丁临时关掉后每次仍漏 ~380 KB，而且有崩溃风险，所以不改引擎析构，
改宿主的使用方式。

### 3.2 修法一：会话池（消灭 open/close 泄漏）

`src/host/engine.c` 新增 4 个槽位的空闲会话池：

- `close`：先 `wsession_reset`（引擎侧清空预编辑/候选），成功则连
  `config` 指纹一起入池；复位失败或池满才真的 `destroy`；
- `open`：按 `config` 指纹找同配置的空闲会话，命中直接复用；
  配置变了（模糊音/页大小）不会复用旧会话，照旧新建；
- 对外 session id 与引擎 handle 解耦（新增 `wire_id`），复用后 id 继续递增，
  协议语义不变；
- 池容量 4，满了淘汰最久的一项并销毁，内存有界。

结果：200 次开关会话 RSS 增长 **+122 MB（58.5%）→ +132 KB（0.2%）**。

残余风险：`close` 不再走引擎的 `destroy_session`，如果引擎在销毁时还有
“落盘/统计”类副作用，复用路径不会触发它们。实测用户词库在**选词上屏**
时就已写入（`user_dict/.../LOG` 有更新），正常输入不受影响；若将来发现
关会话时确有必须的持久化动作，应改为“关会话时 flush，池只复用对象”。

### 3.3 修法二：空闲时归还词典/模型页

打字过程中引擎会把 `imeData.bundle/*.bin` 映射成 `r--s`（只读共享）：
`lmcnmac 16 MB`、`bwcnmac 16 MB`、`bwcnmacv8 11 MB`、`ckvdmac 8 MB`、
`nlrgpt2_nnlm 15 MB`……合计 ~85 MB。这些页是干净的、可回收的。

`src/host/server.c` 在 worker 空闲时（默认 300 ms 无请求，或所有会话已关闭）
扫描 `/proc/self/maps`，只对 `imeData.bundle/*.bin` 且 `r--s/r--p` 的映射做
`MADV_DONTNEED`：

- 只读共享映射，丢页不会丢数据；下次按键从 page cache 缺页读回；
- 可写映射（用户词库 `tmp_mmap`）一律不碰；
- 实测 RSS **156 MB → 66.5 MB**（`TIMING step=idle_trim regions=25
  rss_before_kb=155848 rss_after_kb=66820`）；
- 代价：停顿超过 300 ms 后的前几个键会重新缺页。实测 8 轮“停 0.5 s 再打
  17 键”：首键中位数 **2.27 ms**、最大 4.47 ms；整串最大 8.82 ms（出现在
  模型页逐步回填时）。连续打字（验收的测量方式）不受影响，p99 2.04 ms。
  阈值可用 `WETYPE_IDLE_TRIM_MS` 调整（0 = 关闭）。

### 3.4 最终账

| 时点 | RSS | 构成 |
|---|---|---|
| 启动 ready | 82 MB | 堆 37 + 映像 resident 12–15 + 词典 mmap 7 + 其他 |
| 打字后峰值 | 156 MB | 上面 + 引擎模型映射 ~85（只读共享、干净） |
| 空闲 300 ms 后 | **66.5 MB** | 模型页归还，堆/映像/库保持不变 |

没有发现宿主侧的泄漏：`whost_session`/候选缓冲都是固定大小的结构体；
5000 字符连续输入 + 定期 reset 的 RSS 增长为 0%（同一进程内复用，
模型页常驻时也不会线性增长）。

## 4. 孤儿进程：靠内核 PDEATHSIG，不靠监督进程“来得及清理”

三层保障，任何一层单独都成立：

1. worker 在 `whost_worker_run` 一开始就
   `prctl(PR_SET_PDEATHSIG, SIGTERM)`：父进程（直接模式是监督进程，
   沙箱模式是 bwrap 的 PID 命名空间 init）一死，worker 立刻收到 SIGTERM，
   主循环最多 200 ms 的 poll 超时后退出；
2. bwrap 用 `--die-with-parent` 启动，监督进程 `SIGKILL` 后 bwrap 自己退出；
3. 监督进程正常退出路径仍会 `kill(SIGTERM)` → 50 ms 轮询 → `SIGKILL`
   （`terminate_child`）。

作用域测试（只统计本次 supervisor 的子树，避免把用户服务的 worker 算进来）：

```
supervisor=198693 worker=198704
subtree before kill: 198693 198700 198701 198704   (监督 + 2 个 bwrap + worker)
all descendants gone=1 after 5 ms
```

即 `kill -9` 后 **5 ms** 内监督进程、两个 bwrap、worker 全部消失，远小于 2 s。

## 5. 验收脚本问题（未修改，按约定上报）

`tests/accept/S13.sh` 的孤儿测试在本机无法通过，原因不在产品：

1. **全局 `pgrep` 会命中正在运行的用户服务**
   `pgrep -f "host-worker --listen-fd"` 不限定本次测试的进程树。本机
   `wetype-host.service` 的 worker 命令行就是
   `/home/x/.local/bin/wetype host-worker --listen-fd 3 ...`，必然命中，
   `LEFT` 永远是 1。
2. **`start_host` 在命令替换里执行，`SUP` 不会传回父 shell**
   `TIMES+=("$(start_host ...)")` 会 fork 子 shell；函数里的 `SUP=$!`
   只改子 shell 的变量。父 shell 的 `SUP` 仍为空，`stop_host` 什么也不杀。
   本次运行结束后实测残留 6 个 boot/sboot 宿主（它们的 worker 也匹配
   上面的 pgrep），这本身就复现了 S13 要解决的“孤儿”问题。
3. 检查失败时的 `ps -o ... -p "$WPID"` 在进程已消失时返回非零，`set -e`
   会在 `fail "..."` 之前直接退出，所以看不到 FAIL 行（本次就是静默 exit 1）。

建议的修法（由 lead 改脚本，我不动 `tests/accept/**`）：

- `start_host` 把 `$!` 写到 `$TMP/sup.pid`，`stop_host` 从文件读并 kill；
  或者不要用命令替换，改成 `start_host ... > "$TMP/ms"`；
- 孤儿检查只针对本次 supervisor 的子树：kill 前用
  `/proc/<sup>/task/<sup>/children` 递归收集 pid，kill 后逐个 `kill -0`；
  或者用 `/proc/<pid>/cgroup` / 唯一 socket 路径做过滤；
- `ps` 加 `|| true`，保证能打出 FAIL 行。

## 6. 改动清单

| 文件 | 改动 |
|---|---|
| `src/common/timing.{c,h}`（新） | `WETYPE_TIMING=1` 分段计时，默认关闭 |
| `src/host/server.c` | 去掉 200 ms 盲等；探针就绪；请求分段采样；空闲回收词典页 |
| `src/host/engine.c` | `whost_engine_wait_ready`；会话池 + 配置指纹；`wire_id` 解耦 |
| `src/host/host.h` | 池结构、`wire_id`、探测接口 |
| `src/host/supervisor.c` | 启动分段计时（默认关闭） |
| `src/image/map.c` | 只读段文件映射、尾部清零、`__LINKEDIT` 丢页、失败回退 |
| `src/image/image.h` | `file_backed_mask`、`image_advise_dontneed`、`keep_records` |
| `src/image/bind.c` | 绑定明细按需保留 |
| `cli/main.c` | 映像准备各阶段计时；`--dump-binds` 才保留明细 |
| `Makefile` | 加入 `src/common/timing.c` |
