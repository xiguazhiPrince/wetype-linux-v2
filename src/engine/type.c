#include "engine/type.h"

#include "common/log.h"
#include "common/util.h"
#include "engine/call.h"
#include "engine/init.h"

#include <errno.h>
#include <inttypes.h>
#include <signal.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

bool wtype_default_engine_dir(char *out, size_t out_size)
{
    const char *xdg_data = getenv("XDG_DATA_HOME");
    const char *home = getenv("HOME");
    int written = -1;

    if (out == NULL || out_size == 0) {
        return false;
    }
    if (xdg_data != NULL && xdg_data[0] == '/') {
        written = snprintf(out, out_size,
                           "%s/wetype-linux/state/engine", xdg_data);
    } else if (home != NULL && home[0] == '/') {
        written = snprintf(out, out_size,
                           "%s/.local/share/wetype-linux/state/engine", home);
    } else {
        written = snprintf(out, out_size, "/tmp/wetype-linux-%u/state/engine",
                           (unsigned)getuid());
    }
    return written > 0 && (size_t)written < out_size;
}

static bool is_directory(const char *path)
{
    struct stat st;

    return path != NULL && stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static bool is_regular(const char *path)
{
    struct stat st;

    return path != NULL && stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

bool wtype_locate_dict_dir(const char *app, const char *explicit_dir,
                           char *out, size_t out_size)
{
    char candidate[4096];

    if (out == NULL || out_size == 0) {
        return false;
    }
    out[0] = '\0';
    if (explicit_dir != NULL && explicit_dir[0] != '\0') {
        if (!is_directory(explicit_dir)) {
            wlog_error("phase=type key=--dict-dir dir=\"%s\""
                       " detail=\"目录不存在\"", explicit_dir);
            return false;
        }
        snprintf(out, out_size, "%s", explicit_dir);
        return true;
    }
    if (app == NULL || app[0] == '\0') {
        return false;
    }
    /*
     * 先按官方 Swift 代码里的常量拼：
     *   <app>/Contents/Resources/imeData.bundle
     * 再退到 Resources 本身（内容平铺时也能用）。
     */
    if (snprintf(candidate, sizeof(candidate),
                 "%s/Contents/Resources/imeData.bundle", app) > 0
        && is_directory(candidate)) {
        snprintf(out, out_size, "%s", candidate);
        return true;
    }
    if (snprintf(candidate, sizeof(candidate), "%s/Contents/Resources", app) > 0
        && is_directory(candidate)) {
        snprintf(out, out_size, "%s", candidate);
        return true;
    }
    if (is_directory(app)) {
        /* 允许 --app 直接指向 imeData.bundle。 */
        if (snprintf(candidate, sizeof(candidate), "%s/imeData.bundle", app) > 0
            && is_directory(candidate)) {
            snprintf(out, out_size, "%s", candidate);
            return true;
        }
        snprintf(out, out_size, "%s", app);
        return true;
    }
    return false;
}

/* ------------------------------------------------------------------ */
/* 词典清单                                                            */
/* ------------------------------------------------------------------ */

typedef struct {
    const char *name;
    int32_t type;      /* index.json 的 type */
    int32_t dict_type; /* index.json 的 dict_type，add_cell_dict 的第二个参数 */
    bool core;         /* 拼音候选闭环所需的最小集合 */
} wtype_dict;

/*
 * 名称与 type 直接来自 imeData.bundle/index.json（官方 App 也是把这两个
 * 字段喂给 wxime_add_cell_dict）。core 集合是实测能出拼音候选的最小集：
 * 主词库 + 简拼 + 语言模型 + 两个 cell dict。
 */
static const wtype_dict g_dicts[] = {
    { "mdltrpc.bin", 0x40005, 0, false },
    { "tts.bin", 0x10025, 0, false },
    { "ln2py.bin", 0x1000b, 0, false },
    { "wsd.bin", 0x1000d, 0, false },
    { "prism_v2.bin", 0x1002a, 0, false },
    { "bwcnenmac.bin", 0x10001, 0, true },
    { "md.bin", 0x40001, 0, false },
    { "stt.bin", 0x10024, 0, false },
    { "swbdnc.bin", 0x80003, 3, false },
    { "bwcnmacv8.bin", 0x1002d, 0, false },
    { "cell_dict.sc.zh", 0x00000, 1, false },
    { "swbd86.bin", 0x80003, 3, false },
    { "ckvdmac.bin", 0x10056, 4, false },
    { "hpmac_base.bin", 0x40000, 6, true },
    { "mpd_e2e.bin", 0x10049, 5, false },
    { "nlrgpt2_nnlm.bin", 0x10015, 8, true },
    { "bccn.bin", 0x10002, 0, true },
    { "wwkvc2e.bin", 0x1001e, 0, false },
    { "bwcjpmac_jianpin.bin", 0x1000a, 9, true },
    { "decgnr.bin", 0x10062, 5, false },
    { "cell_dict.hf.zh", 0x00000, 1, false },
    { "swbd98.bin", 0x80003, 3, false },
    { "lmcnmac.bin", 0x20000, 0, true },
    { "pcc.bin", 0x1001d, 0, false },
    { "editpinyin.bin", 0x10059, 0, false },
    { "noun_tag_dict.bin", 0x1002c, 0, false },
    { "wkvc2e.pc.bin", 0x10011, 0, false },
    { "sepd.bin", 0x10023, 0, false },
    { "slwd_pc_second_level.bin", 0x1000f, 7, false },
    { "bwcnmac.bin", 0x10000, 0, true },
};

static int load_dicts(const wmacho *macho, const wsession_api *api,
                      const char *dict_dir, const char *user_dict_path,
                      bool load_all)
{
    wsession_dict_entry entries[32];
    char cell_paths[8][4096];
    size_t cell_count = 0;
    size_t entry_count = 0;
    size_t i;
    int ret = 0;
    int rc;
    const char *only = getenv("WETYPE_ONLY_DICT");

    for (i = 0; i < sizeof(g_dicts) / sizeof(g_dicts[0]); i++) {
        char path[4096];

        if (!load_all && !g_dicts[i].core) {
            const char *test = getenv("WETYPE_TEST_DICT");
            bool wanted = false;

            while (test != NULL && *test != '\0') {
                const char *comma = strchr(test, ',');
                size_t len = comma != NULL ? (size_t)(comma - test)
                                           : strlen(test);

                if (len > 0 && strncmp(g_dicts[i].name, test, len) == 0) {
                    wanted = true;
                    break;
                }
                if (comma == NULL) {
                    break;
                }
                test = comma + 1;
            }
            if (!wanted) {
                continue;
            }
        }
        /*
         * cell_dict.*.zh 在 index.json 里 type=0、is_cell=true。ConfigDicts
         * 对 id=0 会打印 "not support dict type key 0" 并在收尾时抛异常；
         * cell 词典走 add_cell_dict 的路径，不放进 ConfigDicts。
         */
        if (g_dicts[i].type == 0 && !load_all) {
            if (cell_count < 8
                && snprintf(cell_paths[cell_count],
                            sizeof(cell_paths[0]), "%s/%s", dict_dir,
                            g_dicts[i].name) > 0
                && is_regular(cell_paths[cell_count])) {
                cell_count++;
            }
            continue;
        }
        if (snprintf(path, sizeof(path), "%s/%s", dict_dir,
                     g_dicts[i].name) <= 0) {
            continue;
        }
        if (!is_regular(path)) {
            wlog_warn("phase=type dict=\"%s\" detail=\"文件不存在，跳过\"",
                      path);
            continue;
        }
        if (only != NULL && strstr(g_dicts[i].name, only) == NULL) {
            continue;
        }
        if (entry_count >= sizeof(entries) / sizeof(entries[0])) {
            break;
        }
        /*
         * 路径必须在 config_dict 调用期间有效；官方 code 会把字符串
         * 复制进自己的结构，但为保险起见用 static 缓冲。
         */
        entries[entry_count].fd_or_null = 0;
        entries[entry_count].path = strdup(path);
        entries[entry_count].id = g_dicts[i].type;
        entries[entry_count].dict_type = g_dicts[i].dict_type;
        if (entries[entry_count].path == NULL) {
            wlog_error("phase=type detail=\"strdup 失败\"");
            return WERR_INPUT;
        }
        wlog_info("phase=type dict=\"%s\" id=0x%x", path,
                  (unsigned)g_dicts[i].type);
        entry_count++;
    }
    if (entry_count == 0) {
        wlog_error("phase=type detail=\"没有加载任何词典\"");
        return WERR_INPUT;
    }
    rc = wsession_config_dicts(macho, api, entries, entry_count,
                               user_dict_path, &ret);
    for (i = 0; i < entry_count; i++) {
        free((void *)entries[i].path);
    }
    if (rc != WERR_OK) {
        wlog_error("phase=type step=config_dict rc=%d", rc);
        return rc;
    }
    wlog_info("phase=type config_dicts=%zu ret=%d dir=\"%s\"", entry_count,
              ret, dict_dir);
    /*
     * 官方 App 对每个资源文件都调一次
     * wxime_add_cell_dict(path, dict_type, 0)：dict_type 是 index.json 的
     * 字段（0/1/3/4/5/6/7/8/9），也是 ConcatDictMgr 里的 label。
     * WETYPE_ADD_DTS=7,8 只加指定 label，便于逐步验证。
     */
    {
        const char *dts = getenv("WETYPE_ADD_DTS");
        size_t dict_index;

        for (dict_index = 0;
             dts != NULL && *dts != '\0'
             && dict_index < sizeof(g_dicts) / sizeof(g_dicts[0]);
             dict_index++) {
            char path[4096];
            const char *scan = dts;
            bool wanted = false;
            int cell_ret = 0;
            int cell_rc;

            while (*scan != '\0') {
                char *end = NULL;
                long wanted_type = strtol(scan, &end, 0);

                if (end == scan) {
                    break;
                }
                if (wanted_type == g_dicts[dict_index].dict_type) {
                    wanted = true;
                    break;
                }
                scan = end;
                while (*scan == ',' || *scan == ' ') {
                    scan++;
                }
            }
            if (!wanted) {
                continue;
            }
            if (snprintf(path, sizeof(path), "%s/%s", dict_dir,
                         g_dicts[dict_index].name) <= 0
                || !is_regular(path)) {
                continue;
            }
            cell_rc = wsession_add_cell_dict(macho, api, path,
                                             g_dicts[dict_index].dict_type,
                                             &cell_ret);
            wlog_info("phase=type add_cell_dict path=\"%s\" dict_type=%d"
                      " rc=%d ret=%d", path,
                      g_dicts[dict_index].dict_type, cell_rc, cell_ret);
        }
    }
    /*
     * 返回值非 0 常见于“某些可选词典没有加载成功”（例如用户词典路径为
     * 空、NNLM 超参缺失）。核心词典已经进入资源表，这里不把它当致命
     * 错误；真正的可用性由 create_session/candidate 的输出决定。
     */
    return WERR_OK;
}

/*
 * 诊断：资源层/配置层的三个全局指针（本版本固定地址，来自反汇编）。
 *   0x102735cf8  resources 单例（wxime_add_cell_dict 的隐式入参）
 *   0x102729850  由 wxime_config 复制出的全局配置对象
 *   0x102729090  配置服务注册的另一个全局
 * 只在 --verbose 下读取；地址落在映射内，读取是安全的。
 */
static void dump_engine_globals(void)
{
    if (!wlog_verbose_enabled()) {
        return;
    }
    wlog_verbose("phase=type global resources=0x%" PRIx64
                 " config=0x%" PRIx64 " service_object=0x%" PRIx64,
                 *(uint64_t *)(uintptr_t)0x102735cf8,
                 *(uint64_t *)(uintptr_t)0x102729850,
                 *(uint64_t *)(uintptr_t)0x102729090);
}

/* ------------------------------------------------------------------ */
/* 监听器取证                                                          */
/* ------------------------------------------------------------------ */

typedef struct {
    wtype_result *result;
    bool dump;
    uint64_t session;
    uint64_t events;
} wtype_listener_ctx;

static void dump_hex(const char *tag, uint64_t address, size_t limit)
{
    uintptr_t base = (uintptr_t)address;
    size_t span;
    size_t i;

    if (address == 0) {
        fprintf(stderr, "EVENT %s addr=NULL\n", tag);
        return;
    }
    span = wcall_readable_span(base, limit);
    if (span == 0) {
        fprintf(stderr, "EVENT %s addr=0x%" PRIx64 " unreadable\n", tag,
                address);
        return;
    }
    fprintf(stderr, "EVENT %s addr=0x%" PRIx64 " span=%zu bytes=", tag,
            address, span);
    for (i = 0; i < span && i < limit; i++) {
        fprintf(stderr, "%02x", ((const unsigned char *)base)[i]);
    }
    fputc('\n', stderr);
    fprintf(stderr, "EVENT %s ascii=", tag);
    for (i = 0; i < span && i < limit; i++) {
        unsigned char c = ((const unsigned char *)base)[i];

        fputc((c >= 0x20 && c < 0x7f) ? (int)c : '.', stderr);
    }
    fputc('\n', stderr);
}

/*
 * 引擎通过官方适配层调用：
 *   fn(rdi=session, rsi=a2, rdx=a3, rcx=a4, r8=userdata)
 * 适配层每个观察点给的回调参数含义不同，S06 先原样取证，
 * 再按“可能是 const char* / 长度结构”做保守尝试。
 */
static void session_event(void *a1, void *a2, void *a3, void *a4, void *userdata)
{
    wtype_listener_ctx *ctx = (wtype_listener_ctx *)userdata;

    if (ctx == NULL) {
        return;
    }
    ctx->events++;
    if (!ctx->dump) {
        return;
    }
    fprintf(stderr,
            "EVENT #%" PRIu64 " session=0x%" PRIx64 " a1=%p a2=%p a3=%p"
            " a4=0x%" PRIxPTR " self=0x%" PRIx64 "\n",
            ctx->events, ctx->session, a1, a2, a3, (uintptr_t)a4,
            ctx->session);
    dump_hex("a2", (uint64_t)(uintptr_t)a2, 64);
    dump_hex("a3", (uint64_t)(uintptr_t)a3, 64);
}

/* ------------------------------------------------------------------ */
/* 主流程                                                              */
/* ------------------------------------------------------------------ */

static void set_result_input(wtype_result *result, const char *text)
{
    snprintf(result->input, sizeof(result->input), "%s", text);
}

static void copy_text(char *dst, size_t dst_size, const char *src, int32_t len)
{
    size_t n;

    if (dst == NULL || dst_size == 0) {
        return;
    }
    dst[0] = '\0';
    if (src == NULL || len <= 0) {
        return;
    }
    n = (size_t)len;
    if (n >= dst_size) {
        n = dst_size - 1;
    }
    memcpy(dst, src, n);
    dst[n] = '\0';
}

/*
 * 候选收集。官方 wxime_candidate_next 的第一个参数是会话（不是迭代器），
 * 第二个参数是 0x70 字节的候选记录；返回 bool。逐条取到返回 false 为止。
 * 记录布局：+0x00 text 指针，+0x08 text 长度 int32，+0x10 comment 指针，
 * +0x18 comment 长度 int32。
 */
static int collect_candidates(const wmacho *macho, const wsession_api *api,
                              uint64_t session, wtype_result *result)
{
    int count = 0;

    while (count < WTYPE_MAX_CANDIDATES) {
        wsession_candidate candidate;
        wtype_candidate *slot;
        int rc;

        memset(&candidate, 0, sizeof(candidate));
        rc = wsession_candidate_next(macho, api, session, &candidate);
        if (rc <= 0) {
            break;
        }
        slot = &result->candidates[count];
        slot->index = count + 1;
        copy_text(slot->text, sizeof(slot->text),
                  (const char *)(uintptr_t)candidate.text, candidate.text_len);
        copy_text(slot->comment, sizeof(slot->comment),
                  (const char *)(uintptr_t)candidate.comment,
                  candidate.comment_len);
        count++;
    }
    result->count = count;
    return count;
}

/*
 * 引擎在 wxime_config_dict 收尾阶段会抛异常（std::terminate 路径），但
 * 此时词典已经注册进资源管理器。为了让 CLI 能继续走 create_session，
 * fatal handler 在“可逃逸”窗口内 siglongjmp 回调用点，把这次终止当作
 * 可上报的失败，而不是直接结束进程。
 */
static sigjmp_buf g_fatal_jmp;
static volatile sig_atomic_t g_fatal_escape_armed;
static volatile sig_atomic_t g_fatal_seen;

static void type_fatal_handler(const char *message, int length)
{
    fprintf(stderr, "ENGINE FATAL len=%d message=", length);
    if (message != NULL) {
        if (length > 0) {
            fwrite(message, 1, (size_t)length, stderr);
        } else {
            fputs(message, stderr);
        }
    }
    fputc('\n', stderr);
    if (g_fatal_escape_armed) {
        g_fatal_seen = 1;
        siglongjmp(g_fatal_jmp, 1);
    }
    fflush(NULL);
    _exit(90);
}

/*
 * 全局 UserID 单例（0x102740240）。
 *
 * 官方链路是：initialize 时由配置服务组件（TU 0x101182d40 的
 * __function::__func<wxime::utils::$_1>）读 wxime_config 里的 4 个
 * string_view，调 UserID 构造器 0x101182860，再把结果写进
 * 0x102740240。宿主没有 App 层填这些字符串，组件回调会因为空串
 * stoull 抛 std::invalid_argument；不注册该组件则单例一直为 NULL，
 * 后续任何 get 都走“空串默认构造”的坏路径。
 *
 * 这里直接调构造器：4 个参数用 libc++ 短字符串 "0"（首字节 0x02 是
 * SSO 长度标记），platform/package 两个枚举给 0，把返回的 unique_ptr
 * 写进全局槽。之后 create_session 里的全局配置读取就能拿到非空 uin。
 */
static int install_global_user_id(void)
{
    static uint8_t string_a[24] = { 0x02, '0' };
    static uint8_t string_b[24] = { 0x02, '0' };
    static uint8_t string_c[24] = { 0x02, '0' };
    static uint8_t string_d[24] = { 0x02, '0' };
    uint8_t out[0x40];
    int32_t platform = 0;
    int32_t package_type = 0;
    uint64_t args[7];
    uint64_t rax = 0;
    uint64_t object = 0;
    uint64_t existing = 0;
    int rc;

    memcpy(&existing, (const void *)(uintptr_t)0x102740240ULL,
           sizeof(existing));
    if (existing != 0) {
        return WERR_OK;
    }
    memset(out, 0, sizeof(out));
    args[0] = (uint64_t)(uintptr_t)out;
    args[1] = (uint64_t)(uintptr_t)string_a;
    args[2] = (uint64_t)(uintptr_t)string_b;
    args[3] = (uint64_t)(uintptr_t)string_c;
    args[4] = (uint64_t)(uintptr_t)&platform;
    args[5] = (uint64_t)(uintptr_t)&package_type;
    args[6] = (uint64_t)(uintptr_t)string_d;
    rc = wcall_multi(0x101182860ULL, 7, args, &rax);
    if (rc != WERR_OK) {
        wlog_warn("phase=type user_id_call rc=%d", rc);
        return rc;
    }
    memcpy(&object, out, sizeof(object));
    if (object == 0) {
        wlog_warn("phase=type user_id_call detail=\"构造器返回空指针\"");
        return WERR_RESULT;
    }
    memcpy((void *)(uintptr_t)0x102740240ULL, &object, sizeof(object));
    wlog_info("phase=type user_id=0x%" PRIx64, object);
    return WERR_OK;
}

/*
 * 日志 appender 运行时补丁。
 *
 * 崩溃链：0x10114bf3e（Manager::AttachKvStorage）
 *   rax = *(Manager + 0x08)      ; Impl
 *   rdi = *(Impl + 0x70)         ; appender
 *   rax = *(rdi)                 ; vtable
 *   call *0x18(%rax)             ; appender->Log(...)
 * App 的日志初始化没有跑，Impl+0x70 为 NULL，用户词典第一条带 KV 的日志
 * 就解引用空指针。这里直接把 Impl+0x70 换成一个宿主自建的假 appender：
 * 对象首字段是 vtable 指针，vtable 所有项都指向 `xor eax,eax; ret`，
 * 因此 +0x18 的 Log 调用只会返回 0，不会写任何东西。
 *
 * 地址全部写死并按 S05 的规矩做运行期校验：Manager/Impl 非空、槽位地址
 * 可读、写入后回读一致；任一失败返回 WERR_RESULT（CLI 退出 9）或
 * WERR_INPUT（退出 3），并在日志里报出版本不匹配。
 */
#define LOG_MANAGER_GETTER 0x10114bfb0ULL
#define LOG_MANAGER_GLOBAL 0x10273f628ULL
#define LOG_IMPL_APPENDER_OFFSET 0x70

static uint64_t log_appender_noop(void)
{
    return 0;
}

struct wtype_fake_appender {
    void **vtable;
};

static void *g_fake_appender_vtable[32];
static struct wtype_fake_appender g_fake_appender;
static bool g_fake_appender_ready;

static void init_fake_appender(void)
{
    size_t i;

    if (g_fake_appender_ready) {
        return;
    }
    for (i = 0; i < sizeof(g_fake_appender_vtable)
                        / sizeof(g_fake_appender_vtable[0]);
         i++) {
        g_fake_appender_vtable[i] = (void *)(uintptr_t)&log_appender_noop;
    }
    g_fake_appender.vtable = g_fake_appender_vtable;
    g_fake_appender_ready = true;
}

int wtype_patch_log_appender(void)
{
    uint64_t manager = 0;
    uint64_t rax = 0;
    void *impl = NULL;
    uint64_t appender = 0;
    uint64_t replacement;
    uint64_t readback = 0;
    uintptr_t slot_address;
    int rc;

    /*
     * 先读全局；为空再调懒初始化 getter。getter 内部会构造 Manager，
     * 这一步在 initialize 之后是安全的。
     */
    memcpy(&manager, (const void *)(uintptr_t)LOG_MANAGER_GLOBAL,
           sizeof(manager));
    if (manager == 0) {
        rc = wcall_multi(LOG_MANAGER_GETTER, 0, NULL, &rax);
        if (rc != WERR_OK) {
            wlog_error("phase=type log_manager getter rc=%d", rc);
            return rc;
        }
        /*
         * getter 可能直接返回镜像里的静态 Manager（0x10273f630），
         * 不一定写全局 0x10273f628；优先用返回值，只有返回 0 时才
         * 再读一次全局。
         */
        manager = rax;
        if (manager == 0) {
            memcpy(&manager, (const void *)(uintptr_t)LOG_MANAGER_GLOBAL,
                   sizeof(manager));
        }
    }
    if (manager == 0) {
        wlog_error("phase=type log_manager detail=\"Manager 为空，"
                   "版本不匹配\"");
        return WERR_INPUT;
    }
    if (wcall_readable_span((uintptr_t)manager + 8, 8) < 8) {
        wlog_error("phase=type log_manager=0x%" PRIx64
                   " detail=\"Manager+8 不可读，版本不匹配\"", manager);
        return WERR_INPUT;
    }
    memcpy(&impl, (const void *)(uintptr_t)(manager + 8), sizeof(impl));
    if (impl == NULL) {
        wlog_error("phase=type log_manager=0x%" PRIx64
                   " detail=\"Impl 为空，版本不匹配\"", manager);
        return WERR_INPUT;
    }
    slot_address = (uintptr_t)impl + LOG_IMPL_APPENDER_OFFSET;
    if (wcall_readable_span(slot_address, 8) < 8) {
        wlog_error("phase=type log_impl=%p detail=\"Impl+0x70 不可读，"
                   "版本不匹配\"", impl);
        return WERR_INPUT;
    }
    memcpy(&appender, (const void *)slot_address, sizeof(appender));
    if (appender != 0) {
        wlog_verbose("phase=type log_appender=0x%" PRIx64
                     " detail=\"已存在，保持原值\"", appender);
        return WERR_OK;
    }

    init_fake_appender();
    replacement = (uint64_t)(uintptr_t)&g_fake_appender;
    memcpy((void *)slot_address, &replacement, sizeof(replacement));
    memcpy(&readback, (const void *)slot_address, sizeof(readback));
    if (readback != replacement) {
        wlog_error("phase=type log_impl=%p detail=\"Impl+0x70 写入后回读"
                   "不一致，版本不匹配\"", impl);
        return WERR_INPUT;
    }
    wlog_info("phase=type log_appender=0x%" PRIx64
              " detail=\"已替换为宿主假 appender（no-op）\"",
              replacement);
    return WERR_OK;
}

int wtype_run(const wmacho *macho, const wsession_api *api,
              const wtype_options *options, wtype_result *result)
{
    wtype_listener_ctx listener_ctx;
    wengine_init_result init_result;
    wsession_config config;
    wsession_input input;
    char engine_dir[4096];
    char dict_dir[4096];
    char user_dict_dir[4096];
    const char *engine_path;
    uint64_t session = 0;
    int ret = 0;
    int rc;
    int written;

    if (macho == NULL || api == NULL || options == NULL || result == NULL
        || options->text == NULL) {
        return WERR_INPUT;
    }
    memset(result, 0, sizeof(*result));
    set_result_input(result, options->text);

    engine_path = options->engine_dir;
    if (engine_path == NULL || engine_path[0] == '\0') {
        if (!wtype_default_engine_dir(engine_dir, sizeof(engine_dir))) {
            wlog_error("phase=type detail=\"无法确定 state/engine 目录\"");
            return WERR_INPUT;
        }
        engine_path = engine_dir;
    }
    wlog_info("phase=type engine_dir=\"%s\"", engine_path);

    /*
     * 先建全局 UserID 再 initialize：user_id.cpp 的 mod_init 组件如果在
     * initialize 期间被调用，会走“空串默认构造”路径 stoull 抛异常。
     * 宿主自己已经能构造出合法 UserID（见 install_global_user_id），
     * 提前写入全局槽，组件拿到的就是非空对象。
     */
    rc = install_global_user_id();
    if (rc != WERR_OK) {
        wlog_warn("phase=type step=global_user_id pre rc=%d", rc);
    }
    wengine_set_fatal_handler(type_fatal_handler);
    rc = wengine_initialize(macho, engine_path, &init_result);
    if (rc != WERR_OK) {
        wlog_error("phase=type step=initialize rc=%d", rc);
        return rc;
    }
    dump_engine_globals();
    rc = install_global_user_id();
    if (rc != WERR_OK) {
        wlog_warn("phase=type step=global_user_id rc=%d", rc);
    }
    rc = wtype_patch_log_appender();
    if (rc != WERR_OK) {
        wlog_error("phase=type step=log_appender rc=%d", rc);
        return rc;
    }

    if (!options->no_dicts) {
        if (!wtype_locate_dict_dir(options->app, options->dict_dir, dict_dir,
                                   sizeof(dict_dir))) {
            wlog_error("phase=type detail=\"找不到 imeData.bundle；"
                       "用 --dict-dir 指定\"");
            return WERR_INPUT;
        }
        wlog_info("phase=type dict_dir=\"%s\"", dict_dir);
        written = snprintf(user_dict_dir, sizeof(user_dict_dir),
                           "%s/user_dict", engine_path);
        if (written <= 0 || (size_t)written >= sizeof(user_dict_dir)) {
            wlog_error("phase=type detail=\"user_dict 路径过长\"");
            return WERR_INPUT;
        }
        if (mkdir(user_dict_dir, 0775) != 0 && errno != EEXIST) {
            int saved = errno;

            wlog_error("phase=type path=\"%s\" errno=%d detail=\"%s\"",
                       user_dict_dir, saved, strerror(saved));
            return WERR_INPUT;
        }
        g_fatal_seen = 0;
        if (sigsetjmp(g_fatal_jmp, 1) == 0) {
            g_fatal_escape_armed = 1;
            rc = load_dicts(macho, api, dict_dir,
                            getenv("WETYPE_EMPTY_USER_DICT") != NULL
                                ? ""
                                : user_dict_dir,
                            options->load_all);
            g_fatal_escape_armed = 0;
        } else {
            /*
             * 走到这里说明词典已经 mmap/注册完，引擎在收尾时终止。
             * 继续建会话，让上层看到真实能力；fatal 文本已经打到 stderr。
             */
            g_fatal_escape_armed = 0;
            rc = WERR_OK;
        }
        if (rc != WERR_OK) {
            return rc;
        }
    }

    wsession_config_init(&config);
    rc = wsession_create(macho, api, &config, &session);
    if (rc != WERR_OK) {
        wlog_error("phase=type step=create_session rc=%d", rc);
        return rc;
    }
    wlog_info("phase=type session=0x%" PRIx64, session);

    memset(&listener_ctx, 0, sizeof(listener_ctx));
    listener_ctx.result = result;
    listener_ctx.dump = options->dump_events;
    listener_ctx.session = session;
    rc = wsession_add_listener(macho, api, session, session_event,
                               &listener_ctx);
    if (rc != WERR_OK) {
        wlog_error("phase=type step=add_listener rc=%d", rc);
        return rc;
    }

    memset(&input, 0, sizeof(input));
    input.text = options->text;
    input.text_len = (int32_t)strlen(options->text);
    input.context = "";
    input.context_len = 0;
    input.flags = 0x10; /* 整串输入；官方注释里 flags 的 0x10 位表示一次性送整串 */
    rc = wsession_process_input(macho, api, session, &input, &ret);
    if (rc != WERR_OK) {
        wlog_error("phase=type step=process_input rc=%d", rc);
        return rc;
    }
    collect_candidates(macho, api, session, result);
    if (options->keys) {
        /*
         * --keys：按字节逐个送按键（flags=0），每次之后重新收集，保留最后
         * 一次非空候选表。
         */
        size_t length = strlen(options->text);
        size_t i;

        for (i = 0; i < length; i++) {
            char key = options->text[i];
            wtype_result per_key;

            memset(&per_key, 0, sizeof(per_key));
            input.text = &key;
            input.text_len = 1;
            input.flags = 0;
            rc = wsession_process_input(macho, api, session, &input, &ret);
            if (rc != WERR_OK) {
                wlog_error("phase=type step=process_input key=%zu rc=%d", i,
                           rc);
                return rc;
            }
            collect_candidates(macho, api, session, &per_key);
            if (per_key.count > 0) {
                *result = per_key;
                snprintf(result->input, sizeof(result->input), "%s",
                         options->text);
            }
        }
    }
    wlog_info("phase=type process_input ret=%d events=%" PRIu64
              " candidates=%zu", ret, listener_ctx.events, result->count);

    if (options->select > 0) {
        /*
         * 阻塞点：wxime_select_candidate（0x1008fd7a0）的 12 个参数
         * （rdi..r9 + 6 个栈参数）含义尚未确认，两个官方调用点传的
         * 结构体也不一样。没有确认前不做“猜测式调用”，避免越界写。
         */
        wlog_error("phase=type step=select detail=\"wxime_select_candidate"
                   " 的参数语义尚未确认，--select 暂不可用\"");
        return WERR_INPUT;
    }
    return WERR_OK;
}
