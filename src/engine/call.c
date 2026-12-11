#include "engine/call.h"

#include "common/log.h"

#include <errno.h>
#include <inttypes.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/ucontext.h>
#include <ucontext.h>

/*
 * 调用官方机器码时，任何一条指令都可能踩空：野指针、缺失的静态初始化、
 * 没补上的垫片。这里用一个 sigsetjmp 保护窗口把 SIGSEGV/SIGBUS/SIGILL
 * 转成普通返回值，让 CLI 能打印 SIGNAL 行并以退出码 8 结束，而不是让
 * 进程带着半截输出直接死掉。
 */
static sigjmp_buf g_return_point;
static volatile sig_atomic_t g_guard_active;
static volatile sig_atomic_t g_inside_call;
static wcall_fault g_fault;

/* 备用信号栈：被调函数把栈踩穿时，处理器仍然有栈可用。 */
#define WGUARD_ALT_STACK_SIZE (64u * 1024u)

typedef struct {
    struct sigaction previous[3];
    bool handler_saved[3];
    stack_t previous_stack;
    bool stack_saved;
    void *alt_stack;
    size_t alt_stack_size;
} wguard;

static const int wguard_signals[3] = { SIGSEGV, SIGBUS, SIGILL };

const wcall_fault *wcall_last_fault(void)
{
    return &g_fault;
}

static void wguard_handler(int sig, siginfo_t *info, void *context)
{
    if (!g_guard_active) {
        /*
         * 保护窗口之外：恢复默认动作再重新抛出，保持进程原本的崩溃语义。
         */
        struct sigaction action;

        memset(&action, 0, sizeof(action));
        action.sa_handler = SIG_DFL;
        sigemptyset(&action.sa_mask);
        (void)sigaction(sig, &action, NULL);
        (void)raise(sig);
        return;
    }

    g_fault.sig = sig;
    g_fault.addr = (uint64_t)(uintptr_t)(info != NULL ? info->si_addr : NULL);
    g_fault.pc = 0;
    g_fault.during_call = g_inside_call != 0;
#if defined(__x86_64__)
    if (context != NULL) {
        const ucontext_t *uc = (const ucontext_t *)context;

        g_fault.pc = (uint64_t)uc->uc_mcontext.gregs[REG_RIP];
        g_fault.rax = (uint64_t)uc->uc_mcontext.gregs[REG_RAX];
        g_fault.rbx = (uint64_t)uc->uc_mcontext.gregs[REG_RBX];
        g_fault.rcx = (uint64_t)uc->uc_mcontext.gregs[REG_RCX];
        g_fault.rdx = (uint64_t)uc->uc_mcontext.gregs[REG_RDX];
        g_fault.rsi = (uint64_t)uc->uc_mcontext.gregs[REG_RSI];
        g_fault.rdi = (uint64_t)uc->uc_mcontext.gregs[REG_RDI];
        g_fault.rbp = (uint64_t)uc->uc_mcontext.gregs[REG_RBP];
        g_fault.rsp = (uint64_t)uc->uc_mcontext.gregs[REG_RSP];
        g_fault.r8 = (uint64_t)uc->uc_mcontext.gregs[REG_R8];
        g_fault.r9 = (uint64_t)uc->uc_mcontext.gregs[REG_R9];
        g_fault.r10 = (uint64_t)uc->uc_mcontext.gregs[REG_R10];
        g_fault.r11 = (uint64_t)uc->uc_mcontext.gregs[REG_R11];
        g_fault.r12 = (uint64_t)uc->uc_mcontext.gregs[REG_R12];
        g_fault.r13 = (uint64_t)uc->uc_mcontext.gregs[REG_R13];
        g_fault.r14 = (uint64_t)uc->uc_mcontext.gregs[REG_R14];
        g_fault.r15 = (uint64_t)uc->uc_mcontext.gregs[REG_R15];
    }
#endif
    (void)context;
    g_guard_active = 0;
    siglongjmp(g_return_point, 1);
}

static void wguard_restore(wguard *guard)
{
    size_t i;

    for (i = 0; i < 3; i++) {
        if (guard->handler_saved[i]) {
            (void)sigaction(wguard_signals[i], &guard->previous[i], NULL);
            guard->handler_saved[i] = false;
        }
    }
    if (guard->stack_saved) {
        (void)sigaltstack(&guard->previous_stack, NULL);
        guard->stack_saved = false;
    }
    if (guard->alt_stack != NULL) {
        (void)munmap(guard->alt_stack, guard->alt_stack_size);
        guard->alt_stack = NULL;
    }
}

static int wguard_install(wguard *guard)
{
    struct sigaction action;
    stack_t current;
    size_t i;

    memset(guard, 0, sizeof(*guard));
    memset(&current, 0, sizeof(current));

    if (sigaltstack(NULL, &current) == 0 && (current.ss_flags & SS_DISABLE)) {
        guard->alt_stack = mmap(NULL, WGUARD_ALT_STACK_SIZE,
                                PROT_READ | PROT_WRITE,
                                MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (guard->alt_stack == MAP_FAILED) {
            int saved = errno;

            guard->alt_stack = NULL;
            wlog_verbose("phase=guard syscall=mmap size=%u errno=%d"
                         " detail=\"%s\"; continuing without altstack",
                         WGUARD_ALT_STACK_SIZE, saved, strerror(saved));
        } else {
            stack_t alternate;

            guard->alt_stack_size = WGUARD_ALT_STACK_SIZE;
            memset(&alternate, 0, sizeof(alternate));
            alternate.ss_sp = guard->alt_stack;
            alternate.ss_size = guard->alt_stack_size;
            alternate.ss_flags = 0;
            if (sigaltstack(&alternate, &guard->previous_stack) == 0) {
                guard->stack_saved = true;
            } else {
                int saved = errno;

                wlog_verbose("phase=guard syscall=sigaltstack errno=%d"
                             " detail=\"%s\"", saved, strerror(saved));
                (void)munmap(guard->alt_stack, guard->alt_stack_size);
                guard->alt_stack = NULL;
            }
        }
    }

    memset(&action, 0, sizeof(action));
    action.sa_sigaction = wguard_handler;
    action.sa_flags = SA_SIGINFO | SA_ONSTACK;
    sigemptyset(&action.sa_mask);
    for (i = 0; i < 3; i++) {
        if (sigaction(wguard_signals[i], &action, &guard->previous[i]) != 0) {
            int saved = errno;

            wlog_error("phase=guard syscall=sigaction sig=%d errno=%d"
                       " detail=\"%s\"", wguard_signals[i], saved,
                       strerror(saved));
            wguard_restore(guard);
            return -1;
        }
        guard->handler_saved[i] = true;
    }
    return 0;
}

size_t wcall_readable_span(uintptr_t address, size_t limit)
{
    FILE *fp;
    char *line = NULL;
    size_t capacity = 0;
    size_t span = 0;

    if (limit == 0) {
        return 0;
    }
    fp = fopen("/proc/self/maps", "r");
    if (fp == NULL) {
        int saved = errno;

        wlog_verbose("phase=result file=\"/proc/self/maps\" errno=%d"
                     " detail=\"%s\"; assuming readable", saved,
                     strerror(saved));
        return limit;
    }
    while (getline(&line, &capacity, fp) >= 0) {
        uint64_t start = 0;
        uint64_t end = 0;
        char perms[8] = {0};

        if (sscanf(line, "%" SCNx64 "-%" SCNx64 " %7s",
                   &start, &end, perms) != 3) {
            continue;
        }
        if (end <= start || strlen(perms) < 3 || perms[0] != 'r') {
            continue;
        }
        if ((uint64_t)address < start || (uint64_t)address >= end) {
            continue;
        }
        {
            uint64_t available = end - (uint64_t)address;

            span = (available < (uint64_t)limit) ? (size_t)available : limit;
        }
        break;
    }
    free(line);
    (void)fclose(fp);
    return span;
}

/*
 * 逐字节读取返回值。只读 /proc/self/maps 报告可读的那一段，
 * 因此短字符串、页边界和野指针都不会真的去触发缺页异常。
 */
static int wcall_read_result(wcall_result *out)
{
    const unsigned char *bytes = (const unsigned char *)(uintptr_t)out->result;
    size_t span;
    size_t i;
    bool printable = true;

    span = wcall_readable_span((uintptr_t)out->result, WCALL_MAX_RESULT + 1);
    out->preview_length = 0;
    out->length = 0;
    out->text[0] = '\0';
    if (span == 0) {
        out->valid = false;
        out->invalid = "unmapped";
        return WERR_RESULT;
    }

    for (i = 0; i < span; i++) {
        unsigned char c = bytes[i];

        if (out->preview_length < WCALL_PREVIEW) {
            out->preview[out->preview_length++] = c;
        }
        if (c == '\0') {
            out->length = i;
            out->text[i] = '\0';
            if (i == 0) {
                out->valid = false;
                out->invalid = "empty";
                return WERR_RESULT;
            }
            if (!printable) {
                out->valid = false;
                out->invalid = "not-printable";
                return WERR_RESULT;
            }
            out->valid = true;
            out->invalid = NULL;
            return WERR_OK;
        }
        if (c < 0x20 || c > 0x7e) {
            printable = false;
        }
        if (i < WCALL_MAX_RESULT) {
            out->text[i] = (char)c;
        }
    }

    out->length = span;
    if (span > WCALL_MAX_RESULT) {
        out->text[WCALL_MAX_RESULT] = '\0';
        out->valid = false;
        out->invalid = "too-long";
    } else {
        out->text[span] = '\0';
        out->valid = false;
        out->invalid = "unterminated";
    }
    return WERR_RESULT;
}

int wcall_cstring(uint64_t address, wcall_result *out)
{
    wguard guard;
    int rc;

    if (out == NULL) {
        return WERR_INPUT;
    }
    memset(out, 0, sizeof(*out));
    memset(&g_fault, 0, sizeof(g_fault));
    out->function = address;
    g_inside_call = 1;
    g_guard_active = 1;

    if (wguard_install(&guard) != 0) {
        g_guard_active = 0;
        g_inside_call = 0;
        return WERR_CALL;
    }

    if (sigsetjmp(g_return_point, 1) != 0) {
        /* 处理器已经填好 g_fault 并跳回这里。 */
        g_guard_active = 0;
        g_inside_call = 0;
        wguard_restore(&guard);
        wlog_verbose("phase=call signal=%d addr=0x%" PRIx64 " pc=0x%" PRIx64
                     " where=%s", g_fault.sig, g_fault.addr, g_fault.pc,
                     g_fault.during_call ? "call" : "read");
        return WERR_CALL;
    }

    {
        const char *(*function)(void) =
            (const char *(*)(void))(uintptr_t)address;
        const char *result = function();

        out->result = (uint64_t)(uintptr_t)result;
        g_inside_call = 0;
        if (result == NULL) {
            g_guard_active = 0;
            wguard_restore(&guard);
            out->valid = false;
            out->invalid = "null";
            return WERR_RESULT;
        }
        rc = wcall_read_result(out);
    }

    g_guard_active = 0;
    wguard_restore(&guard);
    return rc;
}

int wcall_int_arg(uint64_t address, void *arg, int *out_ret)
{
    wguard guard;

    if (out_ret == NULL) {
        return WERR_INPUT;
    }
    *out_ret = 0;
    memset(&g_fault, 0, sizeof(g_fault));
    g_inside_call = 1;
    g_guard_active = 1;

    if (wguard_install(&guard) != 0) {
        g_guard_active = 0;
        g_inside_call = 0;
        return WERR_CALL;
    }

    if (sigsetjmp(g_return_point, 1) != 0) {
        g_guard_active = 0;
        g_inside_call = 0;
        wguard_restore(&guard);
        wlog_verbose("phase=call signal=%d addr=0x%" PRIx64 " pc=0x%" PRIx64
                     " where=%s", g_fault.sig, g_fault.addr, g_fault.pc,
                     g_fault.during_call ? "call" : "read");
        return WERR_CALL;
    }

    {
        int (*function)(void *) = (int (*)(void *))(uintptr_t)address;

        *out_ret = function(arg);
    }

    g_inside_call = 0;
    g_guard_active = 0;
    wguard_restore(&guard);
    return WERR_OK;
}

/*
 * 按 System V AMD64 传参。官方入口的参数个数不一（1/3/4/5/9 个），
 * 用一个按个数分派的 switch 比手写内联汇编可读，也不会被编译器优化掉
 * 多出来的寄存器传参。
 *
 * 返回值统一按 64 位取：指针型入口（create_session）返回指针，
 * int 型入口只使用低 32 位，调用方自己截断。
 */
int wcall_multi(uint64_t address, int nargs, const uint64_t *args,
                uint64_t *out_rax)
{
    wguard guard;
    uint64_t result = 0;

    if (out_rax == NULL || nargs < 0 || nargs > WCALL_MAX_ARGS) {
        return WERR_INPUT;
    }
    if (args == NULL && nargs > 0) {
        return WERR_INPUT;
    }
    *out_rax = 0;
    memset(&g_fault, 0, sizeof(g_fault));
    g_inside_call = 1;
    g_guard_active = 1;

    if (wguard_install(&guard) != 0) {
        g_guard_active = 0;
        g_inside_call = 0;
        return WERR_CALL;
    }

    if (sigsetjmp(g_return_point, 1) != 0) {
        g_guard_active = 0;
        g_inside_call = 0;
        wguard_restore(&guard);
        wlog_verbose("phase=call signal=%d addr=0x%" PRIx64 " pc=0x%" PRIx64
                     " where=%s", g_fault.sig, g_fault.addr, g_fault.pc,
                     g_fault.during_call ? "call" : "read");
        return WERR_CALL;
    }

    switch (nargs) {
    case 0:
        result = (uint64_t)(uintptr_t)((uint64_t (*)(void))(uintptr_t)address)();
        break;
    case 1:
        result = (uint64_t)(uintptr_t)((uint64_t (*)(uint64_t))(uintptr_t)address)(
            args[0]);
        break;
    case 2:
        result = (uint64_t)(uintptr_t)((uint64_t (*)(uint64_t, uint64_t))
                                       (uintptr_t)address)(args[0], args[1]);
        break;
    case 3:
        result = (uint64_t)(uintptr_t)((uint64_t (*)(uint64_t, uint64_t,
                                                     uint64_t))
                                       (uintptr_t)address)(args[0], args[1],
                                                           args[2]);
        break;
    case 4:
        result = (uint64_t)(uintptr_t)((uint64_t (*)(uint64_t, uint64_t,
                                                     uint64_t, uint64_t))
                                       (uintptr_t)address)(args[0], args[1],
                                                           args[2], args[3]);
        break;
    case 5:
        result = (uint64_t)(uintptr_t)((uint64_t (*)(uint64_t, uint64_t,
                                                     uint64_t, uint64_t,
                                                     uint64_t))
                                       (uintptr_t)address)(args[0], args[1],
                                                           args[2], args[3],
                                                           args[4]);
        break;
    case 6:
        result = (uint64_t)(uintptr_t)((uint64_t (*)(uint64_t, uint64_t,
                                                     uint64_t, uint64_t,
                                                     uint64_t, uint64_t))
                                       (uintptr_t)address)(args[0], args[1],
                                                           args[2], args[3],
                                                           args[4], args[5]);
        break;
    case 7:
        result = (uint64_t)(uintptr_t)((uint64_t (*)(uint64_t, uint64_t,
                                                     uint64_t, uint64_t,
                                                     uint64_t, uint64_t,
                                                     uint64_t))
                                       (uintptr_t)address)(args[0], args[1],
                                                           args[2], args[3],
                                                           args[4], args[5],
                                                           args[6]);
        break;
    case 8:
        result = (uint64_t)(uintptr_t)((uint64_t (*)(uint64_t, uint64_t,
                                                     uint64_t, uint64_t,
                                                     uint64_t, uint64_t,
                                                     uint64_t, uint64_t))
                                       (uintptr_t)address)(args[0], args[1],
                                                           args[2], args[3],
                                                           args[4], args[5],
                                                           args[6], args[7]);
        break;
    case 10:
        result = (uint64_t)(uintptr_t)((uint64_t (*)(uint64_t, uint64_t,
                                                     uint64_t, uint64_t,
                                                     uint64_t, uint64_t,
                                                     uint64_t, uint64_t,
                                                     uint64_t, uint64_t))
                                       (uintptr_t)address)(args[0], args[1],
                                                           args[2], args[3],
                                                           args[4], args[5],
                                                           args[6], args[7],
                                                           args[8], args[9]);
        break;
    case 11:
        result = (uint64_t)(uintptr_t)((uint64_t (*)(uint64_t, uint64_t,
                                                     uint64_t, uint64_t,
                                                     uint64_t, uint64_t,
                                                     uint64_t, uint64_t,
                                                     uint64_t, uint64_t,
                                                     uint64_t))
                                       (uintptr_t)address)(args[0], args[1],
                                                           args[2], args[3],
                                                           args[4], args[5],
                                                           args[6], args[7],
                                                           args[8], args[9],
                                                           args[10]);
        break;
    case 12:
        result = (uint64_t)(uintptr_t)((uint64_t (*)(uint64_t, uint64_t,
                                                     uint64_t, uint64_t,
                                                     uint64_t, uint64_t,
                                                     uint64_t, uint64_t,
                                                     uint64_t, uint64_t,
                                                     uint64_t, uint64_t))
                                       (uintptr_t)address)(args[0], args[1],
                                                           args[2], args[3],
                                                           args[4], args[5],
                                                           args[6], args[7],
                                                           args[8], args[9],
                                                           args[10], args[11]);
        break;
    default:
        result = (uint64_t)(uintptr_t)((uint64_t (*)(uint64_t, uint64_t,
                                                     uint64_t, uint64_t,
                                                     uint64_t, uint64_t,
                                                     uint64_t, uint64_t,
                                                     uint64_t))
                                       (uintptr_t)address)(args[0], args[1],
                                                           args[2], args[3],
                                                           args[4], args[5],
                                                           args[6], args[7],
                                                           args[8]);
        break;
    }

    g_inside_call = 0;
    g_guard_active = 0;
    wguard_restore(&guard);
    *out_rax = result;
    return WERR_OK;
}
