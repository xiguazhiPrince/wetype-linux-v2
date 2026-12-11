# 09 本地常用语与剪贴板历史

S09 在宿主里加入两个**纯本地**数据能力，并通过 CLI 与 S07 的 ndjson 协议暴露。
数据只落在用户目录，不上传、不依赖引擎；宿主启动时一次性读入内存。

## 1. 数据目录

```
$WETYPE_HOME/phrases.jsonl      常用语
$WETYPE_HOME/clipboard.jsonl    剪贴板历史
```

`$WETYPE_HOME` 按以下顺序解析（`src/store/store.c: wstore_home`）：

1. 环境变量 `WETYPE_HOME`（非空）—— 完全按给定路径；
2. `$XDG_DATA_HOME/wetype-linux`（`XDG_DATA_HOME` 为绝对路径时）；
3. `$HOME/.local/share/wetype-linux`；
4. 都没有时回退 `/tmp/wetype-linux-<uid>`。

第 2 条沿用引擎目录（`wtype_default_engine_dir`）的既有约定。目录不存在时由
`wstore_open` 自动创建（`0775`），文件只在首次写入时出现。

## 2. 常用语 `phrases.jsonl`

一行一条：

```json
{"trigger":"dz","text":"我的地址是北京市","updated":1700000000}
```

| 字段 | 语义 |
|---|---|
| `trigger` | 1–16 字节可打印 ASCII（`0x20..0x7e`）；大小写不敏感，存储保留最近一次写入的原样大小写 |
| `text` | UTF-8，最长 4096 字节（空串允许） |
| `updated` | 写入时的 Unix 秒；覆盖写会刷新 |

- 同一 trigger（大小写不敏感）只保留一条：后写覆盖先写，位置不变，`updated` 刷新。
- 上限 2000 条；超出时淘汰 `updated` 最小的那条（并发的同一秒写入按文件内先后
  决定，先写入者先淘汰）。
- `phrase list` 按文件/内存中的顺序输出（不是按 `updated` 排序）。

## 3. 剪贴板 `clipboard.jsonl`

一行一条：

```json
{"text":"hello","updated":1700000000,"hash":"2cf24dba5fb0a30e"}
```

- `hash` = `text` 的 SHA-256 摘要的前 **16 个十六进制字符**（8 字节），小写。
  实现里 SHA-256 是自带的（`src/store/sha256.c`），不引第三方库。
- 去重按 `hash`：重复内容只保留一条，且**移到最前面**并刷新 `updated`。
  文件里的 `hash` 在读取时会重新计算，不信任手改的值。
- 列表顺序：最新在前。`clip list` / `clip_get` 的索引都是 1 基。
- 上限 500 条；超出时淘汰列表尾部（最旧）。
- 单条最长 65536 字节；超长在写入前直接丢弃：CLI 退出 3，IPC 返回
  `{"ok":false,...,"error":"text too long"}`，不会产生半条记录。
- 只存文本，不存图片。

## 4. 持久化与并发

- 每次写操作都重写整个 JSONL 文件：先写同目录的 `<file>.tmp.<pid>`（`0600`），
  `fflush` + `fsync` 后 `rename` 覆盖正式文件。rename 是原子的，读者不会看到
  半截文件。
- 读取在进程启动时做一次；无法解析的行跳过并打 `WARN`，其余行照常加载。
- 进程内串行（CLI 一次性进程；宿主事件循环单线程），不加文件锁。
- 两个进程同时写同一文件时接受**最后写入者胜**；上面的临时文件名带 pid，
  两个进程不会互相覆盖临时文件。极端情况下可能丢掉另一次并发写入，但文件
  始终是完整合法的 JSONL。

## 5. CLI 契约

```
wetype phrase add <trigger> <text>
wetype phrase list [--json]
wetype phrase remove <trigger>
wetype clip add [<text>]        # 省略时从 stdin 读
wetype clip list [--json] [--limit N]
wetype clip get <index>         # 1 基
wetype clip clear
```

退出码：

| 码 | 含义 |
|---|---|
| 0 | 成功 |
| 2 | 用法错误（缺/多参数、未知选项、`--limit` 非正整数等） |
| 3 | 非法 trigger、文本超长、`clip get` 索引越界、stdin 含 NUL |
| 9 | 数据目录/文件读写失败（沿用既有 `WERR_RESULT`） |

细节：

- `--json` 成功时输出 `{"ok":true,...}`。`phrase list --json` 输出
  `{"ok":true,"phrases":[{"trigger":...,"text":...,"updated":...}]}`；
  `clip list --json` 输出
  `{"ok":true,"items":[{"index":1,"text":...,"updated":...}]}`。
- `clip add` 从 stdin 读取时，会剥掉末尾的**一个** `\n`（若是 CRLF 再剥 `\r`）；
  其余字节原样保存。stdin 里出现 NUL 一律拒绝。
- 文本以 `-` 开头时可用 `--` 分隔，例如 `wetype phrase add ok -- -5度`。
- `phrase remove` 对不存在的 trigger 幂等成功（普通输出 `not found`，
  `--json` 输出 `removed:false`），退出 0。
- 人读输出：`phrase list` 每行 `trigger<TAB>text`；`clip list` 每行
  `index<TAB>text`；`clip get` 原样打印文本 + 换行；`clip clear` 打印
  `cleared N`。

## 6. 宿主 ndjson 协议扩展（向后兼容）

新增 op，全部返回带 `"ok"` 的 JSON 对象：

| op | 请求字段 | 成功响应 |
|---|---|---|
| `phrase_add` | `trigger`,`text` | `{"ok":true,"op":"phrase_add"}` |
| `phrase_list` | — | `{"ok":true,"op":"phrase_list","phrases":[...]}` |
| `phrase_remove` | `trigger` | `{"ok":true,"op":"phrase_remove","removed":bool}` |
| `clip_add` | `text` | `{"ok":true,"op":"clip_add"}` |
| `clip_list` | `limit`（可选，正整数） | `{"ok":true,"op":"clip_list","items":[...]}` |
| `clip_get` | `index`（1 基） | `{"ok":true,"op":"clip_get","index":N,"text":...}` |
| `clip_clear` | — | `{"ok":true,"op":"clip_clear"}` |

错误响应与其他 op 一致：
`{"ok":false,"op":"<op>","error":"bad json|field too long|invalid trigger or text|text too long|bad index|bad limit|store write failed|..."}`，
连接保持、宿主不退出。

协议层的容量：

- 单行请求缓冲 512 KiB（`clip_add` 的 65536 字节文本即使全被 JSON 转义成
  `\u00XX` 也放得下）；超长返回 `request too large` 并断开该连接。
- `text` 字段解码后最长 65536 字节，`trigger` 16 字节；超出返回
  `field too long`。
- 响应按实际内容动态生成（`open_memstream`），不设固定上限；
  `clip_list` 最多 500 条。

## 7. 候选注入

`key` 请求处理完后，宿主检查自己维护的预编辑串：

- 若它与某条常用语的 `trigger` **大小写不敏感地完全相等**（不是前缀），
  就在该会话候选列表**最前面**插入
  `{"index":1,"text":"<短语>","source":"phrase"}`，其余候选依次后移；
- 只注入一项；若候选已满 32 条，丢弃最后一条腾位置；
- 未命中时不注入，不改变引擎候选；
- 剪贴板历史**不**注入候选（留到 S11 设置界面浏览）。

`select` 仍按 1 基 `index` 工作。选中的是常用语时，宿主不调用引擎的
`select_candidate`（它没有引擎候选 id），而是：

1. 把短语文本作为 `committed` 返回并记录；
2. 调 `wxime_session_reset` 清掉引擎里的组合状态；
3. 清空预编辑串与候选列表。

这样选完常用语后继续输入是干净的新组合。

## 8. 缓存语义与已知限制

- 宿主在启动时把两个 JSONL 读入内存（规格要求），之后只通过 IPC 读写。
  因此**用 CLI 修改数据后，正在运行的宿主看不到**，直到宿主重启；想让运行中的
  宿主感知，应走 `phrase_*` / `clip_*` IPC。
- S08 的 IPC 客户端（`src/client/`）候选/上屏文本缓冲是 256 字节
  （`WCLIENT_TEXT_CAP`）。宿主协议本身支持完整 4096 字节短语，但经 fcitx5
  显示/上屏的长短语（>255 字节）会被客户端截断；这属于 S08 客户端的限制，
  待前端阶段统一放宽。
- 剪贴板没有候选注入，也没有自动监听系统剪贴板；本阶段只做数据层与手动 `clip add`。
- 常用语 trigger 允许包含空格（`0x20` 属于可打印 ASCII），但宿主只接受
  可打印 ASCII 按键，实际能否触发取决于输入路径是否把空格转给引擎。

## 9. 代码位置

```
src/store/sha256.{h,c}   自带 SHA-256
src/store/store.{h,c}    JSONL 读写、校验、上限/淘汰、原子写
src/host/engine.c        宿主启动加载、key 后注入、select 常用语分支
src/host/protocol.{h,c}  请求字段（text/trigger/limit）与 JSON 输出
src/host/server.c        新 op 分发、动态响应、512 KiB 请求缓冲
cli/main.c               phrase / clip 子命令
Makefile                 新源文件
```
