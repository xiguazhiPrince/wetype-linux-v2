#ifndef WETYPE_ENGINE_CALL_H
#define WETYPE_ENGINE_CALL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "macho/macho.h"

/* 返回值上限（字节，不含结尾 NUL）。 */
#define WCALL_MAX_RESULT 256

/* 十六进制预览保留的字节数。 */
#define WCALL_PREVIEW 32

typedef struct {
    uint64_t function;          /* 被调用的绝对地址 */
    uint64_t result;            /* 官方函数的返回值（可能是非法地址） */
    char text[WCALL_MAX_RESULT + 1];
    size_t length;              /* 成功时的字符串长度，失败时为观测到的长度 */
    bool valid;                 /* 长度与可打印性都通过 */
    const char *invalid;        /* valid=false 时的原因，静态字符串 */
    uint8_t preview[WCALL_PREVIEW];
    size_t preview_length;
} wcall_result;

/* 最近一次被捕获的致命信号；sig=0 表示没有。 */
typedef struct {
    int sig;
    uint64_t addr;
    uint64_t pc;
    bool during_call;           /* true=函数执行中，false=读取返回值时 */
} wcall_fault;

/*
 * 在信号保护（SIGSEGV/SIGBUS/SIGILL + sigsetjmp）下执行 address 处的机器码，
 * 约定签名是 `const char *(*)(void)`，然后读取并校验返回的 C 字符串。
 *
 * 返回：
 *   WERR_OK      成功，out->text 是校验过的字符串；
 *   WERR_CALL    调用或读数期间触发了信号（细节见 wcall_last_fault）;
 *   WERR_RESULT  返回值为 NULL / 不可读 / 长度不在 1..256 / 含不可打印字节。
 *
 * 必须由调用方保证 address 已完成 rebase/bind 且映像仍然映射。
 */
int wcall_cstring(uint64_t address, wcall_result *out);

const wcall_fault *wcall_last_fault(void);

/*
 * 从 address 开始连续可读的字节数（查 /proc/self/maps），上限 limit。
 * 返回 0 表示 address 不在任何可读映射里。无法读取 maps 时返回 limit，
 * 由信号保护兜底。
 */
size_t wcall_readable_span(uintptr_t address, size_t limit);

#endif /* WETYPE_ENGINE_CALL_H */