#include "engine/patch.h"

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

#include "common/log.h"
#include "engine/call.h"
#include "engine/init.h"

typedef struct {
    uint64_t va;
    unsigned char orig[16];
    unsigned char repl[16];
    size_t len;
    const char *why;
} wpatch;

static const wpatch g_patches[] = {
    {
        /*
         * searcher 工厂 0x1009a0400 的收尾：
         *   1009a04f7  mov -0x18(%rbp),%rdi   ; unique_ptr<IDict>
         *   1009a04fb  movq $0x0,-0x18(%rbp)
         *   1009a0503  test %rdi,%rdi
         *   1009a0506  je   0x1009a050e
         *   1009a0508  mov (%rdi),%rax
         *   1009a050b  call *0x8(%rax)        ; 析构 DictManager
         *
         * 把第一条改成 `xor %edi,%edi; nop; nop`，rdi 恒为 0，
         * 后面的 test/je 直接跳过析构。受控泄漏，见 patch.h。
         */
        0x1009a04f7ULL,
        { 0x48, 0x8b, 0x7d, 0xe8 },
        { 0x31, 0xff, 0x90, 0x90 },
        4,
        "searcher 工厂收尾跳过 unique_ptr<IDict> 析构（受控泄漏）",
    },
    {
        /*
         * make_unique<UserAssociationWrapper> (0x100972e70) 收尾，同样的
         * unique_ptr 删除模式：
         *   100972f4c  mov -0x38(%rbp),%rdi
         *   100972f58  test %rdi,%rdi
         *   100972f5b  je   0x100972f63
         *   100972f60  call *0x8(%rax)   ; 析构 DictManager
         * 同样跳过，受控泄漏。
         */
        0x100972f4cULL,
        { 0x48, 0x8b, 0x7d, 0xc8 },
        { 0x31, 0xff, 0x90, 0x90 },
        4,
        "UserAssociationWrapper 工厂收尾跳过 unique_ptr<IDict> 析构（受控泄漏）",
    },
    {
        /*
         * SessionCreator::operator() 里 shared_ptr 控制块释放：
         *   100964d92  lock xadd %rax,0x8(%rbx)  ; 引用计数 -1
         *   100964d9a  jne 0x10095e30f           ; 不为 0 跳过销毁
         *   100964da6  call *0x10(%rax)          ; 销毁控制块/Resources
         * 引用计数到 0 时会销毁仍被引擎线程使用的 Resources。改成无条件
         * 跳过销毁（受控泄漏，进程退出交给内核）。
         */
        0x100964d9aULL,
        { 0x0f, 0x85, 0x6f, 0x95, 0xff, 0xff },
        { 0xe9, 0x70, 0x95, 0xff, 0xff, 0x90 },
        6,
        "SessionCreator 收尾跳过 shared_ptr 控制块销毁（受控泄漏）",
    },
};

int wengine_apply_patches(const wmacho *macho)
{
    size_t i;

    if (macho == NULL) {
        return WERR_INPUT;
    }
    for (i = 0; i < sizeof(g_patches) / sizeof(g_patches[0]); i++) {
        const wpatch *patch = &g_patches[i];
        unsigned char *target = (unsigned char *)(uintptr_t)patch->va;
        long page_size = sysconf(_SC_PAGESIZE);
        uintptr_t page;
        size_t span;
        int rc;

        if (page_size <= 0) {
            page_size = 4096;
        }
        if (patch->len == 0 || patch->len > sizeof(patch->orig)) {
            wlog_error("phase=patch va=0x%" PRIx64 " detail=\"补丁长度非法\"",
                       patch->va);
            return WERR_INPUT;
        }
        if (memcmp(target, patch->orig, patch->len) != 0) {
            wlog_error("phase=patch va=0x%" PRIx64
                       " detail=\"原字节不匹配，版本不支持\"", patch->va);
            return WERR_INPUT;
        }
        page = patch->va & ~((uintptr_t)page_size - 1);
        span = ((patch->va + patch->len - page) + (size_t)page_size - 1)
               & ~((size_t)page_size - 1);
        rc = mprotect((void *)page, span,
                      PROT_READ | PROT_WRITE | PROT_EXEC);
        if (rc != 0) {
            wlog_error("phase=patch va=0x%" PRIx64
                       " syscall=mprotect errno=%d", patch->va, errno);
            return WERR_INPUT;
        }
        memcpy(target, patch->repl, patch->len);
        __builtin___clear_cache((char *)target, (char *)target + patch->len);
        if (mprotect((void *)page, span, PROT_READ | PROT_EXEC) != 0) {
            wlog_warn("phase=patch va=0x%" PRIx64
                      " detail=\"恢复 RX 失败\" errno=%d", patch->va, errno);
        }
        wlog_info("phase=patch va=0x%" PRIx64 " note=\"%s\"", patch->va,
                  patch->why);
    }
    return WERR_OK;
}

/* ------------------------------------------------------------------ */
/* GlobalSessionMgr 创建 hook                                          */
/* ------------------------------------------------------------------ */

#define CALL_LOOKUP_SITE 0x10116b974ULL
#define LOOKUP_FN 0x1008e7a40ULL
#define SESSION_MGR_CREATOR 0x100b8f550ULL
#define GLOBAL_SESSION_MGR 0x10272bf48ULL

static __thread int t_in_session_hook;
static int g_hook_installed;

static uint64_t call_lookup_raw(void *provider, void *name)
{
    return ((uint64_t (*)(void *, void *))(uintptr_t)LOOKUP_FN)(provider,
                                                                name);
}

static int is_wxime_config_key(const void *name)
{
    const unsigned char *bytes = (const unsigned char *)name;

    /* libc++ 短字符串：首字节 = 2*len，len=12 -> 0x18 */
    return bytes != NULL && bytes[0] == 0x18
           && memcmp(bytes + 1, "wxime_config", 12) == 0;
}

static uint64_t session_lookup_hook(void *provider, void *name)
{
    uint64_t result;

    if (t_in_session_hook) {
        return call_lookup_raw(provider, name);
    }
    t_in_session_hook = 1;
    result = call_lookup_raw(provider, name);
    if (result != 0 && is_wxime_config_key(name)
        && *(uintptr_t *)(uintptr_t)GLOBAL_SESSION_MGR == 0) {
        char scratch[64];

        wlog_info("phase=patch hook=session_mgr provider=%p", provider);
        ((void (*)(void *, void *, void *))(uintptr_t)SESSION_MGR_CREATOR)(
            scratch, NULL, provider);
        wlog_info("phase=patch hook=session_mgr mgr=0x%" PRIx64,
                  (uint64_t)(*(uintptr_t *)(uintptr_t)GLOBAL_SESSION_MGR));
    }
    t_in_session_hook = 0;
    return result;
}

int wengine_install_session_hook(const wmacho *macho)
{
    unsigned char *site = (unsigned char *)(uintptr_t)CALL_LOOKUP_SITE;
    static const unsigned char expected[5] = { 0xe8, 0xc7, 0xc0, 0x77,
                                               0xff };
    unsigned char *stub = NULL;
    static const uintptr_t hints[] = { 0x106000000ULL, 0x107000000ULL,
                                       0x108000000ULL, 0x105000000ULL };
    size_t i;

    if (macho == NULL || g_hook_installed) {
        return macho == NULL ? WERR_INPUT : WERR_OK;
    }
    if (memcmp(site, expected, sizeof(expected)) != 0) {
        wlog_error("phase=patch hook=session_mgr"
                   " detail=\" call 原字节不匹配，版本不支持\"");
        return WERR_INPUT;
    }
    for (i = 0; i < sizeof(hints) / sizeof(hints[0]); i++) {
        void *mapped = mmap((void *)hints[i], 0x1000,
                            PROT_READ | PROT_WRITE | PROT_EXEC,
                            MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE,
                            -1, 0);

        if (mapped != MAP_FAILED) {
            stub = mapped;
            break;
        }
    }
    if (stub == NULL) {
        wlog_error("phase=patch hook=session_mgr"
                   " detail=\" stub mmap 失败 errno=%d\"", errno);
        return WERR_INPUT;
    }
    /*
     * 桩（入口 rsp%16==8）：
     *   sub $8,%rsp            ; 对齐到 16
     *   movabs $session_lookup_hook,%rax
     *   call *%rax
     *   add $8,%rsp
     *   ret                    ; 回到原 call 的下一条指令
     */
    {
        unsigned char *p = stub;
        uint64_t target = (uint64_t)(uintptr_t)&session_lookup_hook;

        *p++ = 0x48; *p++ = 0x83; *p++ = 0xec; *p++ = 0x08;
        *p++ = 0x48; *p++ = 0xb8;
        memcpy(p, &target, sizeof(target)); p += sizeof(target);
        *p++ = 0xff; *p++ = 0xd0;
        *p++ = 0x48; *p++ = 0x83; *p++ = 0xc4; *p++ = 0x08;
        *p++ = 0xc3;
    }
    {
        int64_t rel = (int64_t)((uintptr_t)stub
                                - (CALL_LOOKUP_SITE + 5));
        long page_size = sysconf(_SC_PAGESIZE);
        uintptr_t page = CALL_LOOKUP_SITE & ~((uintptr_t)page_size - 1);
        unsigned char patched[4];

        if (rel < INT32_MIN || rel > INT32_MAX) {
            wlog_error("phase=patch hook=session_mgr"
                       " detail=\" stub 超出 rel32 范围\"");
            return WERR_INPUT;
        }
        memcpy(patched, &rel, sizeof(patched));
        if (mprotect((void *)page, (size_t)page_size,
                     PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
            wlog_error("phase=patch hook=session_mgr syscall=mprotect"
                       " errno=%d", errno);
            return WERR_INPUT;
        }
        memcpy(site + 1, patched, sizeof(patched));
        __builtin___clear_cache((char *)site, (char *)site + 5);
        mprotect((void *)page, (size_t)page_size, PROT_READ | PROT_EXEC);
    }
    g_hook_installed = 1;
    wlog_info("phase=patch hook=session_mgr site=0x%" PRIx64
              " stub=%p", (uint64_t)CALL_LOOKUP_SITE, stub);
    return WERR_OK;
}

/* ------------------------------------------------------------------ */
/* ThrowHelper fatal 诊断 hook                                         */
/* ------------------------------------------------------------------ */

#define THROW_FATAL_SITE 0x1008d3a37ULL
#define THROW_FATAL_FN 0x10116d370ULL

static int g_fatal_hook_installed;

static void fatal_backtrace(void)
{
    void **frame = (void **)__builtin_frame_address(0);
    int depth;

    for (depth = 0; depth < 8 && frame != NULL; depth++) {
        void *ret = frame[1];
        void **next = (void **)frame[0];

        if (ret == NULL) {
            break;
        }
        wlog_error("FATAL bt[%d] return=0x%" PRIxPTR, depth,
                   (uintptr_t)ret);
        if (next <= frame) {
            break;
        }
        frame = next;
    }
}

static void fatal_hook_c(void *object, void *a2, void *a3)
{
    uintptr_t base = (uintptr_t)object;
    uintptr_t func = 0;
    uint64_t line = 0;
    uintptr_t msg = 0;

    (void)a2;
    (void)a3;
    if (wcall_readable_span(base, 0x20) >= 0x20) {
        memcpy(&func, (const void *)(base + 0x08), sizeof(func));
        memcpy(&line, (const void *)(base + 0x10), sizeof(line));
        memcpy(&msg, (const void *)(base + 0x18), sizeof(msg));
        if (func != 0 && wcall_readable_span(func, 1) >= 1) {
            /*
             * message 在 +0x18 处是 std::string 的内联缓冲（短串）：
             * 直接把 +0x18 当 C 串打印；如果那里看起来像指针，
             * 再按指针解引用。
             */
            const char *text = (const char *)(base + 0x18);

            if (msg > 0x10000
                && wcall_readable_span(msg, 1) >= 1
                && (unsigned char)text[0] < 0x20) {
                text = (const char *)msg;
            }
            wlog_error("FATAL func=\"%s\" line=%llu msg=\"%s\"",
                       (const char *)func, (unsigned long long)line, text);
        } else {
            size_t i;

            wlog_error("FATAL object=0x%" PRIxPTR
                       " layout-unexpected func=0x%" PRIxPTR
                       " line=%llu msg=0x%" PRIxPTR, base, func,
                       (unsigned long long)line, msg);
            for (i = 0; i < 0x40 && i < 8; i++) {
                uint64_t value = 0;

                if (wcall_readable_span(base + i * 8, 8) < 8) {
                    break;
                }
                memcpy(&value, (const void *)(base + i * 8), 8);
                wlog_error("FATAL raw[%zu]=0x%016" PRIx64, i, value);
            }
        }
    } else {
        wlog_error("FATAL object=0x%" PRIxPTR " unreadable", base);
    }
    fatal_backtrace();
}

int wengine_install_fatal_hook(const wmacho *macho)
{
    unsigned char *site = (unsigned char *)(uintptr_t)THROW_FATAL_SITE;
    unsigned char expected[5] = { 0xe8, 0, 0, 0, 0 };
    int32_t rel = 0;
    unsigned char *stub;
    void *mapped;
    size_t i;
    static const uintptr_t hints[] = { 0x107000000ULL, 0x108000000ULL,
                                       0x109000000ULL };

    if (macho == NULL || g_fatal_hook_installed) {
        return macho == NULL ? WERR_INPUT : WERR_OK;
    }
    memcpy(&rel, site + 1, sizeof(rel));
    if ((uint64_t)(THROW_FATAL_SITE + 5 + (int64_t)rel) != THROW_FATAL_FN
        || site[0] != 0xe8) {
        wlog_error("phase=patch hook=fatal detail=\"call 原字节不匹配\"");
        return WERR_INPUT;
    }
    (void)expected;
    mapped = MAP_FAILED;
    for (i = 0; i < sizeof(hints) / sizeof(hints[0]); i++) {
        mapped = mmap((void *)hints[i], 0x1000,
                      PROT_READ | PROT_WRITE | PROT_EXEC,
                      MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1,
                      0);
        if (mapped != MAP_FAILED) {
            break;
        }
    }
    if (mapped == MAP_FAILED) {
        wlog_error("phase=patch hook=fatal detail=\"stub mmap 失败\"");
        return WERR_INPUT;
    }
    stub = (unsigned char *)mapped;
    {
        unsigned char *p = stub;
        uint64_t hook = (uint64_t)(uintptr_t)&fatal_hook_c;
        uint64_t orig = THROW_FATAL_FN;

        *p++ = 0x57; /* push %rdi */
        *p++ = 0x56; /* push %rsi */
        *p++ = 0x52; /* push %rdx */
        *p++ = 0x48; /* movabs $hook,%rax */
        *p++ = 0xb8;
        memcpy(p, &hook, sizeof(hook));
        p += sizeof(hook);
        *p++ = 0xff; /* call *%rax */
        *p++ = 0xd0;
        *p++ = 0x5a; /* pop %rdx */
        *p++ = 0x5e; /* pop %rsi */
        *p++ = 0x5f; /* pop %rdi */
        *p++ = 0x48; /* movabs $orig,%rax */
        *p++ = 0xb8;
        memcpy(p, &orig, sizeof(orig));
        p += sizeof(orig);
        *p++ = 0xff; /* jmp *%rax */
        *p++ = 0xe0;
    }
    {
        long page_size = sysconf(_SC_PAGESIZE);
        uintptr_t page = THROW_FATAL_SITE & ~((uintptr_t)page_size - 1);
        int64_t new_rel = (int64_t)((uintptr_t)stub
                                    - (THROW_FATAL_SITE + 5));
        unsigned char patched[4];

        if (new_rel < INT32_MIN || new_rel > INT32_MAX) {
            wlog_error("phase=patch hook=fatal detail=\"stub 超出 rel32\"");
            return WERR_INPUT;
        }
        memcpy(patched, &new_rel, sizeof(patched));
        if (mprotect((void *)page, (size_t)page_size,
                     PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
            wlog_error("phase=patch hook=fatal mprotect errno=%d", errno);
            return WERR_INPUT;
        }
        memcpy(site + 1, patched, sizeof(patched));
        __builtin___clear_cache((char *)site, (char *)site + 5);
        mprotect((void *)page, (size_t)page_size, PROT_READ | PROT_EXEC);
    }
    g_fatal_hook_installed = 1;
    wlog_info("phase=patch hook=fatal site=0x%" PRIx64 " stub=%p",
              (uint64_t)THROW_FATAL_SITE, stub);
    return WERR_OK;
}

/* ------------------------------------------------------------------ */
/* 两处 visitor 消息点诊断探针（A/B）                                   */
/* ------------------------------------------------------------------ */

#define MSG_PROBE_A 0x100d9dd8aULL
#define MSG_PROBE_B 0x100d9b5dbULL
#define MSG_LITERAL 0x10223cf89ULL

static int g_msg_probe_installed;

static void msg_probe_c(uint64_t tag, uint64_t rdx, uint64_t r13,
                        uint64_t rbx)
{
    uint64_t count_f8 = 0;
    uint64_t count_228 = 0;
    uint64_t container = 0;

    if (r13 != 0 && wcall_readable_span(r13 + 0xf8, 8) >= 8) {
        memcpy(&count_f8, (const void *)(uintptr_t)(r13 + 0xf8), 8);
    }
    if (r13 != 0 && wcall_readable_span(r13 + 0x228, 8) >= 8) {
        memcpy(&count_228, (const void *)(uintptr_t)(r13 + 0x228), 8);
    }
    if (rbx != 0 && wcall_readable_span(rbx + 0x80, 8) >= 8) {
        memcpy(&container, (const void *)(uintptr_t)(rbx + 0x80), 8);
    }
    {
        char buffer[256];
        int length = snprintf(buffer, sizeof(buffer),
                              "PROBE%c rdx=%lld r13=0x%lx rbx=0x%lx"
                              " [f8]=%llu [228]=%llu [rbx+80]=0x%lx\n",
                              (char)tag, (long long)rdx,
                              (unsigned long)r13, (unsigned long)rbx,
                              (unsigned long long)count_f8,
                              (unsigned long long)count_228,
                              (unsigned long)container);

        if (length > 0) {
            ssize_t ignored = write(2, buffer, (size_t)length);

            (void)ignored;
        }
    }
}

static int install_msg_probe(uint64_t site_addr, char tag, uintptr_t hint)
{
    unsigned char *site = (unsigned char *)(uintptr_t)site_addr;
    static const unsigned char expected[7] = { 0x48, 0x8d, 0x35, 0, 0,
                                               0, 0 };
    unsigned char *stub;
    void *mapped;
    uint64_t back = site_addr + 7;

    if (getenv("WETYPE_MSG_PROBE") == NULL) {
        return WERR_OK;
    }
    if (memcmp(site, expected, 3) != 0 || site[0] != 0x48
        || site[1] != 0x8d || site[2] != 0x35) {
        wlog_error("phase=patch probe=msg site=0x%" PRIx64
                   " detail=\"原字节不匹配\"", site_addr);
        return WERR_INPUT;
    }
    mapped = mmap((void *)hint, 0x1000, PROT_READ | PROT_WRITE | PROT_EXEC,
                  MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (mapped == MAP_FAILED) {
        wlog_error("phase=patch probe=msg site=0x%" PRIx64
                   " detail=\"stub mmap 失败 errno=%d\"", site_addr, errno);
        return WERR_INPUT;
    }
    stub = (unsigned char *)mapped;
    {
        unsigned char *p = stub;
        uint64_t hook = (uint64_t)(uintptr_t)&msg_probe_c;
        uint64_t literal = MSG_LITERAL;
        static const unsigned char saves[] = { 0x50, 0x51, 0x52, 0x56,
                                               0x57, 0x41, 0x50, 0x41,
                                               0x51, 0x41, 0x52, 0x41,
                                               0x53 };
        static const unsigned char pops[] = { 0x41, 0x5b, 0x41, 0x5a,
                                              0x41, 0x59, 0x41, 0x58,
                                              0x5f, 0x5e, 0x5a, 0x59,
                                              0x58 };
        size_t i;

        for (i = 0; i < sizeof(saves); i++) {
            *p++ = saves[i];
        }
        /* 保存 xmm0-xmm3（C 调用会破坏 caller-saved 的 xmm） */
        *p++ = 0x48; *p++ = 0x83; *p++ = 0xec; *p++ = 0x40;
        *p++ = 0x0f; *p++ = 0x29; *p++ = 0x04; *p++ = 0x24;       /* movaps %xmm0,(%rsp) */
        *p++ = 0x0f; *p++ = 0x29; *p++ = 0x4c; *p++ = 0x24; *p++ = 0x10;
        *p++ = 0x0f; *p++ = 0x29; *p++ = 0x54; *p++ = 0x24; *p++ = 0x20;
        *p++ = 0x0f; *p++ = 0x29; *p++ = 0x5c; *p++ = 0x24; *p++ = 0x30;
        *p++ = 0xbf; /* mov $tag,%edi */
        *p++ = (unsigned char)tag;
        *p++ = 0x00; *p++ = 0x00; *p++ = 0x00;
        *p++ = 0x48; *p++ = 0x89; *p++ = 0xd6; /* mov %rdx,%rsi */
        *p++ = 0x4c; *p++ = 0x89; *p++ = 0xea; /* mov %r13,%rdx */
        *p++ = 0x48; *p++ = 0x89; *p++ = 0xd9; /* mov %rbx,%rcx */
        *p++ = 0x48; *p++ = 0xb8; /* movabs $hook,%rax */
        memcpy(p, &hook, sizeof(hook));
        p += sizeof(hook);
        *p++ = 0xff; *p++ = 0xd0; /* call *%rax */
        *p++ = 0x0f; *p++ = 0x28; *p++ = 0x04; *p++ = 0x24;       /* movaps (%rsp),%xmm0 */
        *p++ = 0x0f; *p++ = 0x28; *p++ = 0x4c; *p++ = 0x24; *p++ = 0x10;
        *p++ = 0x0f; *p++ = 0x28; *p++ = 0x54; *p++ = 0x24; *p++ = 0x20;
        *p++ = 0x0f; *p++ = 0x28; *p++ = 0x5c; *p++ = 0x24; *p++ = 0x30;
        *p++ = 0x48; *p++ = 0x83; *p++ = 0xc4; *p++ = 0x40;
        for (i = 0; i < sizeof(pops); i++) {
            *p++ = pops[i];
        }
        *p++ = 0x48; *p++ = 0xbe; /* movabs $literal,%rsi */
        memcpy(p, &literal, sizeof(literal));
        p += sizeof(literal);
        *p++ = 0x48; *p++ = 0xb8; /* movabs $back,%rax */
        memcpy(p, &back, sizeof(back));
        p += sizeof(back);
        *p++ = 0xff; *p++ = 0xe0; /* jmp *%rax */
    }
    {
        long page_size = sysconf(_SC_PAGESIZE);
        uintptr_t page = site_addr & ~((uintptr_t)page_size - 1);
        int64_t rel = (int64_t)((uintptr_t)stub - (site_addr + 5));
        unsigned char patched[4];

        if (rel < INT32_MIN || rel > INT32_MAX) {
            wlog_error("phase=patch probe=msg site=0x%" PRIx64
                       " detail=\"stub 超出 rel32\"", site_addr);
            return WERR_INPUT;
        }
        memcpy(patched, &rel, sizeof(patched));
        if (mprotect((void *)page, (size_t)page_size,
                     PROT_READ | PROT_WRITE | PROT_EXEC) != 0) {
            wlog_error("phase=patch probe=msg mprotect errno=%d", errno);
            return WERR_INPUT;
        }
        site[0] = 0xe9;
        memcpy(site + 1, patched, sizeof(patched));
        site[5] = 0x90;
        site[6] = 0x90;
        __builtin___clear_cache((char *)site, (char *)site + 7);
        mprotect((void *)page, (size_t)page_size, PROT_READ | PROT_EXEC);
    }
    wlog_info("phase=patch probe=msg tag=%c site=0x%" PRIx64
              " stub=%p", tag, site_addr, stub);
    return WERR_OK;
}

int wengine_install_visitor_probe(const wmacho *macho)
{
    int rc;

    if (macho == NULL || g_msg_probe_installed) {
        return macho == NULL ? WERR_INPUT : WERR_OK;
    }
    rc = install_msg_probe(MSG_PROBE_A, 'A', 0x109000000ULL);
    if (rc != WERR_OK) {
        return rc;
    }
    rc = install_msg_probe(MSG_PROBE_B, 'B', 0x10a000000ULL);
    if (rc != WERR_OK) {
        return rc;
    }
    g_msg_probe_installed = 1;
    return WERR_OK;
}
