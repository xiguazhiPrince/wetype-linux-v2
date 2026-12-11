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
    /*
     * 触发信号时的通用寄存器快照。S05 的初始化崩溃需要按“哪个字段被当成
     * 指针解引用”定位，只有 pc 不够用。
     */
    uint64_t rax;
    uint64_t rbx;
    uint64_t rcx;
    uint64_t rdx;
    uint64_t rsi;
    uint64_t rdi;
    uint64_t rbp;
    uint64_t rsp;
    uint64_t r8;
    uint64_t r9;
    uint64_t r10;
    uint64_t r11;
    uint64_t r12;
    uint64_t r13;
    uint64_t r14;
    uint64_t r15;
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

/*
 * 在同一个信号保护窗口里执行 `int (*)(void *)`，把返回值写入 *out_ret。
 * 返回 WERR_OK 表示调用正常返回；WERR_CALL 表示触发信号（细节见
 * wcall_last_fault）。用于 `wxime_initialize(config)` 这类
 * “一个指针参数、返回值是 int/void” 的入口。
 */
int wcall_int_arg(uint64_t address, void *arg, int *out_ret);

/*
 * 通用整数参数调用：按 System V AMD64 约定传 nargs 个 64 位整数
 * （0..9 个；第 7 个起走栈参数），返回值写 *out_rax。
 *
 * 用于 `wxime_create_session`（1 参）、`wxime_process_input`（5 参）、
 * `wxime_select_candidate`（9 参）这类宿主没有 C 原型可用的官方入口。
 * 宿主只执行 x86_64 切片，因此这里不做跨架构抽象。
 *
 * 返回 WERR_OK / WERR_INPUT / WERR_CALL（信号细节见 wcall_last_fault）。
 */
#define WCALL_MAX_ARGS 12
int wcall_multi(uint64_t address, int nargs, const uint64_t *args,
                uint64_t *out_rax);

const wcall_fault *wcall_last_fault(void);

/*
 * 从 address 开始连续可读的字节数（查 /proc/self/maps），上限 limit。
 * 返回 0 表示 address 不在任何可读映射里。无法读取 maps 时返回 limit，
 * 由信号保护兜底。
 */
size_t wcall_readable_span(uintptr_t address, size_t limit);

#endif /* WETYPE_ENGINE_CALL_H */
