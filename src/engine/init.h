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

/*
 * 默认引擎目录：$XDG_DATA_HOME/wetype-linux/engine，
 * 缺省回退 $HOME/.local/share/wetype-linux/engine，再回退
 * /tmp/wetype-linux-<uid>/engine。目录不存在时由官方 initialize 自己创建。
 */
bool wengine_default_engine_path(char *out, size_t out_size);

#endif /* WETYPE_ENGINE_INIT_H */