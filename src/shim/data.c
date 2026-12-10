#include "shim/data.h"

#include "common/log.h"

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <time.h>
#include <unistd.h>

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
/* 查找表                                                             */
/* ------------------------------------------------------------------ */

typedef struct {
    const char *macho_name; /* Mach-O 原始名，保留前导下划线 */
    void *address;
    wshim_kind kind;
} wshim_entry;

static wshim_entry g_entries[] = {
    {"___stack_chk_guard", NULL, WSHIM_KIND_DATA},
    {"__DefaultRuneLocale", NULL, WSHIM_KIND_DATA},
    {"___stack_chk_fail", NULL, WSHIM_KIND_FUNCTION},
    {"___stderrp", NULL, WSHIM_KIND_DATA},
    {"___stdoutp", NULL, WSHIM_KIND_DATA},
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
