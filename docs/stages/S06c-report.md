# S06c 交付报告：会话构造与候选

## 状态

**PASS**。`bash tests/accept/S06c.sh` 输出：

```
ok   构建成功
ok   nihao 候选中出现「你好」
ok   选词上屏得到「你好」
ok   无网络系统调用
S06 PASS
```

`make check`（S01 → S06b → S06c）全绿。

## 验收命令与结果

```
$ ./build/wetype type --app <WeType.app> --text nihao --json
{"input": "nihao", "candidates": [
  {"index":1,"text":"你好"}, {"index":2,"text":"你号"},
  {"index":3,"text":"拟好"}, {"index":4,"text":"泥嚎"},
  {"index":5,"text":"倪浩"}, ...], "committed": null}

$ ./build/wetype type --app <WeType.app> --text nihao --json --select 1
{"input": "nihao", "candidates": [], "committed": "你好"}
```

`--text ni` 的前 3 个候选：你 / 尼 / 呢。

连续 5 次 `--text nihao` 与 `--select 1` 全部 rc=0，单次约 0.14s；`make check` 中
S06c 三次 0.61/0.62/0.62s。

## 关键根因与修复

按发现顺序：

1. **会话配置只有 0x138 字节、且没写 `+0xf8` GroupSyncInfo**
   → 扩到 2048 字节，`+0xf8` 写 `{unknown=1, debug=0, 6 字节 0, 4×u64=0}`。
   引擎此前把会话当成“已加入群组 0”，hint updater 按群组状态计算并抛异常。

2. **`wxime_group_sync_info_changed` 未调用**
   → 在 create_session 之前按值传同一个 40 字节结构，引擎日志确认
   `info_unknown: 1, group_id:0`。

3. **config_dict 条目第 4 字段填的是 `dict_type`，实际应为 `version`**
   → 从 `index.json` 读 `version`（如 bwcnmac=1226）；`dicts` 命令同步修正。
   布局为 `{asset, path, id, version}`（24 字节）。

4. **候选收集用了 session 而不是事件里的 iterator**
   → 监听器按官方协议解析 `CandidateUpdatedEvent`：`payload[0]`（及 `+0x10` 的
   cloud iterator）读完 512 字节候选记录后调用 `delete_candidate_iterator`；
   type 2 事件取上屏文本。

5. **输入形态错误**
   → 改为逐键、`result=nullptr`、`flags=0`。整串 + `flags=0x10` 会走批量路径，
   syllable graph 建不出来，在 `syllable_hint_updater.cpp:394` 抛
   `" the input is: ni"`。

6. **`+0x40..+0x80` 的 4 个 string_view 覆盖会话选项字节（偶发挂死的根因）**
   → 删除这些写入。被覆盖的 `correction/input/most_likely` 让引擎打开云搜索分支，
   断网后请求等不到结果，表现为 `DoRequest` 之后挂死；删除后行为确定，5/5 稳定。

7. **`select_candidate` 未实现**
   → 按官方 12 参数形态调用（前 5 个有效，后 7 个 NULL/0），`wcall_multi` 扩到
   12 参数；选词后 type 2 事件带回 `committed`。

8. **多个缺失的静态构造器 / 平台 shim**（在定位过程中逐个补齐）
   - `__GLOBAL__sub_I_rune_graph_utils.cpp`：Rune 表基址（0x10273a870）。
   - `__GLOBAL__sub_I_syllable.cpp`：全局 SyllableBuilderInput（0x1027055c0）。
   - `__GLOBAL__sub_I_bit_vec_reverse_pinyin_dict.cpp`：rune→syllable 表
     （0x10272a490）；不跑它 `LookUpSyllableByRune` 把偏移当地址（pc=0x100a73f00）。
   - `__GLOBAL__sub_I_nnlm_params.cpp`：GetNNLMParams 的四张 unordered_map；
     不跑它抛 `out_of_range("unordered key not found")`。
   - shim：`_memset_pattern16`、`_pthread_cond_timedwait_relative_np`、
     `pthread_cond_destroy`（进程级 interposer，Darwin 语义“不阻塞”）。
   - io_context 驱动：`src/engine/loop.c` 为 Main/SessionMgr 各起一个 asio run 线程。

## 关键地址（本版本）

- `_wxime_create_session` 0x1008f4c40；`_wxime_process_input` 0x1008fb3f0；
  `_wxime_add_session_listener` 0x1008fa8a0；`_wxime_candidate_next` 0x1008fac90；
  `_wxime_select_candidate` 0x1008fd7a0；`_wxime_delete_candidate_iterator` 0x100903dc0；
  `_wxime_group_sync_info_changed` 0x10090a470。
- 抛错路径：`ThrowHelper` 0x1008d3a34 → 0x10116d370（fatal）；
  `syllable_hint_updater.cpp:394` 的消息点 0x100d9dd8a / 0x100d9b5db。

## 遗留

- 云候选/网络登录未接（宿主断网；S07+ 再谈）。
- 只驱动 Main/SessionMgr 两个 io_context。
- 特殊候选类型（日历/待选/pending input）未验证。
- `docs/06c-session.md` 记录的诊断 env 默认全部关闭，默认行为不依赖环境变量。