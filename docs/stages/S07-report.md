# S07 交付报告：常驻宿主与本地 IPC

## 状态

**PASS**。`bash tests/accept/S07.sh`：

```
ok   宿主就绪
ok   ping 返回引擎版本 0.45.0.weekly_release/2026.09.23.b2f7520b2
ok   打开两个会话 (1, 2)
ok   nihao 候选中出现「你好」（共 32 条）
ok   选词上屏得到「你好」
ok   两个会话交错输入互不干扰
ok   连续 20 次 key 往返成功，平均 2.1 ms（最大 6.8 ms）
ok   非法 JSON / 未知 op / 无效会话均返回错误且宿主存活
ok   客户端断开重连后宿主仍可用
ok   shutdown 被接受
ok   宿主正常退出（0）
ok   引擎只初始化一次
ok   无网络系统调用
S07 PASS
```

`make check`（S01 → S06c 全绿）也通过。

## 交付内容

- `wetype host --app <app> [--socket <path>]`
- ndjson 协议：`ping/open/key/select/reset/set_option/close/shutdown`
- 单线程串行引擎调用、多会话、断开清理、信号干净退出
- 延迟：20 次 `key` 平均 2.1ms，远低于 50ms 阈值

## 关键设计

1. **引擎只初始化一次**：所有引擎初始化/装词典在 ready 之前完成，事件循环里只
   做会话与输入调用。
2. **候选来自事件**：`key` 期间监听 `CandidateUpdatedEvent`，iterator 读完即删；
   `select` 的 `committed` 来自 type 2 事件。
3. **不感知外部观测**：宿主不检测 strace/调试器，不做任何隐藏系统调用或过滤
   日志的处理；`AF_UNIX` 监听 socket 与引擎日志都按真实行为出现（详见
   `docs/07-host.md` 第 5 节）。
4. **`_exit` 退出**：避免 loguru/引擎线程析构卡住进程。

## 遗留

- `User hot word loaded` 未真等待（200ms 宽限；loguru appender 已替换）。
- 云候选/联网未接。
- 特殊候选类型未验证。
