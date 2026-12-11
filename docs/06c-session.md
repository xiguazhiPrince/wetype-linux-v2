# 06c 会话构造与候选（`wetype type`）

S06c 的目标：在已装载词典的基础上创建会话，把拼音输入喂给引擎，拿到候选并完成
选词上屏。验收脚本 `tests/accept/S06c.sh`：

```
wetype type --app <WeType.app> --text nihao --json      # 候选中出现「你好」
wetype type --app <WeType.app> --text nihao --json --select 1  # committed=「你好」
```

参考实现：WeTypeX 的公开实现（`src/backend/service.hpp`）只用于核对官方调用时序与
字段语义，本项目没有引入其代码。下文所有偏移/形态都由本仓库的二进制分析与运行验证
得出。

## 1. 会话配置（2048 字节）

`wxime_create_session(config)` 的 `config` 是一个 **2048 字节**的结构
（`src/engine/session.h` 的 `wsession_config`），不是 0x138。宿主构造要点：

| 偏移 | 内容 | 说明 |
|---|---|---|
| `+0x001` | `1` | 官方构造点常量 |
| `+0x0f8` | `GroupSyncInfo`（40 字节） | 见下 |
| `+0x128` | `1` | 官方构造点常量 |
| 其余 | 0 | 不臆测运行时开关 |

### 1.1 `+0xf8` GroupSyncInfo

```
struct GroupSyncInfo {
    uint8_t unknown;      // 官方首场景 = 1（“未知群组”，即未加入任何群组）
    uint8_t debug;        // 0
    uint8_t padding[6];
    uint64_t groupId;           // +0x08
    uint64_t functions;         // +0x10
    uint64_t phraseVersion;     // +0x18
    uint64_t dictionaryVersion; // +0x20
};                              // sizeof == 40
```

宿主写 `{unknown=1, debug=0, 6 字节 0, 四个 u64 = 0}`。之前从未写这个字段时，引擎看到
`unknown=false, groupId=0`，会认为“已加入群组 0”，hint updater 会按群组/同步状态计算
并抛异常。**这是 S06c 之前 fatal 的直接原因之一。**

### 1.2 为什么不再写 `+0x40..+0x80` 的 string_view

早期版本（S06）为了满足 `UserID` 构造，向 `+0x40/+0x48`、`+0x58/+0x60`、`+0x68/+0x70`、
`+0x78/+0x80` 写了 4 个 `std::string_view"0"`（指针 + 长度）。这些位置并不是独立保留区：

- `+0x40` 是 `correction`、`+0x41` 是 `input`、`+0x42` 是 `most_likely` 等会话选项字节；
- 写入指针后，这些标量字段被指针字节覆盖，`input`/`most_likely` 变成非 0；
- 引擎因此打开了云候选/云搜索分支，向 cronet 发请求；宿主又断网，请求等不到结果，
  表现为**偶发挂死**（`DoRequest` 之后无日志，进程不退出）。

删除这 4 个写入、让配置保持清零后，`wetype type --text nihao` 连续多次稳定在
~0.14s 完成。`UserID` 已经由宿主的 `install_global_user_id`（S06）通过全局槽注入，
不需要在会话配置里重复提供。

### 1.3 `wxime_group_sync_info_changed`

```
void wxime_group_sync_info_changed(GroupSyncInfo info);  // 40 字节按值传递
```

官方在群组信息变化时调用它，让 core 的全局同步状态与会话一致。宿主在
`create_session` 之前调用一次同样的 `{unknown=1,...}`，与 `+0xf8` 保持一致。
x86-64 SysV 下 40 字节的聚合按值走栈，宿主用普通 C 函数指针调用即可。

## 2. 词典条目：`{asset, path, id, version}`

`wxime_config_dict` 的条目是 24 字节：

```
struct NativeDict {
    void        *asset;   // +0x00 宿主传 NULL（由引擎自己打开 path）
    const char  *path;    // +0x08 绝对路径
    uint32_t     id;      // +0x10 取 index.json 的 type（如 0x10000）
    uint32_t     version; // +0x14 取 index.json 的 version（如 1226）
};
```

**第 4 字段是 `version`，不是 `dict_type`。**早期误填 `dict_type`（0/1/…）会让引擎
按错误的格式版本装载/建索引；S06c 已改为从 `index.json` 读 `version`，`dicts` 命令
同步修正。`dict_type` 只在 `wxime_add_cell_dict` 的第二个参数里使用。

## 3. 输入形态：逐键、`result=nullptr`、`flags=0`

官方形态（WeTypeX `op == "key"`）：

```c
wxime_process_input(engine, &key, 1, NULL, 0);   // 每个字符一次，result=nullptr，flags=0
```

- **逐键**：一次一个字节，由引擎自己累积 preedit 并切分音节；
- **result=nullptr**：第 4 参数不是必需的输出结构；
- **flags=0**：单键事件。

不要用“整串 + `flags=0x10`”。整串 0x10 会走另一条批量路径，日志里
`pinyin_v2-SearchCandidates, input_size[1]`、`LookUp MISS for fix_key=[nihao]`，随后
syllable graph 建不出来，`SyllableHintUpdater` 会在 `syllable_hint_updater.cpp:394`
抛 `" the input is: ni"`（`VisitFirstRunePossibleSyllables` 的越界索引路径）。
切到逐键后，日志变为 `input_size[2]` 起、候选正常产出。

诊断回退：`WETYPE_INPUT_LEGACY=1` 可回到旧的整串/flags 实验分支，仅用于对比，默认关闭。

## 4. 监听器事件协议

```
typedef void (*wsession_listener)(uint64_t session, const int32_t *types,
                                  void *const *payloads, uint32_t count,
                                  void *opaque);
```

注册：`wxime_add_session_listener(session, listener, opaque)`。事件是**同步回调**，
payload 只在回调期间有效。

| type | 含义 | payload 布局 |
|---|---|---|
| 0 | 候选更新 | `payload[0]` = iterator；`payload+0x10` = cloud iterator |
| 2 | 上屏提交 | `payload[0]` = `const char *text`；`payload+8` = `uint32_t len` |
| 5 | pending input 链表 | `payload` 为链表头，节点 `+8` = next |
| 6 | 云结果 | `payload[0]` = iterator |

type 0/6 读完必须 `wxime_delete_candidate_iterator(iterator)`；`cloud` 与
`iterator` 不同且非空时也要删。type 2 把文本拷进 `result->committed_text`
（S06c 的 `--select` 输出就来自这里）。

## 5. `wxime_candidate_next` 的 512 字节记录

第一个参数是 **iterator**（不是 session），第二个参数是 512 字节清零缓冲：

```
+0x00  const char *text
+0x08  uint32_t    text_len
+0x20  const void *id
+0x28  uint32_t    id_len
+0x30  void       *extra_info_head  // 节点 {type u32 @+0, next @+8}；type==9 时文本 @+16、长度 @+24
+0x44  uint16_t     cloud_marker    // ==0xfffd 且 +0x58 的 i64 == 11000 表示云端
+0x58  int64_t      cloud_flag
+0x64  uint32_t     cover
```

返回 false 表示取完。宿主把 text 与 id 都拷到自己的结果里，id 供
`wxime_select_candidate` 使用。

## 6. `wxime_select_candidate` 的 12 参数

```
void wxime_select_candidate(uint64_t engine,
                            const char *text, uint32_t text_len,
                            const void *id,   uint32_t id_len,
                            const char *,     uint32_t,
                            const void *,     uint32_t,
                            const void *,     uint32_t,
                            const void *);
```

宿主传前 5 个有效参数，其余 7 个为 0/NULL。x86-64 上第 7 个起走栈，`wcall_multi`
已扩展到 12 个参数（`src/engine/call.c`）。选词成功后引擎同步回调 type 2 事件，
宿主据此得到上屏文本。

## 7. 本阶段依赖的前序结论（各一句）

- **libc++16**：引擎镜像按 macOS libc++16 布局生成，宿主固定用
  `~/.local/opt/llvm16` 的 libc++（见 `docs/05-init.md`）。
- **TLV thunk 寄存器约定**：`__tlv_bootstrap` 必须保留除 rax 外的全部 caller-saved
  寄存器，宿主用 naked asm 包装（见 `docs/04-call.md`、`docs/06-session.md`）。
- **Darwin 静态 mutex / cond**：`pthread_cond_destroy` 在 glibc 会阻塞（Darwin 返回
  EBUSY），宿主用进程级 interposer 返回 0（受控泄漏，见 `docs/06-session.md`）。
- **合成词典**：searcher 需要 kind 8/9，宿主在 `<engine>/synth/assoc_wb.bin`、
  `assoc_kv.bin` 按 `{magic 0x0b/0x0e, version 1}` 生成后追加到 config 条目
  （见 `docs/06b-dicts.md`）。
- **静态构造器**：除 S06 安全清单外，核心 TU 的 `__GLOBAL__sub_I_*`（rune/syllable/
  bit_vec_reverse_pinyin_dict/nnlm_params 等）必须执行；清单由符号表生成在
  `src/engine/required.c`，默认执行，`WETYPE_CORE_CTORS=0` 可回退。
- **io_context 驱动**：宿主没有 App 的 run loop，`create_session` 后由
  `src/engine/loop.c` 为 Main/SessionMgr 各起一个线程跑 asio `run()`。
- **fatal 诊断**：`0x1008d3a37` 的抛错路径被重定向到宿主 hook，打印
  `FATAL func/line/msg` + 8 帧调用栈（`WETYPE_MSG_PROBE` 另有两处消息点探针）。

## 8. 已知限制

- 只驱动 Main/SessionMgr 两个 io_context；云/网络路径在宿主侧是拒绝的，云候选不可用。
- `WETYPE_INPUT_LEGACY`、`WETYPE_INPUT_FLAGS/KEYS/TWOSTEP`、`WETYPE_CURSOR`、
  `WETYPE_BOOL_OPTS`、`WETYPE_BOOT_SLEEP_MS`、`WETYPE_MSG_PROBE` 等是诊断/回退开关，
  默认关闭；默认行为不依赖任何环境变量。
- 选词目前只支持候选文本与 id 已知的常规路径；待选/日历等特殊候选未验证。