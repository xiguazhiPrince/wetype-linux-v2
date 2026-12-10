# S06b 报告：词典装载

## 状态

完成。`bash tests/accept/S06b.sh` → `S06b PASS`；`make check` → `check.sh: OK`
（S01–S06 全绿）。未 commit。

## 交付

- `wetype dicts --app <app> [--json] [--verbose] [--engine-dir DIR]`
  - 加载/绑定/init 后按 `imeData.bundle/index.json` 装载全部
    `is_cell=false`、非 `mdltrpc.bin` 的词典；不建会话。
  - `--json` 输出 `{count, loaded[{name,type,kind}], user_dict, network:"denied"}`。
  - 实测 `count=27`，`loaded` 含 `bwcnmac.bin(0)`、`bccn.bin(2)`、
    `nlrgpt2_nnlm.bin("model")`。
- `docs/06b-dicts.md`：装载流程、index.json 驱动、kind 映射、TLV 寄存器约定、
  libc++16 依赖。

## 改动文件

- `cli/main.c`
  - 新增 `CMD_DICTS`、`run_dicts()`、index.json 解析器（name/type/dict_type/is_cell）、
    kind 映射、JSON 输出。
  - `run_dicts` 在 initialize 之后调用 `wtype_patch_log_appender()`；否则
    `0x10114bf3e`（loguru AttachKvStorage）会崩。
  - config_dict 之后不 `prepared_free`，直接 `_exit`：引擎 worker 线程仍在跑，
    munmap 会让它们在 strace 下稳定 SIGSEGV。
- `src/engine/type.c`
  - `g_dicts[]` 扩成 index.json 全量 30 条，字段 `{name,type,dict_type,core}`；
    core = bwcnmac/bwcjpmac/bwcnenmac/lmcnmac/hpmac_base/bccn/nlrgpt2_nnlm。
  - `WETYPE_TEST_DICT` / `WETYPE_ADD_DTS` 保留为诊断入口（默认关闭）。
- `src/engine/session.h`
  - `wsession_dict_entry` 增加 `dict_type` 字段（仍 0x18 字节，+0x14）。
- `src/shim/data.c`
  - TLV 块改为 `__thread`（按线程隔离）。
  - `wshim_tlv_bootstrap` 改为 naked 汇编包装，保存
    `rcx/rdx/rsi/rdi/r8-r11` 后调 `wtype_tlv_bootstrap_impl`，修复
    `0x10121179e` 的寄存器污染（nlrgpt2 因此能装载）。
- `src/engine/init.c`
  - 新增 `WETYPE_EXTRA_CTOR` 诊断入口（S06b 实验用，默认不生效）。

## 命令结果

```
$ ./build/wetype dicts --app <WeType.app> --json
{"count":27,"loaded":[{"name":"tts.bin","type":"0x10025","kind":"model"},
 ...,{"name":"bwcnmac.bin","type":"0x10000","kind":0},
 {"name":"bccn.bin","type":"0x10002","kind":2},
 {"name":"nlrgpt2_nnlm.bin","type":"0x10015","kind":"model"}],
 "user_dict":"/home/x/.local/share/wetype-linux/state/engine/user_dict",
 "network":"denied"}
$ bash tests/accept/S06b.sh
... S06b PASS
$ make check
... S06 PASS
check.sh: OK
```

## 已知问题 / 移交 S06c

- `wetype type` 保持现状（会走到 create_session 的 0x1009a0874），S06c 再动。
- 会话构造的缺口：`ZhMostLikelySequelSearcherV2` 向 `DictManager` 要 kind 7/8，
  两者都为空。S06b 已排除的假设（`add_cell_dict(dict_type)`、config 条目
  +0x14、index.json 全量能产生 7/8 等）写在 `docs/stages/S06c.md` 的
  “S06b 排除的假设”一节。
- `mdltrpc.bin` 装载会挂起，暂未纳入。
- `cell_dict.*.zh` 需要 cell 类别 0..4，留给 S06c。