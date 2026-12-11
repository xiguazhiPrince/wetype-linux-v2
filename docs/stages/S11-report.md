# S11 报告：fcitx5 原生配置页与输入选项

## 状态

**PASS。** 最终代码上 `bash tests/accept/S11.sh` 通过；`make test-config` /
`build/tests/test-config` 通过；模糊音开启后的新建会话稳定性由 lead 复跑
（`zh_z`+`an_ang`+`en_eng` 连开 20 次会话、每次输入 nihao，20/20 出「你好」）。
S01–S10 回归由 lead 在同一工作区执行 `make check`。

## 验收记录

### 构建与单元测试

```
$ make wetype
（成功；仅保留既有的 src/shim/data.c:37 nonnull 警告）

$ make test-config && ./build/tests/test-config
ok   默认值
ok   RawConfig 往返
ok   未知键被忽略
ok   越界值被拒绝
test-config: OK
```

### 阶段验收（最终代码）

```
$ bash tests/accept/S11.sh
ok   构建成功
ok   配置类单元测试通过
ok   元数据与插件符号正确
ok   隔离 fcitx5 加载插件并注册输入法条目
ok   配置往返与 session_bytes 映射正确
ok   配置变更后新建会话仍能出「你好」
ok   宿主配置协议与新建会话行为正确
S11 PASS
```

（lead 侧最终代码连跑 3 次，均 S11 PASS。）

### 模糊音稳定性专项

`config_set` 打开 `zh_z`、`an_ang`、`en_eng` 后连续新建 20 个会话，每个会话
输入 `nihao`：20/20 候选含「你好」，总耗时 0.22 秒。这一项在修复
`std::condition_variable` ABI 问题前会随机卡死在引擎异步线程池里（见下节）。

## 关键实现点

1. **配置类**：`src/fcitx5/config.h` 用 `FCITX_CONFIGURATION` 定义
   `wetype_fcitx5::WetypeConfig`（9 个模糊音 bool、`CandidatePageSize` 3..9、
   `Phrases`、`Clipboard`）。`WetypeEngine` 实现 `getConfig()` /
   `setConfig(const RawConfig&)`；`data/wetype.conf` 设 `Configurable=True`，
   fcitx5-configtool 直接显示这些选项。候选窗外观仍由 fcitx5 classicui 主题
   控制，本阶段不实现皮肤。
2. **会话配置字节**：`src/engine/session.{h,c}` 增加 19 个模糊音的枚举与
   `wsession_config_set_fuzzy/get_fuzzy`，写 `ExtraOption`（+0x08）起第 5 个
   字节之后的 `+0x0d..+0x1f`；`_Static_assert` 固定起止偏移。映射依据与
   运行时验证（日志 `augment option` 的 8192/256/32768）见
   `docs/11-config.md` 第 2 节。
3. **宿主协议**：`config_set` / `config_get`；`config_set` 是补丁语义
   （只更新出现的字段），`fuzzy` 支持规范名与 `z_zh`/`c_ch`/`s_sh`/`n_l`
   别名，未知键忽略，`page_size` 越界报 `bad page size`。
   `config_get` 返回 `fuzzy`、`page_size`、`phrases`、`clipboard` 与
   `session_bytes`。
4. **`session_bytes` 的真实性**：`config_get` 和 `whost_session_open` 调同一个
   `whost_engine_session_config()`（`wsession_config_init` + 写入当前模糊音），
   然后把这份栈上 `wsession_config` 的 `+0x0d..+0x1f` 直接转成 38 个十六进制
   字符。没有第二套计算路径，报出的字节就是交给 `wxime_create_session` 的
   同一份内容。只影响此后新建的会话；已有会话的 config 在创建时已被引擎复制，
   不追溯。
5. **选项的真实效果**：
   - 模糊音：写进新会话 config，由引擎 `enable_*` augment 开关生效；
   - 候选个数：插件 `updateUI` 里 `candidateList->setPageSize(...)`，控制
     fcitx5 候选窗分页；
   - 常用语：关闭后宿主不再把命中 trigger 的短语插到候选首位（`whost_key`）；
   - 剪贴板：关闭后 `clip_add` 返回 `clipboard disabled`，不再记录新历史。
6. **下发时机**：插件构造、`setConfig()`、以及首次输入且此前未成功下发时，
   用专用 `wclient` 连接调 `config_set`；1 秒超时，任何失败只
   `FCITX_WARN`，不阻塞初始化或按键。失败后断开连接，下次再试。
7. **CLI**：`wetype config get [--socket] [--json]`、
   `wetype config set [--socket] [--json] --fuzzy-...=0|1 --page-size=N ...`，
   只发送显式给出的字段。
8. **单元测试**：`make test-config` 编译 `src/fcitx5/config_test.cpp` 并链接
   `pkg-config Fcitx5Config`，覆盖默认值、RawConfig 往返一致、未知键忽略、
   越界值拒绝不崩溃。

## 关键发现：Darwin `std::condition_variable` 静态初始化器

打开模糊音后，宿主会在 `wxime_process_input` 里随机卡死（gdb 显示主线程停在
`async::detail::generic_wait_handler` → `AsyncTaskWrapper::Wait`，线程池
`sleepers` 计数为 0，而 worker 线程都在睡）。根因与 S06 的 `std::mutex`
死锁同源：

- 引擎用 macOS libc++ 头文件编译，`std::condition_variable` 的内联构造器写入
  Darwin 的 `PTHREAD_COND_INITIALIZER`（`0x3CB0B1BB`）；
- 执行 wait/notify 的宿主 Linux libc++16 把这块内存交给 glibc 的
  `pthread_cond_*`，glibc 把签名当状态字，导致“多等待者 + 单次唤醒”时丢唤醒；
- 普通输入任务较少时只是偶发，模糊音让引擎异步 augment 任务变多后稳定触发。

修复在 `src/shim/data.c`：为引擎导入的 5 个 `std::__1::condition_variable`
符号（`wait`、`__do_timed_wait`、`notify_one`、`notify_all`、`D1`）注册包装，
先清零 Darwin 签名，再按 Linux libc++ 语义直接调
`pthread_cond_{wait,timedwait,signal,broadcast,destroy}`
（`unique_lock<mutex>` 的 mutex 指针在偏移 0）。不走 `dlsym`，避免解析失败
引入新的失败模式。修完后 20/20 会话稳定，S11 验收 3 次连过。

顺手修掉了 `wshim_pthread_cond_timedwait` 把可能为 NULL 的 `abstime` 传给
glibc nonnull 参数的警告：`abstime == NULL` 时改走 `pthread_cond_wait`
（与 Darwin NULL 语义一致）。

## 已知限制

- 宿主不持久化配置：fcitx5 配置文件是唯一持久化位置。宿主重启后，需等
  插件下次 `setConfig`/配置变化/首次输入（且此前未成功下发）才重新同步；
  宿主重启且用户不改配置时可能保持默认值直到 fcitx5 重启或改配置。
- 只开放 9 个模糊音；引擎支持的另外 10 个模糊音位保持 0。
- 模糊音只影响新建会话，已有会话保持创建时的配置。
- 候选个数只改变 fcitx5 的分页大小，不改变引擎返回的候选集合。
- 未做独立的图形配置程序（规格要求用 fcitx5-configtool）。

## 文件清单

```
新增  src/fcitx5/config.h            WetypeConfig
新增  src/fcitx5/config_test.cpp     build/tests/test-config
新增  src/host/config.{h,c}          宿主配置结构、模糊音映射、session_bytes
新增  docs/11-config.md              配置模型/协议/ABI 差异说明
新增  docs/stages/S11-report.md      本文件
修改  src/fcitx5/engine.{h,cpp}      getConfig/setConfig、下发、候选分页
修改  src/fcitx5/addon.cpp           （未改；getConfig/setConfig 由 WetypeEngine 实现）
修改  src/engine/session.{h,c}       模糊音枚举、config 字节读写
修改  src/host/host.h                宿主 config 字段与 session config 入口
修改  src/host/engine.c              新会话 config、常用语开关
修改  src/host/protocol.{h,c}        config_set 字段解析
修改  src/host/server.c              config_set/config_get、clip_add 开关
修改  src/client/client.{h,c}        wclient_request、可配置超时
修改  cli/main.c                     wetype config get/set
修改  src/shim/data.c                std::condition_variable ABI 修正
修改  data/wetype.conf               Configurable=True
修改  Makefile                       新增 src/host/config.c、test-config 目标
```
