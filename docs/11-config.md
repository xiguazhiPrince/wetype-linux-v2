# 11 fcitx5 原生配置页与输入选项

S11 把输入选项交给 fcitx5 自带的配置界面（`fcitx5-configtool`），不再写独立 GUI。
选项通过 ndjson 的 `config_set` 下发到常驻宿主，宿主再用它构造新会话的
`wsession_config`。**候选窗外观不自己实现**：那是 fcitx5 classicui 的主题
（用户可在 fcitx5 设置里换主题），本项目不发明皮肤系统。

## 1. 配置类（`src/fcitx5/config.h`）

用 fcitx5 标准的 `FCITX_CONFIGURATION` 宏定义 `wetype_fcitx5::WetypeConfig`。
选项会持久化到 `~/.config/fcitx5/conf/wetype.conf`，生命周期由 fcitx5 管理。

| 字段 | 配置键 | 默认值 | 语义 |
|---|---|---|---|
| `fuzzyZhZ` | `FuzzyZhZ` | false | zh 与 z 不分 |
| `fuzzyChC` | `FuzzyChC` | false | ch 与 c 不分 |
| `fuzzyShS` | `FuzzyShS` | false | sh 与 s 不分 |
| `fuzzyNL` | `FuzzyNL` | false | n 与 l 不分 |
| `fuzzyAnAng` | `FuzzyAnAng` | false | an 与 ang 不分 |
| `fuzzyEnEng` | `FuzzyEnEng` | false | en 与 eng 不分 |
| `fuzzyInIng` | `FuzzyInIng` | false | in 与 ing 不分 |
| `fuzzyHuiFei` | `FuzzyHuiFei` | false | hui 与 fei 不分 |
| `fuzzyHuangWang` | `FuzzyHuangWang` | false | huang 与 wang 不分 |
| `candidatePageSize` | `CandidatePageSize` | 5（3..9） | 候选个数 |
| `phrasesEnabled` | `Phrases` | true | 启用常用语 |
| `clipboardEnabled` | `Clipboard` | true | 记录剪贴板历史 |

`src/fcitx5/addon.cpp` 创建的 `WetypeEngine` 实现 `getConfig()` /
`setConfig(const RawConfig&)`；`data/wetype.conf` 里 `Configurable=True`，
这样 `fcitx5-configtool` 才会列出这些选项。

## 2. 会话 config 里的模糊音字节

`wxime_create_session` 的配置是 2048 字节的 `wsession_config`
（`src/engine/session.h`）。`+0x008` 起是 0x24 字节的 `ExtraOption`
（官方日志 `", augment option: "` 打印的就是它）。依据官方二进制里的
字段顺序：

```
+0x08 shift_key_correction        +0x0d nl     +0x14 c_ch    +0x1b huang_wang
+0x09 exchange                    +0x0e rl     +0x15 s_sh    +0x1c un_ong
+0x0a keyboard_neighbour          +0x0f hf     +0x16 z_zh    +0x1d un_iong
+0x0b insert_at_middle            +0x10 gk     +0x17 hui_fei +0x1e an_ai
+0x0c skip                        +0x11 an_ang +0x18 en_eng  +0x1f eng_ong
                                  +0x12 ian_iang +0x19 in_ing
                                  +0x13 uan_uang +0x1a on_ong
```

即 5 个通用 augment 开关之后，紧跟 19 个 `enable_*` 模糊音开关，按
`nl, rl, hf, gk, ang, iang, uang, c_ch, s_sh, z_zh, hui_fei, eng, ing,
ong, huang_wang, un_ong, un_iong, an_ai, eng_ong` 排列，正好落在
`+0x0d..+0x1f`。运行时日志可以验证：只开 `zh_z` 时
`augment option: 8192`（bit 13 = 0x16-0x09），只开 `an_ang` 时 `256`
（bit 8），只开 `en_eng` 时 `32768`（bit 15）。

`src/engine/session.{h,c}` 提供 `wsession_config_set_fuzzy` /
`wsession_config_get_fuzzy`，内部写/读 `extra_option[5 + option]`，
并用 `_Static_assert` 把“模糊音起始于 +0x0d、结束于 +0x1f”钉住。

## 3. 宿主协议

| op | 请求 | 成功响应 |
|---|---|---|
| `config_set` | `fuzzy`（对象，9 个名字 → bool）、`page_size`(3..9)、`phrases`(bool)、`clipboard`(bool)，都可选 | `{"ok":true,"op":"config_set"}` |
| `config_get` | — | `{"ok":true,"op":"config_get","fuzzy":{...},"page_size":N,"phrases":bool,"clipboard":bool,"session_bytes":"<hex>"}` |

- **补丁语义**：`config_set` 只更新请求里出现的字段；`fuzzy` 对象里的键也是
  只更新出现的键。这样 CLI 可以只改一个开关，插件每次推送完整对象。
- `fuzzy` 的规范键是 `zh_z`、`ch_c`、`sh_s`、`nl`、`an_ang`、`en_eng`、
  `in_ing`、`hui_fei`、`huang_wang`；为了兼容引擎字段写法，也接受
  `z_zh`、`c_ch`、`s_sh`、`n_l`。未知键忽略（和 fcitx5 配置反序列化一致），
  值必须是 JSON bool，否则按 bad json 拒绝。
- `page_size` 超出 3..9 返回 `{"ok":false,"op":"config_set","error":"bad page size"}`。
- **`session_bytes`**：宿主为“下一个新建会话”实际构造的 `wsession_config`
  的 `+0x0d..+0x1f` 共 19 字节，小写十六进制 38 字符。实现上没有另算一份：
  `config_get` 和 `whost_session_open` 都调用同一个
  `whost_engine_session_config()`（`wsession_config_init` + 写入 9 个模糊音），
  然后把这份内存的字节直接转 hex，因此报出的就是交给
  `wxime_create_session` 的真实内容。
- **生效时机**：只影响此后新建的会话。`wxime_create_session` 会把 config
  复制进会话；已经存在的会话不追溯修改（文档也这样写）。宿主不持久化配置，
  fcitx5 的配置文件是唯一持久化位置；宿主重启后配置回到默认值，直到插件
  下次 `setConfig`（用户改配置）或 fcitx5 重启触发重新下发（见第 11 节）。

## 4. 选项如何影响真实行为

- **模糊音**：写进新会话 config 的 `+0x0d..+0x1f`，由引擎的
  `enable_*` augment 开关生效（例如开启 zh/z 后引擎接受 zh↔z 的模糊匹配）。
  `session_bytes` 报出的就是这份 config 的同一段内存（同一
  `whost_engine_session_config()` 产物，见第 3 节），不是另算的值。
- **候选个数**：插件在 `updateUI` 里 `candidateList->setPageSize(...)`，
  控制 fcitx5 候选窗每页显示的数量（3..9）。引擎返回的候选集合不变，
  分页由 fcitx5 负责——这是候选窗所在的层，符合 fcitx5 的标准做法。
- **启用常用语**：关闭后宿主不再把命中 trigger 的常用语插入候选列表首项
  （`whost_key` 里判断）；`phrase_*` 管理接口仍可用，方便先把数据准备好。
- **记录剪贴板历史**：关闭后宿主的 `clip_add` 返回
  `{"ok":false,"error":"clipboard disabled"}`，不再写入新的剪贴板历史；
  `clip_list`/`clip_get`/`clip_clear` 不受影响。`wetype clip add` 直接写本地
  数据文件，不经过宿主，属于显式管理操作，不受该开关限制。

## 5. 配置下发（插件 → 宿主）

`WetypeEngine`：

- 构造时推一次（默认值 / 已加载值）；
- `setConfig()`（fcitx5 加载或用户改配置时调用）再推一次；
- 首次输入且此前没成功推过时补推一次（宿主可能比 fcitx5 晚启动）。

下发用专门的 `wclient` 连接，收发超时缩短到 1 秒；连接/发送/`ok` 任一失败
只写 `FCITX_WARN`，不阻塞输入法初始化或按键处理。失败后断开连接，下次
`setConfig` 或下个会话首次输入再试。已知限制：宿主在 fcitx5 运行期间重启且
用户不改配置时，要等 fcitx5 重启或配置变化才会重新下发（宿主重启会丢内存
配置，这是“配置只在 fcitx5 侧持久化”的直接结果）。

## 6. CLI

```
wetype config get [--socket <path>] [--json]
wetype config set [--socket <path>] [--json] \
    --fuzzy-zh-z=0|1 ... --page-size=3..9 [--phrases=0|1] [--clipboard=0|1]
```

- `--socket` 省略时用宿主的默认路径（与 `host`/`health` 相同）。
- `config get --json` 原样输出 `config_get` 响应；不带 `--json` 输出可读的
  `fuzzy ... / page_size ... / phrases ... / clipboard ... / session_bytes ...`。
- `config set` 只发送显式给出的字段；`--fuzzy-*` 的值可以是 `0/1`、
  `true/false`、`on/off`。支持 `--opt=value` 与 `--opt value` 两种写法。
- 退出码沿用全局约定：用法错误 2，宿主不可达/协议失败 9。

## 7. 单元测试

`make test-config` 产出 `build/tests/test-config`（编译
`src/fcitx5/config_test.cpp`，链接 `pkg-config Fcitx5Config`），验证：

1. 默认值（9 个模糊音关闭、候选 5、常用语/剪贴板开启）；
2. 改值后 `Configuration::save` → `RawConfig` → `load` 往返一致，
   且二次序列化字节相同；
3. 未知键被忽略、越界 `CandidatePageSize` 被限制拒绝且不崩溃。

## 8. 代码位置

```
src/fcitx5/config.h           WetypeConfig（FCITX_CONFIGURATION）
src/fcitx5/config_test.cpp    build/tests/test-config 的测试程序
src/fcitx5/engine.{h,cpp}     getConfig/setConfig、config_set 下发、候选页大小
src/engine/session.{h,c}      模糊音枚举与 wsession_config 字节读写
src/host/config.{h,c}         宿主侧配置结构、开放选项映射、session_bytes
src/host/protocol.{h,c}       config_set 的 fuzzy/page_size/phrases/clipboard 解析
src/host/server.c             config_set/config_get 分发、clip_add 开关
src/host/engine.c             新会话 config 构造、常用语开关
cli/main.c                    wetype config get/set
data/wetype.conf              Configurable=True
src/shim/data.c               Darwin std::condition_variable 静态初始化器修正
```

## 9. 主题说明

候选窗、预编辑样式、字体与配色全部由 fcitx5 classicui 的主题决定。用户在
`fcitx5-configtool` 的「附加组件 → 经典用户界面」里换主题即可；本插件不读取
也不覆盖主题设置。

## 10. 已知 ABI 差异：Darwin `std::condition_variable` 静态初始化器

和 S06 的 `std::mutex` 死锁同源，S11 又挖出 `std::condition_variable` 这一半：

- 引擎用 macOS libc++ 头文件编译，构造 `std::condition_variable` 时**内联**
  写入的是 Darwin 的 `PTHREAD_COND_INITIALIZER` = `{ 0x3CB0B1BB, 0, ... }`；
- 宿主执行 wait/notify 的是 Linux libc++16，它把这块内存直接交给 glibc 的
  `pthread_cond_*`。glibc 把 `0x3CB0B1BB` 当成条件变量状态字，多数时候碰巧
  能跑，但在“多等待者 + 单次唤醒”的场景会丢唤醒；
- 现象：打开模糊音后引擎的 `AsyncTaskWrapper` 任务更多，`AsyncTaskWrapper::Wait()`
  会永久等一个已经入队但再也不会被 worker 唤醒的任务（gdb 里能看到
  `generic_wait_handler` 卡住、线程池 `sleepers` 计数为 0，而 worker 其实在睡）。

修法与 `std::mutex` 一致：在 `src/shim/data.c` 里为引擎导入的 5 个
`std::__1::condition_variable` 符号（`wait`、`__do_timed_wait`、`notify_one`、
`notify_all`、`D1`）注册包装函数，先把 `0x3CB0B1BB` 清零，再按 Linux libc++
的语义直接调用 `pthread_cond_wait` / `pthread_cond_timedwait` /
`pthread_cond_signal` / `pthread_cond_broadcast` / `pthread_cond_destroy`
（`std::condition_variable` 本来就只是 `pthread_cond_t` 的薄包装，
`unique_lock<mutex>` 的 mutex 指针在对象偏移 0）。这里不用 `dlsym` 找宿主
libc++ 实现，避免解析失败引入新的失败模式。

## 11. 已知限制

- 宿主不持久化配置，以 fcitx5 配置为唯一来源；宿主重启后配置回到默认值，
  需 fcitx5 重启或用户改配置触发重新下发（插件无法感知宿主重启）。
- 只开放 9 个模糊音开关，引擎支持的另外 10 个模糊音位保持 0。
- 模糊音只影响新建会话；已有会话保持创建时的配置。
- 候选个数只改变 fcitx5 的分页大小，不改变引擎返回的候选内容。
