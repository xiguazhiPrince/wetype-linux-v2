# 06b 会话构造与候选（进行中）

本文记录 S06b 的阶段性结论。目标：`wxime_create_session` 成功，`nihao`
出「你好」。当前验收 `tests/accept/S06b.sh` 仍未通过（create_session
内部还有空指针），但已经解掉两个根因。

## 1. kind=2 = `bccn.bin`（BitVecReversePinyinDict）

S06 结尾卡在默认路径的 `UserHotWordHandler::Impl`（0x100aedf24）：它向
`DictManager::GetSharedDictByKind` 要 132、0、2 三个词典，kind=2 返回空。

用 gdb 在 `DictManager::Add`（0x100a520c0）打点，按 index.json 的 30 个
条目逐个加载，记录 `(kind, typeinfo)`：

- `bwcnmac.bin` 0x10000 → kind 0 `ChineseStaticDict`
- `bwcjpmac_jianpin.bin` 0x1000a → kind 10 `SyllableAssociationDict`
- `bwcnenmac.bin` 0x10001 → kind 1 `EnglishStaticDictV5`
- `ckvdmac.bin` 0x10056 → kind 86 `CompactKVLargeDict`
- `editpinyin.bin` 0x10059 → kind 89 `EditPinyinDict`
- **`bccn.bin` 0x10002 → kind 2 `BitVecReversePinyinDict`** ← 就是它

把 `bccn.bin` 加进 core 后：hot word handler 不再崩，`wxime_config_dict`
完整走完（用户词典/热词/恢复锁全部通过）。

## 2. TLV 必须按线程隔离（真 bug）

S06 的 TLV 实现是“按 key 的全局块”。安全清单下没问题；一旦加载
`ckvdmac.bin` 之类会唤醒 async 线程池的词典，worker 线程和主线程会写
同一块 TLV，`async::threadpool_scheduler::schedule`（0x10121179e）读到
别的线程写的小整数（3、0x4e、0x140）并当指针用，直接 SIGSEGV。

修复一：`src/shim/data.c` 的 TLV 槽位改成 `__thread`，每个线程首次访问
descriptor 时各自 `calloc` 64 KiB 块。

但真正让 nlrgpt2 能加载的是**修复二：TLV thunk 必须保留除 rax 外的所有
寄存器**。引擎机器码在 `0x10121179e` 附近把 `rcx` 活过两次 thunk 调用
（`add 0x48(%rcx),%rdi`），Darwin 的 `__tlv_bootstrap` 桩只改 rax；
我们原来的 C 实现把 rcx/rdx/rsi/rdi/r8-r11 全破坏了，`rcx` 变成循环
变量 3/0x4e/0x140。现在 `wshim_tlv_bootstrap` 是 naked 汇编包装：保存
8 个 caller-saved 寄存器 + 栈对齐，调 C 实现 `wtype_tlv_bootstrap_impl`，
再原样恢复。之后 `nlrgpt2_nnlm.bin` 能正常加载，`0x10121179e` 不再出现。

## 3. 当前崩点

加 `bccn` 后 `create_session` 已经越过会话适配器的 `Resources->Get(0x86)`
（kind 134 由用户词典创建提供），现在崩在：

```
pc=0x1009a0874  mov 0x30(%rbx),%rdi ; mov (%rdi),%rax
```

- 函数：`wxime::engine::searchers_v2::ZhMostLikelySequelSearcherV2::
  ZhMostLikelySequelSearcherV2(...)`
- 实测 `+0x30` **不是** `AssociationNNLmRerank`。`Resources+0x2d0`
  处的 reranker 已经正常创建（guard 的 bit2=1，`MakeAssociationNNLmRerank`
  返回 {obj, ctrl} 合法的 shared_ptr）。
- 构造函数从**第 1 个参数 IDict（ConcatDictMgr）**上取：
  `GetSharedDictByKind(7)` 存 `+0x10`、`GetSharedDictByKind(8)` 存
  `+0x30`；这两个都返回空，随后 `mov (%rdi),%rax` 解引用空指针。
- 用 gdb 在 `0x1009a059c` 打印 arg1 的 typeinfo：实际是
  `wxime::data::dict::DictManager`（不是 ConcatDictMgr；ConcatDictMgr
  ctor 0x100e9aa70 / Init 0x100e9a7c0 在 create_session 里没有命中）。
- all-but-mdltrpc 全量喂 index.json 时，DictManager 新增的 kind 是：
  0,1,2,10,13,14,15,17,19,29,30,35,36,37,42,44,45,73,86,89,440
  + 用户词典 128..157 —— **仍然没有 7/8**。
- 也没有任何 `AddLabeledDict` 调用点直接传 label 7/8，label 是动态算的。
- 结论：7/8 不是 index.json 字典产生的，只能来自模型/用户画像/会话内部的
  另一条 Add 路径；`add_cell_dict(dict_type 7/8)` 会走
  `dict_manager.cpp:21 AddCellDict locked, type: 7` 的 deferred 分支并死锁
  （`AddCellDict` 只接 type<5，见 0x100e7f552 `cmp $0x5; jae`）。

`AssociationNNLmRerank` 大概率来自 `nlrgpt2_nnlm.bin`（index.json
`dict_type=8`）。但加载它会撞另一个坑：

## 4. nlrgpt2_nnlm 的线程池 TLV 崩溃（已解）

崩溃瞬间运行时 descriptor：
`0x1027041b8: [0x555555564f50, 0, 0x3d0]`（thunk=我们的
`__tlv_bootstrap`，key=0，offset=0x3d0）。用我们的 thunk 手工求地址
得到 0x7ffff0000fd0，内容是合法指针 0x5555558d9c20；但 inline 代码读到
的是 3。差异来自 **rcx 被第二次 thunk 调用破坏**（见第 2 节修复二），
不是 TLV 存储语义。key=0 全镜像共享一块、offset 唯一，这个假设是对的。

线索 A 的 async ctor（`async_nnlm_ranker` 0x100f15080、`async_nn_lm_model`
0x101134b40、`asio_service` 0x10080ada0、`async_session_v2` 0x100c3bf20、
`io_services` 0x101181910）逐个用 `WETYPE_EXTRA_CTOR` 试过，均不改变
当前 searcher 崩点。

## 5. 下一步

1. 找 `AssociationNNLmRerank` 的真实来源：SessionCreator 在
   0x10099e8a8 调 searcher 工厂，模型 shared_ptr 来自
   `-0x118(%rbp)`；需要继续追这个 local 由哪段代码填充；
2. 或找到 session 配置里关闭 `ZhMostLikelySequelSearcherV2`
   （most likely sequel）的开关，先绕过该 searcher；
3. 把 `src/engine/type.c` 的 `g_dicts[]` 改成运行时读 `index.json`
   （name/type/is_cell），`WETYPE_ONLY_DICT` 保留为诊断过滤；
4. 拿到会话后先打印 `nihao` 前 5 个候选并确认 UTF-8，再做 `--select`。

## 6. 当前代码状态

- `src/engine/type.c`：`g_dicts[]` 已按 index.json 全量 30 条展开；
  core = `bwcnmac/bwcjpmac/bwcnenmac/lmcnmac/hpmac_base/bccn/nlrgpt2_nnlm`；
  cell dict 仍走 `wxime_add_cell_dict`（未启用）；`WETYPE_EXTRA_CTOR`
  保留为诊断入口。
- `src/shim/data.c`：TLV 槽位改为 `__thread`。
- `make check`：S01–S06 全绿。