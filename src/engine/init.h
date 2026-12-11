#ifndef WETYPE_ENGINE_INIT_H
#define WETYPE_ENGINE_INIT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "macho/macho.h"

/*
 * wxime_initialize 的调用结果。
 *
 * 官方函数实际是 void：反汇编结尾是
 *   mov  ___stack_chk_guard(%rip),%rax
 *   mov  (%rax),%rax
 *   cmp  -0x28(%rbp),%rax
 *   jne  __stack_chk_fail
 *   ... ret
 * 返回时 %rax 里是 canary，调用方（0x1002b5e55）也没有读取它。所以本阶段
 * 把“正常返回到达 ret”定义为成功，ret 恒为 0；raw_ret 仅用于诊断记录。
 */
typedef struct {
    int ret;          /* 对外语义：0 = 初始化成功 */
    int raw_ret;      /* 机器码返回瞬间的 %eax（void 函数，仅供诊断） */
    uint64_t address; /* 实际调用地址 */
    char engine_path[4096];
} wengine_init_result;

/*
 * 查找 _wxime_initialize、构造默认配置、在信号保护下调用。
 * 返回 WERR_OK / WERR_INPUT（找不到符号或参数非法）/ WERR_CALL（崩溃）。
 * 崩溃细节由 wcall_last_fault() 提供。
 */
int wengine_initialize(const wmacho *macho, const char *engine_path,
                       wengine_init_result *out);

/* 最近一次 wengine_initialize 使用的 _wxime_config 地址（诊断用）。 */
const void *wengine_last_config(void);

/*
 * 官方 initialize 会把 config+0x88 处保存的指针装进引擎的“致命错误
 * 回调”槽（0x10273f680）；错误路径直接 `call *槽`，所以该值必须是一个
 * `void (*)(const char *, int)` 代码地址。缺省是 NULL，出错时会跳到 0。
 *
 * 宿主用这个入口装自己的诊断回调（打印消息后以退出码 9 结束），
 * 目的只是把官方异常的消息露出来，不改变成功路径。
 * 传 NULL 恢复缺省。
 */
void wengine_set_fatal_handler(void (*handler)(const char *message,
                                               int length));

/*
 * 默认引擎目录：$XDG_DATA_HOME/wetype-linux/engine，
 * 缺省回退 $HOME/.local/share/wetype-linux/engine，再回退
 * /tmp/wetype-linux-<uid>/engine。目录不存在时由官方 initialize 自己创建。
 */
bool wengine_default_engine_path(char *out, size_t out_size);

/*
 * __mod_init_func 的执行统计，供 runtime-report 用。
 * mode 为 "safe"（默认只跑安全清单）或 "all"（WETYPE_CTOR_ALL=1）。
 * executed 是实际尝试的 ctor 数，skipped 是陷阱/信号/超时/显式跳过之和。
 */
const char *wengine_ctors_mode(void);
size_t wengine_ctors_executed(void);
size_t wengine_ctors_skipped(void);

#endif /* WETYPE_ENGINE_INIT_H */
