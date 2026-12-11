#include "shim/data.h"

#include "common/log.h"

#include <errno.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <pthread.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <stdarg.h>
#include <netdb.h>
#include <time.h>
#include <unistd.h>

/*
 * 宿主 libc++ 的线程 TSD 清理在引擎线程退出时会拿空 mutex 调
 * pthread_mutex_unlock（libc++ 的 __thread_struct 是给 std::thread 建
 * 的，引擎线程不是 std::thread 建的）。libc++ 是宿主动态库，不走我们的
 * Mach-O 导入解析，所以在可执行文件里用同名符号截获：空指针返回
 * EINVAL，其余转给真正的 glibc 实现（-rdynamic 已开，符号会覆盖
 * libc++ 的 PLT 解析）。
 */
static int (*g_real_pthread_mutex_unlock)(pthread_mutex_t *);

int pthread_mutex_unlock(pthread_mutex_t *mutex)
{
    if (mutex == NULL) {
        wlog_verbose("phase=host interpose=pthread_mutex_unlock"
                     " detail=\"null mutex，返回 EINVAL\"");
        return EINVAL;
    }
    if (g_real_pthread_mutex_unlock == NULL) {
        g_real_pthread_mutex_unlock =
            (int (*)(pthread_mutex_t *))dlsym(RTLD_NEXT,
                                              "pthread_mutex_unlock");
    }
    if (g_real_pthread_mutex_unlock == NULL) {
        return EINVAL;
    }
    return g_real_pthread_mutex_unlock(mutex);
}

/*
 * 数据符号垫片。
 *
 * 官方机器码对数据导入的用法是“两段式”：
 *   mov  <got>(%rip),%rax   ; rax = 变量地址（绑定阶段写进 GOT 的值）
 *   mov  (%rax),%rax        ; rax = 变量内容
 * 如果把陷阱桩地址写进 GOT，第二条指令会读到桩里的机器码，不会崩，
 * 但 canary 每次都被“比较成功”，栈保护形同虚设。因此数据符号必须解析
 * 到宿主变量的地址，而不是某个可执行入口。
 */

/* ------------------------------------------------------------------ */
/* 栈保护                                                             */
/* ------------------------------------------------------------------ */

uintptr_t wshim_stack_chk_guard;

static void stack_guard_seed(void)
{
    uintptr_t value = 0;
    ssize_t got = getrandom(&value, sizeof(value), GRND_NONBLOCK);

    if (got != (ssize_t)sizeof(value) || value == 0) {
        /*
         * getrandom 在极早期/受限环境可能失败。退化为地址 + 时钟混合，
         * 仍然保证非 0 且每个进程不同；不会因为取不到随机数就拒绝初始化。
         */
        value = (uintptr_t)&value;
        value ^= (uintptr_t)time(NULL) << 16;
        value ^= (uintptr_t)getpid() << 32;
        if (value == 0) {
            value = 0x9e3779b97f4a7c15ULL;
        }
    }
    /*
     * 低字节清零：glibc 的 canary 也这样做，避免以字符串方式越界读到
     * canary 的 0 字节后提前终止，反而掩盖溢出。
     */
    value &= ~(uintptr_t)0xffu;
    wshim_stack_chk_guard = value;
}

void wshim_stack_chk_fail(void)
{
    static const char message[] =
        "STACK CHK FAIL: *** stack smashing detected ***\n";
    ssize_t ignored;

    ignored = write(STDERR_FILENO, message, sizeof(message) - 1);
    (void)ignored;
    abort();
}

/* ------------------------------------------------------------------ */
/* _RuneLocale（ctype 表）                                             */
/* ------------------------------------------------------------------ */

/*
 * Darwin <runetype.h> 的 _RuneLocale 布局（x86-64）：
 *   0x000 char  __magic[8]
 *   0x008 char  __encoding[32]
 *   0x028 void *__sgetrune
 *   0x030 void *__sputrune
 *   0x038 int   __invalid_rune
 *   0x03c u32   __runetype[256]
 *   0x43c u32   __maplower[256]
 *   0x83c u32   __mapupper[256]
 * 官方机器码里能看到 `mov 0x3c(%rcx,%rax,4),%eax`（rcx = 本变量地址）与
 * `testb $4,0x3d(%rdi,%rdx,4)`：前者取 runetype，后者测 _CTYPE_D(0x400)。
 * 这张表只覆盖 ASCII；非 ASCII 走负数分支，不会索引到这里。
 */
#define WSHIM_RUNE_MAGIC "RuneMagi" /* Darwin 的 8 字节 magic，无 NUL */
#define WSHIM_RUNE_ENCODING "ASCII"

#define WCTYPE_A 0x00000100u /* alpha */
#define WCTYPE_C 0x00000200u /* control */
#define WCTYPE_D 0x00000400u /* digit */
#define WCTYPE_G 0x00000800u /* graph */
#define WCTYPE_L 0x00001000u /* lower */
#define WCTYPE_P 0x00002000u /* punct */
#define WCTYPE_S 0x00004000u /* space */
#define WCTYPE_U 0x00008000u /* upper */
#define WCTYPE_X 0x00010000u /* xdigit */
#define WCTYPE_B 0x00020000u /* blank */
#define WCTYPE_R 0x00040000u /* print */

typedef struct {
    char magic[8];
    char encoding[32];
    void *sgetrune;
    void *sputrune;
    int32_t invalid_rune;
    uint32_t runetype[256];
    uint32_t maplower[256];
    uint32_t mapupper[256];
} wshim_rune_locale;

_Static_assert(offsetof(wshim_rune_locale, runetype) == 0x03c,
               "_RuneLocale.__runetype must live at 0x3c");
_Static_assert(offsetof(wshim_rune_locale, maplower) == 0x43c,
               "_RuneLocale.__maplower must live at 0x43c");
_Static_assert(offsetof(wshim_rune_locale, mapupper) == 0x83c,
               "_RuneLocale.__mapupper must live at 0x83c");

static wshim_rune_locale g_rune_locale;

static void rune_locale_build(void)
{
    unsigned int c;

    if (g_rune_locale.magic[0] != '\0') {
        return;
    }
    _Static_assert(sizeof(WSHIM_RUNE_MAGIC) == 9,
                   "rune locale magic must be 8 bytes");
    memcpy(g_rune_locale.magic, WSHIM_RUNE_MAGIC,
           sizeof(WSHIM_RUNE_MAGIC) - 1);
    memcpy(g_rune_locale.encoding, WSHIM_RUNE_ENCODING,
           sizeof(WSHIM_RUNE_ENCODING));
    g_rune_locale.invalid_rune = 0xfffd;

    for (c = 0; c < 256; c++) {
        uint32_t type = 0;
        uint32_t lower = c;
        uint32_t upper = c;

        if (c < 0x20u || c == 0x7fu) {
            type = WCTYPE_C;
        }
        if (c >= 0x20u && c <= 0x7eu) {
            type |= WCTYPE_R;
        }
        if (c == ' ') {
            type |= WCTYPE_S | WCTYPE_B;
        } else if (c == '\t' || c == '\n' || c == '\v' || c == '\f'
                   || c == '\r') {
            type |= WCTYPE_S;
        } else if (c >= '0' && c <= '9') {
            type |= WCTYPE_D | WCTYPE_X | WCTYPE_G;
        } else if (c >= 'A' && c <= 'Z') {
            type |= WCTYPE_A | WCTYPE_U | WCTYPE_G;
            lower = c + ('a' - 'A');
        } else if (c >= 'a' && c <= 'z') {
            type |= WCTYPE_A | WCTYPE_L | WCTYPE_G;
            upper = c - ('a' - 'A');
        } else if (c >= 0x20u && c <= 0x7eu) {
            type |= WCTYPE_P | WCTYPE_G;
        }
        g_rune_locale.runetype[c] = type;
        g_rune_locale.maplower[c] = lower;
        g_rune_locale.mapupper[c] = upper;
    }
}

/*
 * Darwin 的 stdio 全局是 __stderrp/__stdoutp（FILE**；__stdinp 本映像
 * 没有导入，不补），
 * 机器码用 `mov __stderrp(%rip),%rax; mov (%rax),%rdi` 取 FILE*。
 * glibc 的 stderr/stdout/stdin 也是 FILE* 变量，但符号名不同，dlsym 找不到
 * 带前导下划线的 ___stderrp；这里给三个真实的宿主变量，值指向 glibc 流。
 */
static FILE *g_stderrp;
static FILE *g_stdoutp;

/* ------------------------------------------------------------------ */
/* TLV（线程局部变量）                                                 */
/* ------------------------------------------------------------------ */

/*
 * Darwin 的 TLV thunk 必须保留除 rax 外的所有寄存器：引擎机器码在
 * 两次 thunk 调用之间把 rcx 当活值用（0x10121179e 的 add 0x48(%rcx)），
 * C 实现会破坏 rcx/rdx/rsi/rdi/r8-r11，表现为把循环变量 3/0x4e/0x140
 * 当指针。这里用 naked 包装：保存 8 个 caller-saved 寄存器 + 对齐，
 * 调 C 实现，再原样恢复。
 */
__attribute__((naked)) void *wshim_tlv_bootstrap(
    void *descriptor __attribute__((unused)))
{
    __asm__ volatile(
        "push %rcx\n\t"
        "push %rdx\n\t"
        "push %rsi\n\t"
        "push %rdi\n\t"
        "push %r8\n\t"
        "push %r9\n\t"
        "push %r10\n\t"
        "push %r11\n\t"
        "sub $8, %rsp\n\t"
        "call wtype_tlv_bootstrap_impl\n\t"
        "add $8, %rsp\n\t"
        "pop %r11\n\t"
        "pop %r10\n\t"
        "pop %r9\n\t"
        "pop %r8\n\t"
        "pop %rdi\n\t"
        "pop %rsi\n\t"
        "pop %rdx\n\t"
        "pop %rcx\n\t"
        "ret\n\t");
}

/*
 * Darwin x86_64 的 TLV descriptor：
 *   +0x00 void *thunk   （未解析时绑定到 __tlv_bootstrap）
 *   +0x08 uint64 key    （dyld 内部使用）
 *   +0x10 uint64 offset （变量在每线程存储块内的偏移）
 *
 * 本映像有 55 个 descriptor，offset 最大 0x548（静态统计）。宿主按
 * descriptor 地址分配 64 KiB，足够覆盖且不会和其他变量重叠。
 */
#define WSHIM_TLV_OFFSET 0x10u
#define WSHIM_TLV_BLOCK 0x10000u
#define WSHIM_TLV_MAX 128u

typedef struct {
    uint64_t key; /* 同一翻译单元共享一个 TLV 块 */
    const void *descriptor;
    void *block;
} wshim_tlv_slot;

/*
 * TLV 必须按线程隔离：引擎的 async 线程池会在 worker 线程里访问同一批
 * descriptor，用全局块会让不同线程的 TLS 变量互相覆盖（实测 ckvdmac
 * 加载时 schedule 读到 0x4e 这种别的线程写入的值）。
 */
static __thread wshim_tlv_slot g_tlv_slots[WSHIM_TLV_MAX];
static __thread size_t g_tlv_count;

void *wtype_tlv_bootstrap_impl(void *descriptor)
{
    uint64_t key = 0;
    uint64_t offset = 0;
    size_t i;

    if (descriptor == NULL) {
        return NULL;
    }
    /*
     * descriptor 在映像的 __DATA 里，正常可读；用 memcpy 避免对未对齐
     * 地址做 64 位解引用。读不到就退化为 offset 0。
     */
    memcpy(&offset, (const uint8_t *)descriptor + WSHIM_TLV_OFFSET,
           sizeof(offset));
    /*
     * Darwin 的 TLV 是“每个 TU 一块存储，descriptor 的 offset 是块内偏移”。
     * 必须按 key（descriptor+0x08）共享块；按 descriptor 各建一块会让同一
     * 个 TU 里两个变量看到不同内存（实测 asio 线程池的 TLS 指针因此读到
     * 0x4e 这种垃圾值）。
     */
    memcpy(&key, (const uint8_t *)descriptor + 0x08, sizeof(key));
    if (key == 0) {
        key = (uint64_t)(uintptr_t)descriptor;
    }
    for (i = 0; i < g_tlv_count; i++) {
        if (g_tlv_slots[i].key == key) {
            return (uint8_t *)g_tlv_slots[i].block + offset;
        }
    }
    if (g_tlv_count >= WSHIM_TLV_MAX) {
        static __thread uint8_t overflow_block[WSHIM_TLV_BLOCK];

        /* 超出预期数量时不崩溃：所有变量共用一块零初始化存储。 */
        return overflow_block + (offset < WSHIM_TLV_BLOCK ? offset : 0);
    }
    {
        void *block = calloc(1, WSHIM_TLV_BLOCK);

        if (block == NULL) {
            return NULL;
        }
        /*
         * Darwin TLV 语义：__thread_data 是静态初始值模板。引擎的
         * async::detail::wait_for_task 就是通过 thread_local 函数指针
         * 分派到 0x101210b70，模板不复制的话这个槽是 0，process_input
         * 会 jmp 到空地址。
         *
         * 实测布局：__thread_data 0x102704400 size 0x268，
         *           __thread_bss  0x102704680 size 0x2d0。
         * 版本固定，换版本需重新核对。
         */
        memcpy(block, (const void *)0x102704400ULL, 0x268);
        g_tlv_slots[g_tlv_count].key = key;
        g_tlv_slots[g_tlv_count].descriptor = descriptor;
        g_tlv_slots[g_tlv_count].block = block;
        g_tlv_count++;
        wlog_verbose("phase=shim tlv_descriptor=0x%" PRIxPTR
                     " key=0x%" PRIx64 " offset=0x%" PRIx64
                     " block=0x%" PRIxPTR, (uintptr_t)descriptor, key, offset,
                     (uintptr_t)block);
        return (uint8_t *)block + offset;
    }
}

int wshim_tlv_atexit(void *dtor, void *object, uint64_t key)
{
    wlog_verbose("phase=shim tlv_atexit dtor=0x%" PRIxPTR " object=0x%"
                 PRIxPTR " key=0x%" PRIx64 " (ignored; process uses _exit)",
                 (uintptr_t)dtor, (uintptr_t)object, key);
    return 0;
}

int *wshim_error(void)
{
    return &errno;
}

void *wshim_mmap(void *addr, size_t length, int prot, int flags, int fd,
                 int64_t offset)
{
    int linux_flags = 0;

#define WSHIM_MAP_SHARED 0x0001
#define WSHIM_MAP_PRIVATE 0x0002
#define WSHIM_MAP_FIXED 0x0010
#define WSHIM_MAP_ANON 0x1000

    if ((flags & WSHIM_MAP_SHARED) != 0) {
        linux_flags |= MAP_SHARED;
    }
    if ((flags & WSHIM_MAP_PRIVATE) != 0) {
        linux_flags |= MAP_PRIVATE;
    }
    if ((flags & WSHIM_MAP_FIXED) != 0) {
        linux_flags |= MAP_FIXED;
    }
    if ((flags & WSHIM_MAP_ANON) != 0) {
        linux_flags |= MAP_ANONYMOUS;
        fd = -1;
    }
    wlog_verbose("phase=shim mmap len=%zu prot=0x%x darwin_flags=0x%x"
                 " linux_flags=0x%x fd=%d", length, (unsigned)prot,
                 (unsigned)flags, (unsigned)linux_flags, fd);
    return mmap(addr, length, prot, linux_flags, fd, (off_t)offset);
}

/* ------------------------------------------------------------------ */
/* Darwin pthread 静态初始化器                                          */
/* ------------------------------------------------------------------ */

#define WSHIM_DARWIN_MUTEX_SIG 0x32AAABA7ULL
#define WSHIM_DARWIN_COND_SIG 0x3CB0B1BBULL

static void fix_static_signature(void *object, uint64_t signature)
{
    uint64_t value = 0;

    if (object == NULL) {
        return;
    }
    memcpy(&value, object, sizeof(value));
    if (value == signature) {
        value = 0;
        memcpy(object, &value, sizeof(value));
    }
}

static void fix_mutex(void *mutex)
{
    fix_static_signature(mutex, WSHIM_DARWIN_MUTEX_SIG);
}

static void fix_cond(void *cond)
{
    fix_static_signature(cond, WSHIM_DARWIN_COND_SIG);
}

int wshim_pthread_mutex_lock(void *mutex)
{
    fix_mutex(mutex);
    return pthread_mutex_lock((pthread_mutex_t *)mutex);
}

int wshim_pthread_mutex_trylock(void *mutex)
{
    fix_mutex(mutex);
    return pthread_mutex_trylock((pthread_mutex_t *)mutex);
}

int wshim_pthread_mutex_unlock(void *mutex)
{
    fix_mutex(mutex);
    return pthread_mutex_unlock((pthread_mutex_t *)mutex);
}

int wshim_pthread_mutex_destroy(void *mutex)
{
    fix_mutex(mutex);
    return pthread_mutex_destroy((pthread_mutex_t *)mutex);
}

int wshim_pthread_cond_wait(void *cond, void *mutex)
{
    fix_cond(cond);
    fix_mutex(mutex);
    return pthread_cond_wait((pthread_cond_t *)cond, (pthread_mutex_t *)mutex);
}

int wshim_pthread_cond_timedwait(void *cond, void *mutex, const void *abstime)
{
    if (abstime == NULL) {
        /*
         * Darwin 的 pthread_cond_timedwait 传 NULL abstime 等价无限等待。
         * glibc 的实现标注了 nonnull，这里显式改走 pthread_cond_wait，
         * 既保持语义也避免“把可能为 NULL 的指针传进 nonnull 参数”。
         */
        return wshim_pthread_cond_wait(cond, mutex);
    }
    fix_cond(cond);
    fix_mutex(mutex);
    return pthread_cond_timedwait((pthread_cond_t *)cond,
                                  (pthread_mutex_t *)mutex,
                                  (const struct timespec *)abstime);
}

int wshim_pthread_cond_timedwait_relative_np(void *cond, void *mutex,
                                             const void *reltime)
{
    const struct timespec *rel = (const struct timespec *)reltime;
    struct timespec now;
    struct timespec abs;

    if (rel == NULL) {
        return wshim_pthread_cond_timedwait(cond, mutex, NULL);
    }
    clock_gettime(CLOCK_REALTIME, &now);
    abs.tv_sec = now.tv_sec + rel->tv_sec;
    abs.tv_nsec = now.tv_nsec + rel->tv_nsec;
    if (abs.tv_nsec >= 1000000000L) {
        abs.tv_sec++;
        abs.tv_nsec -= 1000000000L;
    }
    (void)now;
    (void)abs;
    fix_cond(cond);
    fix_mutex(mutex);
    /*
     * 引擎的 cronet PthreadWaiter 把 ETIMEDOUT 当 fatal，而宿主没有真实
     * 网络事件。这里直接返回 0（“等到了”），让调用方重新检查状态；
     * 真实等待由它的上层重试逻辑兜底，避免卡死在网络路径上。
     */
    return 0;
}

void wshim_memset_pattern16(void *dst, const void *pattern, size_t length)
{
    unsigned char *out = (unsigned char *)dst;
    const unsigned char *pat = (const unsigned char *)pattern;
    size_t i;

    for (i = 0; i < length; i++) {
        out[i] = pat[i % 16];
    }
}

int wshim_pthread_cond_signal(void *cond)
{
    fix_cond(cond);
    return pthread_cond_signal((pthread_cond_t *)cond);
}

int wshim_pthread_cond_broadcast(void *cond)
{
    fix_cond(cond);
    return pthread_cond_broadcast((pthread_cond_t *)cond);
}

/*
 * Darwin: PTHREAD_MUTEX_NORMAL=0, RECURSIVE=1, ERRORCHECK=2?
 * 实际 Darwin 头文件：NORMAL 0, ERRORCHECK 1, RECURSIVE 2, DEFAULT 3。
 * Linux：NORMAL 0, RECURSIVE 1, ERRORCHECK 2, ADAPTIVE_NP 3。
 * 这里按语义映射。
 */
int wshim_pthread_mutexattr_settype(void *attr, int type)
{
    int linux_type;

    switch (type) {
    case 0:
        linux_type = PTHREAD_MUTEX_NORMAL;
        break;
    case 1:
        linux_type = PTHREAD_MUTEX_ERRORCHECK;
        break;
    case 2:
        linux_type = PTHREAD_MUTEX_RECURSIVE;
        break;
    case 3:
        linux_type = PTHREAD_MUTEX_DEFAULT;
        break;
    default:
        linux_type = type;
        break;
    }
    return pthread_mutexattr_settype((pthread_mutexattr_t *)attr, linux_type);
}

int wshim_std_mutex_lock(void *mutex)
{
    fix_mutex(mutex);
    return wshim_pthread_mutex_lock(mutex);
}

int wshim_std_mutex_try_lock(void *mutex)
{
    fix_mutex(mutex);
    return pthread_mutex_trylock((pthread_mutex_t *)mutex) == 0 ? 1 : 0;
}

int wshim_std_mutex_unlock(void *mutex)
{
    fix_mutex(mutex);
    return pthread_mutex_unlock((pthread_mutex_t *)mutex);
}

/* ------------------------------------------------------------------ */
/* Darwin std::condition_variable 静态初始化器                          */
/*                                                                     */
/* 引擎用 macOS libc++ 头文件编译，构造 std::condition_variable 时内联的  */
/* 初始化器写入 Darwin 的 PTHREAD_COND_INITIALIZER（0x3CB0B1BB）。真正   */
/* 执行 wait/notify 的是宿主 Linux libc++16，它把这块内存直接交给 glibc  */
/* 的 pthread_cond_*；glibc 把签名当成状态字，可能丢失唤醒。S11 打开     */
/* 模糊音后引擎异步线程池任务变多，会稳定撞上（AsyncTaskWrapper::Wait    */
/* 永久等不到任务完成）。与 std::mutex 的处理一致：把导入的             */
/* std::condition_variable 方法换成包装函数，先清零 Darwin 签名，再按   */
/* Linux libc++ 的语义直接调用 pthread_cond_*（std::condition_variable  */
/* 本来就只是 pthread_cond_t 的薄包装，避开 dlsym 解析宿主实现）。        */
/* ------------------------------------------------------------------ */
/*
 * std::__1::unique_lock<std::__1::mutex> 的布局：第一个成员是指向 mutex
 * 的指针（ABI 稳定）。wait 需要的是这个 mutex，而不是 unique_lock 本身。
 */
static pthread_mutex_t *wshim_unique_lock_mutex(void *lock)
{
    return lock != NULL ? (pthread_mutex_t *)(*(void **)lock) : NULL;
}

void wshim_std_cond_wait(void *cond, void *lock)
{
    pthread_mutex_t *mutex = wshim_unique_lock_mutex(lock);

    if (cond == NULL || mutex == NULL) {
        return;
    }
    fix_cond(cond);
    fix_mutex(mutex);
    (void)pthread_cond_wait((pthread_cond_t *)cond, mutex);
}

bool wshim_std_cond_timed_wait(void *cond, void *lock, int64_t timeout)
{
    pthread_mutex_t *mutex = wshim_unique_lock_mutex(lock);
    struct timespec deadline;
    int rc;

    if (cond == NULL || mutex == NULL) {
        return false;
    }
    fix_cond(cond);
    fix_mutex(mutex);
    /*
     * 引擎传入的是 time_point<system_clock, nanoseconds>，即 Unix epoch
     * 起的纳秒数；pthread_cond_timedwait 默认 CLOCK_REALTIME，直接换算。
     */
    deadline.tv_sec = (time_t)(timeout / 1000000000LL);
    deadline.tv_nsec = (long)(timeout % 1000000000LL);
    if (deadline.tv_nsec < 0) {
        deadline.tv_sec -= 1;
        deadline.tv_nsec += 1000000000L;
    }
    rc = pthread_cond_timedwait((pthread_cond_t *)cond, mutex, &deadline);
    return rc == 0;
}

void wshim_std_cond_notify_one(void *cond)
{
    fix_cond(cond);
    (void)pthread_cond_signal((pthread_cond_t *)cond);
}

void wshim_std_cond_notify_all(void *cond)
{
    fix_cond(cond);
    (void)pthread_cond_broadcast((pthread_cond_t *)cond);
}

void wshim_std_cond_destroy(void *cond)
{
    fix_cond(cond);
    (void)pthread_cond_destroy((pthread_cond_t *)cond);
}

/*
 * 注意：这个函数的调用约定不是普通 C 约定。调用方把栈帧大小放在
 * rax 里，调用返回后自己执行 `sub %rax,%rsp`。rax 必须原样返回，
 * 否则栈指针会被减错（S06 实测：rax 被 C 函数返回值覆盖，rsp 变成
 * 8 字节未对齐，随后 glibc vsnprintf 的 movaps 直接 SIGSEGV）。
 * 因此这里用 naked 汇编：只碰页、只破坏 rdx（已保存）。
 */
__attribute__((naked)) void wshim_chkstk_darwin(void)
{
    __asm__ __volatile__("push %rax\n\t"
                         "push %rdx\n\t"
                         "mov %rsp, %rdx\n\t"
                         "sub %rax, %rdx\n\t"
                         "1:\n\t"
                         "movb $0, (%rdx)\n\t"
                         "add $0x1000, %rdx\n\t"
                         "cmp %rsp, %rdx\n\t"
                         "jb 1b\n\t"
                         "pop %rdx\n\t"
                         "pop %rax\n\t"
                         "ret\n\t");
}

/* ------------------------------------------------------------------ */
/* Darwin struct stat 翻译                                             */
/* ------------------------------------------------------------------ */

struct wshim_darwin_timespec {
    int64_t tv_sec;
    int64_t tv_nsec;
};

struct wshim_darwin_stat {
    int32_t st_dev;              /* 0x00 */
    uint16_t st_mode;            /* 0x04 */
    uint16_t st_nlink;           /* 0x06 */
    uint64_t st_ino;             /* 0x08 */
    uint32_t st_uid;             /* 0x10 */
    uint32_t st_gid;             /* 0x14 */
    int32_t st_rdev;             /* 0x18 */
    uint32_t st_pad0;            /* 0x1c */
    struct wshim_darwin_timespec st_atimespec;   /* 0x20 */
    struct wshim_darwin_timespec st_mtimespec;   /* 0x30 */
    struct wshim_darwin_timespec st_ctimespec;   /* 0x40 */
    struct wshim_darwin_timespec st_birthtimespec; /* 0x50 */
    int64_t st_size;             /* 0x60 */
    int64_t st_blocks;           /* 0x68 */
    int32_t st_blksize;          /* 0x70 */
    uint32_t st_flags;           /* 0x74 */
    uint32_t st_gen;             /* 0x78 */
    int32_t st_lspare;           /* 0x7c */
    int64_t st_qspare[2];        /* 0x80 */
};

_Static_assert(sizeof(struct wshim_darwin_stat) == 0x90,
               "darwin stat must be 0x90 bytes");
_Static_assert(offsetof(struct wshim_darwin_stat, st_size) == 0x60,
               "darwin stat st_size @ 0x60");
_Static_assert(offsetof(struct wshim_darwin_stat, st_mode) == 0x04,
               "darwin stat st_mode @ 0x04");

static void convert_stat(const struct stat *src, void *out)
{
    struct wshim_darwin_stat *dst = (struct wshim_darwin_stat *)out;

    memset(dst, 0, sizeof(*dst));
    dst->st_dev = (int32_t)src->st_dev;
    dst->st_mode = (uint16_t)src->st_mode;
    dst->st_nlink = (uint16_t)src->st_nlink;
    dst->st_ino = (uint64_t)src->st_ino;
    dst->st_uid = (uint32_t)src->st_uid;
    dst->st_gid = (uint32_t)src->st_gid;
    dst->st_rdev = (int32_t)src->st_rdev;
    dst->st_atimespec.tv_sec = (int64_t)src->st_atim.tv_sec;
    dst->st_atimespec.tv_nsec = (int64_t)src->st_atim.tv_nsec;
    dst->st_mtimespec.tv_sec = (int64_t)src->st_mtim.tv_sec;
    dst->st_mtimespec.tv_nsec = (int64_t)src->st_mtim.tv_nsec;
    dst->st_ctimespec.tv_sec = (int64_t)src->st_ctim.tv_sec;
    dst->st_ctimespec.tv_nsec = (int64_t)src->st_ctim.tv_nsec;
    dst->st_birthtimespec = dst->st_ctimespec;
    dst->st_size = (int64_t)src->st_size;
    dst->st_blocks = (int64_t)src->st_blocks;
    dst->st_blksize = (int32_t)src->st_blksize;
}

int wshim_stat(const char *path, void *out)
{
    struct stat st;
    int rc;

    if (out == NULL) {
        errno = EFAULT;
        return -1;
    }
    rc = stat(path, &st);
    if (rc == 0) {
        convert_stat(&st, out);
    }
    return rc;
}

int wshim_lstat(const char *path, void *out)
{
    struct stat st;
    int rc;

    if (out == NULL) {
        errno = EFAULT;
        return -1;
    }
    rc = lstat(path, &st);
    if (rc == 0) {
        convert_stat(&st, out);
    }
    return rc;
}

int wshim_fstat(int fd, void *out)
{
    struct stat st;
    int rc;

    if (out == NULL) {
        errno = EFAULT;
        return -1;
    }
    rc = fstat(fd, &st);
    if (rc == 0) {
        convert_stat(&st, out);
    }
    return rc;
}

int wshim_kqueue(void)
{
    int fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);

    if (fd < 0) {
        errno = ENOSYS;
    }
    wlog_verbose("phase=shim kqueue fd=%d", fd);
    return fd;
}

int wshim_kevent(int kq, const void *changelist, int nchanges,
                 void *eventlist, int nevents, const void *timeout)
{
    struct pollfd pfd;
    int timeout_ms = -1;

    (void)changelist;
    (void)eventlist;
    (void)nevents;
    if (nchanges != 0) {
        /* 注册/删除事件：全部忽略，返回 0 个就绪事件。 */
        return 0;
    }
    if (timeout != NULL) {
        const struct timespec *ts = (const struct timespec *)timeout;

        if (ts->tv_sec == 0 && ts->tv_nsec == 0) {
            timeout_ms = 0;
        } else {
            int64_t ms = (int64_t)ts->tv_sec * 1000
                         + (int64_t)(ts->tv_nsec / 1000000);

            timeout_ms = ms > 0x7fffffff ? 0x7fffffff : (int)ms;
        }
    }
    pfd.fd = kq;
    pfd.events = POLLIN;
    pfd.revents = 0;
    (void)poll(&pfd, 1, timeout_ms);
    return 0;
}

/* ------------------------------------------------------------------ */
/* Darwin open flags 翻译 + 用户词典锁文件父目录补建                    */
/* ------------------------------------------------------------------ */

static void ensure_parent_dirs(const char *path)
{
    char buffer[4096];
    char *slash;
    char *cursor;
    size_t length;

    if (path == NULL) {
        return;
    }
    length = strlen(path);
    if (length >= sizeof(buffer)) {
        return;
    }
    memcpy(buffer, path, length + 1);
    slash = strrchr(buffer, '/');
    if (slash == NULL || slash == buffer) {
        return;
    }
    *slash = '\0';
    for (cursor = buffer + 1; *cursor != '\0'; cursor++) {
        if (*cursor == '/') {
            *cursor = '\0';
            (void)mkdir(buffer, 0775);
            *cursor = '/';
        }
    }
    (void)mkdir(buffer, 0775);
}

int wshim_open(const char *path, int flags, ...)
{
    int linux_flags = flags & 0x3;
    mode_t mode = 0;
    int fd;
    bool want_create = (flags & 0x0200) != 0;

    if (want_create) {
        va_list ap;

        va_start(ap, flags);
        mode = (mode_t)va_arg(ap, int);
        va_end(ap);
    }
    if ((flags & 0x0004) != 0) {
        linux_flags |= O_NONBLOCK;
    }
    if ((flags & 0x0008) != 0) {
        linux_flags |= O_APPEND;
    }
    if (want_create) {
        linux_flags |= O_CREAT;
    }
    if ((flags & 0x0400) != 0) {
        linux_flags |= O_TRUNC;
    }
    if ((flags & 0x0800) != 0) {
        linux_flags |= O_EXCL;
    }
    if ((flags & 0x0100) != 0) {
        linux_flags |= O_NOFOLLOW;
    }
    if ((flags & 0x100000) != 0) {
        linux_flags |= O_DIRECTORY;
    }
    if ((flags & 0x1000000) != 0) {
        linux_flags |= O_CLOEXEC;
    }
    fd = (want_create) ? open(path, linux_flags, mode)
                       : open(path, linux_flags);
    if (fd < 0 && errno == ENOENT
        && (strstr(path, ".user_dict_repair.lock") != NULL
            || strstr(path, ".user_hot_word_repair.lock") != NULL)) {
        ensure_parent_dirs(path);
        fd = (want_create) ? open(path, linux_flags, mode)
                           : open(path, linux_flags);
    }
    if (fd < 0) {
        wlog_verbose("phase=shim open path=\"%s\" darwin_flags=0x%x"
                     " linux_flags=0x%x errno=%d", path, (unsigned)flags,
                     (unsigned)linux_flags, errno);
    }
    return fd;
}

/* ------------------------------------------------------------------ */
/* Darwin fcntl / struct flock 翻译                                    */
/* ------------------------------------------------------------------ */

struct wshim_darwin_flock {
    int64_t l_start;
    int64_t l_len;
    int32_t l_pid;
    int16_t l_type;
    int16_t l_whence;
};

_Static_assert(sizeof(struct wshim_darwin_flock) == 0x18,
               "darwin flock must be 0x18 bytes");

static void darwin_to_linux_flock(const struct wshim_darwin_flock *src,
                                  struct flock *dst)
{
    memset(dst, 0, sizeof(*dst));
    dst->l_type = src->l_type;
    dst->l_whence = src->l_whence;
    dst->l_start = (off_t)src->l_start;
    dst->l_len = (off_t)src->l_len;
    dst->l_pid = (pid_t)src->l_pid;
}

static void linux_to_darwin_flock(const struct flock *src,
                                  struct wshim_darwin_flock *dst)
{
    dst->l_start = (int64_t)src->l_start;
    dst->l_len = (int64_t)src->l_len;
    dst->l_pid = (int32_t)src->l_pid;
    dst->l_type = src->l_type;
    dst->l_whence = src->l_whence;
}

int wshim_fcntl(int fd, int cmd, void *arg)
{
    struct wshim_darwin_flock *darwin_flock;
    struct flock linux_flock;
    int rc;

    switch (cmd) {
    case 7: /* Darwin F_GETLK */
        darwin_flock = (struct wshim_darwin_flock *)arg;
        darwin_to_linux_flock(darwin_flock, &linux_flock);
        rc = fcntl(fd, F_GETLK, &linux_flock);
        if (rc == 0) {
            linux_to_darwin_flock(&linux_flock, darwin_flock);
        }
        return rc;
    case 8: /* Darwin F_SETLK */
        darwin_flock = (struct wshim_darwin_flock *)arg;
        darwin_to_linux_flock(darwin_flock, &linux_flock);
        return fcntl(fd, F_SETLK, &linux_flock);
    case 9: /* Darwin F_SETLKW */
        darwin_flock = (struct wshim_darwin_flock *)arg;
        darwin_to_linux_flock(darwin_flock, &linux_flock);
        return fcntl(fd, F_SETLKW, &linux_flock);
    default:
        return fcntl(fd, cmd, arg);
    }
}

void *wshim_cf_timezone_copy_default(void)
{
    return NULL;
}

void *wshim_cf_timezone_get_name(void *zone)
{
    (void)zone;
    return NULL;
}

void wshim_cf_release(void *object)
{
    (void)object;
}

/* ------------------------------------------------------------------ */
/* 网络拒绝桩                                                          */
/* ------------------------------------------------------------------ */

static void net_denied(const char *name)
{
    wlog_verbose("phase=net denied=%s caller=0x%" PRIxPTR, name,
                 (uintptr_t)__builtin_return_address(0));
}

int wshim_net_socket(int domain, int type, int protocol)
{
    (void)domain;
    (void)type;
    (void)protocol;
    net_denied("socket");
    errno = ENETDOWN;
    return -1;
}

int wshim_net_connect(int fd, const void *address, unsigned int length)
{
    (void)fd;
    (void)address;
    (void)length;
    net_denied("connect");
    errno = ECONNREFUSED;
    return -1;
}

int wshim_net_bind(int fd, const void *address, unsigned int length)
{
    (void)fd;
    (void)address;
    (void)length;
    net_denied("bind");
    errno = ENETDOWN;
    return -1;
}

int wshim_net_listen(int fd, int backlog)
{
    (void)fd;
    (void)backlog;
    net_denied("listen");
    errno = ENETDOWN;
    return -1;
}

int wshim_net_accept(int fd, void *address, unsigned int *length)
{
    (void)fd;
    (void)address;
    (void)length;
    net_denied("accept");
    errno = ENETDOWN;
    return -1;
}

int wshim_net_getaddrinfo(const char *node, const char *service,
                          const void *hints, void **result)
{
    (void)node;
    (void)service;
    (void)hints;
    if (result != NULL) {
        *result = NULL;
    }
    net_denied("getaddrinfo");
    return EAI_FAIL;
}

void *wshim_net_gethostbyname(const char *name)
{
    (void)name;
    net_denied("gethostbyname");
    errno = ENETDOWN;
    return NULL;
}

int wshim_net_getnameinfo(const void *address, unsigned int length,
                          char *host, unsigned int host_length, char *service,
                          unsigned int service_length, int flags)
{
    (void)address;
    (void)length;
    (void)flags;
    if (host != NULL && host_length > 0) {
        host[0] = '\0';
    }
    if (service != NULL && service_length > 0) {
        service[0] = '\0';
    }
    net_denied("getnameinfo");
    return EAI_FAIL;
}

long wshim_net_sendto(int fd, const void *buffer, unsigned long length,
                      int flags, const void *address, unsigned int to_length)
{
    (void)fd;
    (void)buffer;
    (void)length;
    (void)flags;
    (void)address;
    (void)to_length;
    net_denied("sendto");
    errno = ENETDOWN;
    return -1;
}

long wshim_net_sendmsg(int fd, const void *message, int flags)
{
    (void)fd;
    (void)message;
    (void)flags;
    net_denied("sendmsg");
    errno = ENETDOWN;
    return -1;
}

long wshim_net_send(int fd, const void *buffer, unsigned long length,
                    int flags)
{
    (void)fd;
    (void)buffer;
    (void)length;
    (void)flags;
    net_denied("send");
    errno = ENETDOWN;
    return -1;
}

/* ------------------------------------------------------------------ */
/* 查找表                                                             */
/* ------------------------------------------------------------------ */

typedef struct {
    const char *macho_name; /* Mach-O 原始名，保留前导下划线 */
    void *address;
    wshim_kind kind;
} wshim_entry;

/*
 * Darwin 的 ctype 宏最终会调 ___toupper/___tolower（libSystem 内部符号）。
 * 引擎在候选搜索里用到了它们；用 ASCII 语义实现，避免宿主 locale 差异。
 */
static int wshim_toupper(int c)
{
    return (c >= 'a' && c <= 'z') ? c - ('a' - 'A') : c;
}

static int wshim_tolower(int c)
{
    return (c >= 'A' && c <= 'Z') ? c + ('a' - 'A') : c;
}

/*
 * Darwin 的 pthread_cond_destroy 在还有等待者时返回 EBUSY，不阻塞；
 * glibc 会 futex_wait 直到等待者退出。引擎的 UserDictV2/DictManager
 * 清理路径会在有等待者时销毁 condvar，直接卡死。
 * 这里返回 0（受控泄漏，一次性 CLI 进程可接受）。
 */
static int wshim_pthread_cond_destroy(pthread_cond_t *cond)
{
    (void)cond;
    return 0;
}

/*
 * 进程级 interpose：libc++.so 内部直接调 glibc 的 pthread_cond_destroy，
 * 引擎的 import shim 管不到；glibc 的 destroy 在还有等待者时会 futex 阻塞，
 * Darwin 则返回 EBUSY 不阻塞。这里覆盖成 no-op（受控泄漏）。
 * 需要链接时 -rdynamic 让本符号进入动态符号表。
 */
int pthread_cond_destroy(pthread_cond_t *cond)
{
    (void)cond;
    return 0;
}

static wshim_entry g_entries[] = {
    {"___stack_chk_guard", NULL, WSHIM_KIND_DATA},
    {"__DefaultRuneLocale", NULL, WSHIM_KIND_DATA},
    {"___stack_chk_fail", NULL, WSHIM_KIND_FUNCTION},
    {"___stderrp", NULL, WSHIM_KIND_DATA},
    {"___stdoutp", NULL, WSHIM_KIND_DATA},
    {"__tlv_bootstrap", NULL, WSHIM_KIND_FUNCTION},
    {"__tlv_atexit", NULL, WSHIM_KIND_FUNCTION},
    {"___error", NULL, WSHIM_KIND_FUNCTION},
    {"_mmap", NULL, WSHIM_KIND_FUNCTION},
    {"_pthread_mutex_lock", NULL, WSHIM_KIND_FUNCTION},
    {"_pthread_mutex_trylock", NULL, WSHIM_KIND_FUNCTION},
    {"_pthread_mutex_unlock", NULL, WSHIM_KIND_FUNCTION},
    {"_pthread_mutex_destroy", NULL, WSHIM_KIND_FUNCTION},
    {"_pthread_cond_wait", NULL, WSHIM_KIND_FUNCTION},
    {"_pthread_cond_timedwait", NULL, WSHIM_KIND_FUNCTION},
    {"_pthread_cond_timedwait_relative_np", NULL, WSHIM_KIND_FUNCTION},
    {"_memset_pattern16", NULL, WSHIM_KIND_FUNCTION},
    {"_pthread_cond_signal", NULL, WSHIM_KIND_FUNCTION},
    {"_pthread_cond_broadcast", NULL, WSHIM_KIND_FUNCTION},
    {"_pthread_cond_destroy", NULL, WSHIM_KIND_FUNCTION},
    {"_pthread_mutexattr_settype", NULL, WSHIM_KIND_FUNCTION},
    {"__ZNSt3__15mutex4lockEv", NULL, WSHIM_KIND_FUNCTION},
    {"__ZNSt3__15mutex8try_lockEv", NULL, WSHIM_KIND_FUNCTION},
    {"__ZNSt3__15mutex6unlockEv", NULL, WSHIM_KIND_FUNCTION},
    {"__ZNSt3__115recursive_mutex4lockEv", NULL, WSHIM_KIND_FUNCTION},
    {"__ZNSt3__115recursive_mutex8try_lockEv", NULL, WSHIM_KIND_FUNCTION},
    {"__ZNSt3__115recursive_mutex6unlockEv", NULL, WSHIM_KIND_FUNCTION},
    {"__ZNSt3__118condition_variable4waitERNS_11unique_lockINS_5mutexEEE",
     NULL, WSHIM_KIND_FUNCTION},
    {"__ZNSt3__118condition_variable15__do_timed_waitERNS_11unique_lockINS_5"
     "mutexEEENS_6chrono10time_pointINS5_12system_clockENS5_8durationIxNS_"
     "5ratioILl1ELl1000000000EEEEEEE",
     NULL, WSHIM_KIND_FUNCTION},
    {"__ZNSt3__118condition_variable10notify_oneEv", NULL,
     WSHIM_KIND_FUNCTION},
    {"__ZNSt3__118condition_variable10notify_allEv", NULL,
     WSHIM_KIND_FUNCTION},
    {"__ZNSt3__118condition_variableD1Ev", NULL, WSHIM_KIND_FUNCTION},
    {"____chkstk_darwin", NULL, WSHIM_KIND_FUNCTION},
    {"_stat$INODE64", NULL, WSHIM_KIND_FUNCTION},
    {"_lstat$INODE64", NULL, WSHIM_KIND_FUNCTION},
    {"_fstat$INODE64", NULL, WSHIM_KIND_FUNCTION},
    {"_kqueue", NULL, WSHIM_KIND_FUNCTION},
    {"_kevent", NULL, WSHIM_KIND_FUNCTION},
    {"_open", NULL, WSHIM_KIND_FUNCTION},
    {"_fcntl", NULL, WSHIM_KIND_FUNCTION},
    {"_CFTimeZoneCopyDefault", NULL, WSHIM_KIND_FUNCTION},
    {"_CFTimeZoneGetName", NULL, WSHIM_KIND_FUNCTION},
    {"_CFRelease", NULL, WSHIM_KIND_FUNCTION},
    {"_socket", NULL, WSHIM_KIND_FUNCTION},
    {"_connect", NULL, WSHIM_KIND_FUNCTION},
    {"_bind", NULL, WSHIM_KIND_FUNCTION},
    {"_listen", NULL, WSHIM_KIND_FUNCTION},
    {"_accept", NULL, WSHIM_KIND_FUNCTION},
    {"_getaddrinfo", NULL, WSHIM_KIND_FUNCTION},
    {"_gethostbyname", NULL, WSHIM_KIND_FUNCTION},
    {"_getnameinfo", NULL, WSHIM_KIND_FUNCTION},
    {"_sendto", NULL, WSHIM_KIND_FUNCTION},
    {"_sendmsg", NULL, WSHIM_KIND_FUNCTION},
    {"_send", NULL, WSHIM_KIND_FUNCTION},
    {"___toupper", NULL, WSHIM_KIND_FUNCTION},
    {"___tolower", NULL, WSHIM_KIND_FUNCTION},
};

static bool g_entries_ready;

static void entries_ready(void)
{
    size_t i;

    if (g_entries_ready) {
        return;
    }
    stack_guard_seed();
    rune_locale_build();
    for (i = 0; i < sizeof(g_entries) / sizeof(g_entries[0]); i++) {
        if (strcmp(g_entries[i].macho_name, "___stack_chk_guard") == 0) {
            g_entries[i].address = &wshim_stack_chk_guard;
        } else if (strcmp(g_entries[i].macho_name, "__DefaultRuneLocale")
                   == 0) {
            g_entries[i].address = &g_rune_locale;
        } else if (strcmp(g_entries[i].macho_name, "___stack_chk_fail")
                   == 0) {
            g_entries[i].address = (void *)(uintptr_t)&wshim_stack_chk_fail;
        } else if (strcmp(g_entries[i].macho_name, "___stderrp") == 0) {
            g_stderrp = stderr;
            g_entries[i].address = &g_stderrp;
        } else if (strcmp(g_entries[i].macho_name, "___stdoutp") == 0) {
            g_stdoutp = stdout;
            g_entries[i].address = &g_stdoutp;
        } else if (strcmp(g_entries[i].macho_name, "__tlv_bootstrap") == 0) {
            g_entries[i].address = (void *)(uintptr_t)&wshim_tlv_bootstrap;
        } else if (strcmp(g_entries[i].macho_name, "__tlv_atexit") == 0) {
            g_entries[i].address = (void *)(uintptr_t)&wshim_tlv_atexit;
        } else if (strcmp(g_entries[i].macho_name, "___error") == 0) {
            g_entries[i].address = (void *)(uintptr_t)&wshim_error;
        } else if (strcmp(g_entries[i].macho_name, "_mmap") == 0) {
            g_entries[i].address = (void *)(uintptr_t)&wshim_mmap;
        } else if (strcmp(g_entries[i].macho_name, "_pthread_mutex_lock")
                   == 0) {
            g_entries[i].address = (void *)(uintptr_t)&wshim_pthread_mutex_lock;
        } else if (strcmp(g_entries[i].macho_name, "_pthread_mutex_trylock")
                   == 0) {
            g_entries[i].address =
                (void *)(uintptr_t)&wshim_pthread_mutex_trylock;
        } else if (strcmp(g_entries[i].macho_name, "_pthread_mutex_unlock")
                   == 0) {
            g_entries[i].address =
                (void *)(uintptr_t)&wshim_pthread_mutex_unlock;
        } else if (strcmp(g_entries[i].macho_name, "_pthread_mutex_destroy")
                   == 0) {
            g_entries[i].address =
                (void *)(uintptr_t)&wshim_pthread_mutex_destroy;
        } else if (strcmp(g_entries[i].macho_name, "_pthread_cond_wait")
                   == 0) {
            g_entries[i].address = (void *)(uintptr_t)&wshim_pthread_cond_wait;
        } else if (strcmp(g_entries[i].macho_name,
                          "_pthread_cond_timedwait") == 0) {
            g_entries[i].address =
                (void *)(uintptr_t)&wshim_pthread_cond_timedwait;
        } else if (strcmp(g_entries[i].macho_name,
                          "_pthread_cond_timedwait_relative_np") == 0) {
            g_entries[i].address =
                (void *)(uintptr_t)&wshim_pthread_cond_timedwait_relative_np;
        } else if (strcmp(g_entries[i].macho_name, "_memset_pattern16")
                   == 0) {
            g_entries[i].address = (void *)(uintptr_t)&wshim_memset_pattern16;
        } else if (strcmp(g_entries[i].macho_name, "_pthread_cond_signal")
                   == 0) {
            g_entries[i].address =
                (void *)(uintptr_t)&wshim_pthread_cond_signal;
        } else if (strcmp(g_entries[i].macho_name,
                          "_pthread_cond_destroy") == 0) {
            g_entries[i].address =
                (void *)(uintptr_t)&wshim_pthread_cond_destroy;
        } else if (strcmp(g_entries[i].macho_name, "_pthread_cond_broadcast")
                   == 0) {
            g_entries[i].address =
                (void *)(uintptr_t)&wshim_pthread_cond_broadcast;
        } else if (strcmp(g_entries[i].macho_name,
                          "_pthread_mutexattr_settype") == 0) {
            g_entries[i].address =
                (void *)(uintptr_t)&wshim_pthread_mutexattr_settype;
        } else if (strcmp(g_entries[i].macho_name,
                          "__ZNSt3__15mutex4lockEv") == 0
                   || strcmp(g_entries[i].macho_name,
                             "__ZNSt3__115recursive_mutex4lockEv") == 0) {
            g_entries[i].address = (void *)(uintptr_t)&wshim_std_mutex_lock;
        } else if (strcmp(g_entries[i].macho_name,
                          "__ZNSt3__15mutex6unlockEv") == 0
                   || strcmp(g_entries[i].macho_name,
                             "__ZNSt3__115recursive_mutex6unlockEv") == 0) {
            g_entries[i].address = (void *)(uintptr_t)&wshim_std_mutex_unlock;
        } else if (strcmp(g_entries[i].macho_name,
                          "__ZNSt3__15mutex8try_lockEv") == 0
                   || strcmp(g_entries[i].macho_name,
                             "__ZNSt3__115recursive_mutex8try_lockEv") == 0) {
            g_entries[i].address =
                (void *)(uintptr_t)&wshim_std_mutex_try_lock;
        } else if (strcmp(g_entries[i].macho_name,
                          "__ZNSt3__118condition_variable4waitERNS_11unique_"
                          "lockINS_5mutexEEE") == 0) {
            g_entries[i].address = (void *)(uintptr_t)&wshim_std_cond_wait;
        } else if (strcmp(g_entries[i].macho_name,
                          "__ZNSt3__118condition_variable15__do_timed_waitERN"
                          "S_11unique_lockINS_5mutexEEENS_6chrono10time_point"
                          "INS5_12system_clockENS5_8durationIxNS_5ratioILl1EL"
                          "l1000000000EEEEEEE") == 0) {
            g_entries[i].address =
                (void *)(uintptr_t)&wshim_std_cond_timed_wait;
        } else if (strcmp(g_entries[i].macho_name,
                          "__ZNSt3__118condition_variable10notify_oneEv")
                   == 0) {
            g_entries[i].address =
                (void *)(uintptr_t)&wshim_std_cond_notify_one;
        } else if (strcmp(g_entries[i].macho_name,
                          "__ZNSt3__118condition_variable10notify_allEv")
                   == 0) {
            g_entries[i].address =
                (void *)(uintptr_t)&wshim_std_cond_notify_all;
        } else if (strcmp(g_entries[i].macho_name,
                          "__ZNSt3__118condition_variableD1Ev") == 0) {
            g_entries[i].address =
                (void *)(uintptr_t)&wshim_std_cond_destroy;
        } else if (strcmp(g_entries[i].macho_name, "____chkstk_darwin")
                   == 0) {
            g_entries[i].address = (void *)(uintptr_t)&wshim_chkstk_darwin;
        } else if (strcmp(g_entries[i].macho_name, "_stat$INODE64") == 0) {
            g_entries[i].address = (void *)(uintptr_t)&wshim_stat;
        } else if (strcmp(g_entries[i].macho_name, "_lstat$INODE64") == 0) {
            g_entries[i].address = (void *)(uintptr_t)&wshim_lstat;
        } else if (strcmp(g_entries[i].macho_name, "_fstat$INODE64") == 0) {
            g_entries[i].address = (void *)(uintptr_t)&wshim_fstat;
        } else if (strcmp(g_entries[i].macho_name, "_kqueue") == 0) {
            g_entries[i].address = (void *)(uintptr_t)&wshim_kqueue;
        } else if (strcmp(g_entries[i].macho_name, "_kevent") == 0) {
            g_entries[i].address = (void *)(uintptr_t)&wshim_kevent;
        } else if (strcmp(g_entries[i].macho_name, "_open") == 0) {
            g_entries[i].address = (void *)(uintptr_t)&wshim_open;
        } else if (strcmp(g_entries[i].macho_name, "_fcntl") == 0) {
            g_entries[i].address = (void *)(uintptr_t)&wshim_fcntl;
        } else if (strcmp(g_entries[i].macho_name,
                          "_CFTimeZoneCopyDefault") == 0) {
            g_entries[i].address =
                (void *)(uintptr_t)&wshim_cf_timezone_copy_default;
        } else if (strcmp(g_entries[i].macho_name, "_CFTimeZoneGetName")
                   == 0) {
            g_entries[i].address =
                (void *)(uintptr_t)&wshim_cf_timezone_get_name;
        } else if (strcmp(g_entries[i].macho_name, "_CFRelease") == 0) {
            g_entries[i].address = (void *)(uintptr_t)&wshim_cf_release;
        } else if (strcmp(g_entries[i].macho_name, "_socket") == 0) {
            g_entries[i].address = (void *)(uintptr_t)&wshim_net_socket;
        } else if (strcmp(g_entries[i].macho_name, "_connect") == 0) {
            g_entries[i].address = (void *)(uintptr_t)&wshim_net_connect;
        } else if (strcmp(g_entries[i].macho_name, "_bind") == 0) {
            g_entries[i].address = (void *)(uintptr_t)&wshim_net_bind;
        } else if (strcmp(g_entries[i].macho_name, "_listen") == 0) {
            g_entries[i].address = (void *)(uintptr_t)&wshim_net_listen;
        } else if (strcmp(g_entries[i].macho_name, "_accept") == 0) {
            g_entries[i].address = (void *)(uintptr_t)&wshim_net_accept;
        } else if (strcmp(g_entries[i].macho_name, "_getaddrinfo") == 0) {
            g_entries[i].address = (void *)(uintptr_t)&wshim_net_getaddrinfo;
        } else if (strcmp(g_entries[i].macho_name, "_gethostbyname") == 0) {
            g_entries[i].address =
                (void *)(uintptr_t)&wshim_net_gethostbyname;
        } else if (strcmp(g_entries[i].macho_name, "_getnameinfo") == 0) {
            g_entries[i].address = (void *)(uintptr_t)&wshim_net_getnameinfo;
        } else if (strcmp(g_entries[i].macho_name, "_sendto") == 0) {
            g_entries[i].address = (void *)(uintptr_t)&wshim_net_sendto;
        } else if (strcmp(g_entries[i].macho_name, "_sendmsg") == 0) {
            g_entries[i].address = (void *)(uintptr_t)&wshim_net_sendmsg;
        } else if (strcmp(g_entries[i].macho_name, "___toupper") == 0) {
            g_entries[i].address = (void *)(uintptr_t)&wshim_toupper;
        } else if (strcmp(g_entries[i].macho_name, "___tolower") == 0) {
            g_entries[i].address = (void *)(uintptr_t)&wshim_tolower;
        } else if (strcmp(g_entries[i].macho_name, "_send") == 0) {
            g_entries[i].address = (void *)(uintptr_t)&wshim_net_send;
        }
    }
    g_entries_ready = true;
}

bool shim_lookup(const char *macho_name, void **address, wshim_kind *kind)
{
    size_t i;

    if (macho_name == NULL || address == NULL) {
        return false;
    }
    entries_ready();
    for (i = 0; i < sizeof(g_entries) / sizeof(g_entries[0]); i++) {
        if (strcmp(g_entries[i].macho_name, macho_name) == 0) {
            *address = g_entries[i].address;
            if (kind != NULL) {
                *kind = g_entries[i].kind;
            }
            return g_entries[i].address != NULL;
        }
    }
    return false;
}

/* ------------------------------------------------------------------ */
/* 弱绑定兜底：合成 typeinfo 名字对象                                  */
/* ------------------------------------------------------------------ */

#define WSHIM_TYPENAME_TABLE 512

static char *g_typename_strings[WSHIM_TYPENAME_TABLE];
static size_t g_typename_count;

bool shim_weak_lookup(const char *macho_name, void **address)
{
    size_t i;
    const char *mangled;
    char *copy;

    if (macho_name == NULL || address == NULL) {
        return false;
    }
    if (strncmp(macho_name, "__ZTS", 5) != 0 || macho_name[5] == '\0') {
        return false;
    }
    mangled = macho_name + 5;
    for (i = 0; i < g_typename_count; i++) {
        if (strcmp(g_typename_strings[i], mangled) == 0) {
            *address = g_typename_strings[i];
            return true;
        }
    }
    if (g_typename_count >= WSHIM_TYPENAME_TABLE) {
        return false;
    }
    copy = strdup(mangled);
    if (copy == NULL) {
        return false;
    }
    g_typename_strings[g_typename_count++] = copy;
    *address = copy;
    return true;
}
