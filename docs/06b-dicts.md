# 06b 词典装载（`wetype dicts`）

S06b 的目标是把官方 `imeData.bundle/index.json` 里的词典按清单装进引擎，并给出
可验证的装载结果。它**不创建会话**，会话与候选留给 S06c。

## 命令

```
wetype dicts --app <WeType.app> [--json] [--verbose] [--engine-dir DIR]
```

- `--json`：输出装载清单（验收用）。
- `--verbose`：把每本词典的 `name / type / dict_type` 打到 stderr。
- `--engine-dir`：覆盖用户数据根目录，默认 `~/.local/share/wetype-linux/state/engine`。

JSON 契约：

```json
{"count": 27,
 "loaded": [{"name":"bwcnmac.bin","type":"0x10000","kind":0},
            {"name":"bccn.bin","type":"0x10002","kind":2},
            {"name":"nlrgpt2_nnlm.bin","type":"0x10015","kind":"model"}],
 "user_dict": "/home/x/.local/share/wetype-linux/state/engine/user_dict",
 "network": "denied"}
```

`kind` 是 DictManager 里的 kind；模型类资源报字符串 `"model"`。

## 装载流程

1. `prepared_open`：映射并绑定官方 Mach-O（libc++16 运行时）。
2. `wengine_initialize`：只跑安全 ctor 清单（S06 结论：全量批次仍会崩）。
3. `wtype_patch_log_appender`：替换 loguru 的 appender，否则
   `Manager::AttachKvStorage` 会踩空指针（0x10114bf3e）。
4. `wtype_locate_dict_dir`：定位 `Contents/Resources/imeData.bundle`。
5. 读 `index.json`，逐条解析 `name / type / dict_type / is_cell`。
6. 过滤：`is_cell=true` 的两条（`cell_dict.sc.zh`、`cell_dict.hf.zh`）不走
   config_dict；`mdltrpc.bin` 会挂住装载，也跳过。其余 27 条按原顺序装。
7. 构造 0x18 字节条目 `{fd=0, path, id=type, dict_type}`，整块交给
   `wxime_config_dict`；用户词典根目录是 `<engine>/user_dict`（先 `mkdir`）。
8. 打印清单并以 `_exit` 结束（不调用 `create_session`）。

## index.json 驱动

`index.json` 是官方资源清单（30 条）。宿主不手抄文件名，直接解析：

- 顶层是数组，逐 `{...}` 对象扫描；
- 取 `"name"`、`"type"`、`"dict_type"`、`"is_cell"` 四个字段；
- 只有 `is_cell=false` 且非 `mdltrpc.bin` 的条目进 config_dict。

这样换版本/加减文件不会漏。`dict_type` 目前只作为条目字段传给引擎，
是否参与 label 语义在 S06c 继续查。

## kind 映射

`loaded[].kind` 来自实测的 `DictManager::Add` 打点：

| type | 文件 | kind |
|---|---|---|
| 0x10000 | bwcnmac.bin | 0 |
| 0x10001 | bwcnenmac.bin | 1 |
| 0x10002 | bccn.bin | 2（BitVecReversePinyinDict） |
| 0x1000a | bwcjpmac_jianpin.bin | 10 |
| 0x10056 | ckvdmac.bin | 86 |
| 0x10059 | editpinyin.bin | 89 |

其余（md、mdltrpc、nlrgpt2、prism_v2、mpd_e2e、decgnr、swbd* 等）是模型/
参数资源，统一报 `"model"`。

## 两个运行时前提

### libc++16

引擎用 macOS libc++ 16 编译，宿主必须链接同版本 ABI（`~/.local/opt/llvm16`）。
libc++ 22 的 `std::__thread_struct` pimpl 布局不同，线程退出时会 double free 或
踩 NULL mutex。Makefile 已固定 `-L$(LLVM16_LIBDIR) -Wl,-rpath,... -lc++ -lc++abi`。

### TLV thunk 的寄存器约定

Darwin 的 `__tlv_bootstrap` 是“只改 rax”的桩：inline 机器码会把 `rcx` 等
caller-saved 寄存器活过 thunk 调用（实测 `0x10121179e` 的
`add 0x48(%rcx),%rdi`）。宿主 C 实现必须保存/恢复
`rcx/rdx/rsi/rdi/r8/r9/r10/r11`，否则会把 C 里的循环变量当指针。
`src/shim/data.c` 现在用 naked 汇编包装 `wshim_tlv_bootstrap`，调
`wtype_tlv_bootstrap_impl` 后原样恢复；TLV 块本身按线程隔离（同一线程同 key
共享一块）。

## 已知问题

- `dicts` 在 config_dict 之后不 `munmap`：引擎的 async worker 线程还在跑，
  提前解除映射会在 strace 下稳定触发 SIGSEGV；进程直接 `_exit` 交给内核回收。
- `mdltrpc.bin` 装载会挂起（threadpool/deferred 路径），暂不纳入 S06b。
- `cell_dict.*.zh` 需要 `wxime_add_cell_dict` 的 cell 类别（0..4），
  与 `dict_type` 不是一回事，留给 S06c。