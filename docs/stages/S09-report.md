# S09 交付报告：本地常用语与剪贴板历史

## 状态

**PASS**：`bash tests/accept/S09.sh` 输出 `S09 PASS`；`make check` 保持
S01–S08（含 S06b/S06c）全绿。

## 交付

| 文件 | 职责 |
|---|---|
| `src/store/sha256.{h,c}` | 自写最小 SHA-256（无第三方库），输出 64 位十六进制供取前 16 位 |
| `src/store/store.{h,c}` | 数据层：`WETYPE_HOME` 解析、JSONL 读写/校验、大小写不敏感去重、2000/500 条上限与淘汰、临时文件 + rename 原子写 |
| `src/host/engine.c` | 宿主启动时 `wstore_open` 加载；`key` 处理完按预编辑串注入短语候选；`select` 命中短语时直接上屏并 reset 引擎 |
| `src/host/host.h` | 引擎持有 `wstore`；候选/上屏文本上限提到 4096 字节；候选带 `from_phrase` 标记 |
| `src/host/protocol.{h,c}` | 请求新增 `trigger`/`limit`/`too_large` 字段；`text` 上限 65536；JSON 字符串写出支持 UTF-8/转义；解析支持 `\uXXXX`（含代理对） |
| `src/host/server.c` | 7 个新 op 的分发；响应改为 `open_memstream` 动态生成（支持大文本）；请求缓冲 512 KiB（堆上分配）；超长请求报错并断开 |
| `cli/main.c` | `phrase add/list/remove`、`clip add/list/get/clear` 子命令与退出码约定；stdin 读取与末尾换行剥离 |
| `Makefile` | 增加 `src/store/{sha256,store}.c` |
| `docs/09-phrases.md` | 数据格式、CLI/IPC 契约、注入语义、并发与已知限制 |
| `docs/stages/S09-report.md` | 本文件 |

未改动 `tests/accept/**`、`scripts/check.sh`、`tests/accept/ACTIVE`、
`docs/stages/S09.md`；未执行 `git commit`；未联网；未新增第三方依赖；
未重启/替换用户正在运行的 fcitx5。

## 验证

### 固定验收

```
$ make clean && make -s wetype        # rc=0（8 条警告均为既有代码）
$ bash tests/accept/S09.sh
ok   构建成功
ok   phrase add 覆盖同一 trigger，list 正确
ok   非法 trigger 被拒绝，remove 正常
ok   clip 去重与 --limit 正确
ok   clip get 按 1 基索引正确
ok   数据在新进程中持久化
ok   宿主协议与候选注入正确
ok   宿主协议与候选注入正确
ok   无网络系统调用（AF_UNIX 监听除外）
S09 PASS
```

### 全量回归

```
$ make check
S01 PASS
S02 PASS
S03 PASS
S04 PASS
S05 PASS
S06 PASS
S06b PASS
S06c PASS
S07 PASS
S08 PASS
check.sh: OK
```

### 额外自测（不属于验收脚本）

- 边界：16/17 字节 trigger、4096/4097 字节常用语文本、65536/65537 字节剪贴板
  文本；CLI 与 IPC 两条路径都验证了拒绝/接受与数据不落盘。
- 转义：文本含 `"`、`\`、换行、制表、中文时 JSONL 与 IPC 往返一致
  （Python `json.loads` 校验文件；IPC 用 `json.dumps` 的 `\uXXXX` 形式发送并还原）。
- 大小写：`AbC` 覆盖 `abc` 只保留一条；trigger 为 `XY` 时输入 `xy` 注入并上屏
  成功，上屏后继续按键预编辑串从空开始。
- 并发：10 个并行 `phrase add` 后文件仍是合法 JSONL、无重复 trigger
  （最后写入者胜，符合规格）。
- 幂等：`phrase remove` 不存在的 trigger 返回成功（CLI 输出 `not found`，
  IPC `removed:false`）。
- 内存安全：用 ASAN + UBSAN + LeakSanitizer 单独编译 `store.c/sha256.c` 与
  `protocol.c` 跑边界 harness，无越界、无泄漏（2000 条淘汰、500 条淘汰、
  64 KiB 控制字符、代理对解析均覆盖）；另用随机字节串对两个 JSON 解析器做
  fuzz（protocol 30 万次、store 300 轮随机 JSONL），并对截断的 `\u` 转义
  （`\u` / `\u12` / `\uD800` / `\uD800\uDC0`）做定点检查——修掉了“读取
  字符串末尾不足 4 位十六进制时可能越界读”的问题。
- 完整链路：4096 字节短语经 `phrase_add` → `key` 命中 → 候选首项 4096 字节 →
  `select 1` 上屏 4096 字节，全部一致；S08 的 C 客户端库（`src/client/`）
  实测能把注入的中文短语作为首候选并提交成功。
- 数据目录：`WETYPE_HOME`、`XDG_DATA_HOME`、`HOME` 三种解析路径实测生效。

## 规格含糊处的解释

1. **`$WETYPE_HOME` 的“既有约定”**：仓库此前没有这个名字的实现；既有代码
   （`wtype_default_engine_dir`）优先 `XDG_DATA_HOME`。故解析顺序定为
   `WETYPE_HOME` → `$XDG_DATA_HOME/wetype-linux` → `$HOME/.local/share/wetype-linux`
   → `/tmp/wetype-linux-<uid>`。
2. **“可打印 ASCII”**：取 `0x20..0x7e`（含空格），排除控制字符与非 ASCII。
   trigger 的长度按字节计，1–16。
3. **大小写不敏感的范围**：同一性判断（覆盖、删除、注入匹配）都忽略大小写；
   但存储保留**最近一次写入**的大小写（`AbC` 后写 `abc`，列表里是 `abc`）。
4. **剪贴板去重时机**：写入时先按内容重算 SHA-256，命中则把旧条目删除、
   新条目插到表头并刷新 `updated`；读取文件时也按重算的 hash 去重（同内容只留
   第一行）。`hash` 字段读取时不信任、不校验。
5. **“前 16 位十六进制”**：理解为 SHA-256 十六进制串的前 16 个字符（8 字节），
   例如 `clip-one` → `0f7018bd82dd2f33`，与 `sha256sum` 前 16 位一致。
6. **stdin 末尾换行**：`clip add`（无参数）读 stdin 时剥掉末尾一个 `\n`；
   若是 CRLF 再剥 `\r`；其余字节（包括中间换行）原样保存。
7. **超长/非法输入的退出码**：规格只写了“trigger 非法或文本超长 → 3”；
   对剪贴板超长、`clip get` 索引越界、stdin 含 NUL 也统一用 3（非法输入）。
   数据目录/磁盘错误用 9（沿用 `WERR_RESULT`）。
8. **`phrase remove` 不存在的 trigger**：规格未定义。选择幂等成功（CLI 0，
   IPC `ok:true, removed:false`），与 `clip clear` 对空列表的处理一致。
9. **IPC 新 op 的错误响应**：规格表格写“全部返回 `{"ok":true,...}`”，但同时要求
   非法 trigger/超长文本要被拒绝。解释为：**合法请求**的成功响应为
   `{"ok":true,...}`，非法参数返回 `{"ok":false,"op":...,"error":...}`
   且连接保持。
10. **候选满 32 条时的注入**：插入短语后最多保留 32 条，丢弃原列表最后一条；
    正常输入很少触发这个上限。
11. **宿主缓存**：严格按规格“读取在启动时一次性加载进内存”。副作用是 CLI 与
    运行中的宿主不共享内存视图（CLI 改完要重启宿主）；文档已注明。运行中的
    修改应走 IPC。
12. **列表顺序**：常用语按加载/插入顺序；剪贴板按新→旧（去重条目前移），
    与 `--limit`、1 基索引配合。

## 发现的规格/验收脚本问题

没有阻塞性问题（验收脚本未改动）。以下两点供 lead 参考：

1. `tests/accept/S09.sh` 第 50 行用 `printf 'clip-one'`（无换行）测 stdin，
   因此**没有**真正断言 stdin 末尾换行的处理；实现按第 6 条自行决定并记录。
   若希望把该行为固定下来，建议后续补一条带换行的断言。
2. 脚本只设置 `HOME`，未清理/固定 `XDG_DATA_HOME`。实现遵循既有约定优先
   `XDG_DATA_HOME`，因此在本机 `XDG_DATA_HOME` 已导出时，测试数据会落到
   `$XDG_DATA_HOME/wetype-linux` 而不是临时 HOME（本机该变量未设置，验收通过的
   即临时 HOME 路径）。这不是脚本错误，但会影响测试隔离性；如果 lead 希望
   测试完全限制在临时 HOME 内，建议脚本显式 `unset XDG_DATA_HOME` 或设
   `WETYPE_HOME=$HOME/.local/share/wetype-linux`。按规则我没有改脚本。
3. 规格未定义 `clip get` 越界、`phrase remove` 缺失、磁盘错误的行为与退出码，
   已按上文第 7/8 条实现并在 `docs/09-phrases.md` 写明。

## 遗留

- S08 客户端 `WCLIENT_TEXT_CAP=256`，经 fcitx5 显示/上屏超过 255 字节的短语会被
  截断；宿主协议本身支持完整 4096 字节。留给前端/设置界面阶段统一放宽。
- 剪贴板历史不注入候选、不自动监听系统剪贴板（规格如此，S11 做浏览界面）。
- 常用语/剪贴板尚无 fcitx5 UI 入口，当前通过 CLI 与 IPC 管理。
