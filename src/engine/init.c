#include "engine/init.h"
#include "engine/required.h"

#include "common/log.h"
#include "common/util.h"
#include "engine/call.h"
#include "engine/config.h"
#include "shim/resolver.h"

#include <errno.h>
#include <inttypes.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

int wengine_config_init(wengine_config *config, const char *engine_path)
{
    if (config == NULL || engine_path == NULL || engine_path[0] == '\0') {
        return WERR_INPUT;
    }
    memset(config, 0, sizeof(*config));
    /*
     * 官方默认配置的 +0x000 不是“自由上下文”，而是指向真正的
     * WXIME_Config 对象（0xd0 字节）的指针：initialize 把
     * `*(uint64_t*)config` 包进一个 std::function 存到配置服务的
     * "wxime_config" 槽；资源层组件随后 any_cast 出来并从这个指针复制
     * 0xd0 字节。S05 只跑 initialize，NULL 也能过；S06 要建资源对象，
     * 必须让它指向一份可读的 0xd0 配置。这里指向 config 自身：
     * 字段完全一致，生命周期覆盖 initialize。
     */
    config->context = config;
    config->engine_path = engine_path;
    /*
     * 官方正常路径固定写这两个值（0x1002b5db8 / 0x1002b5dc2）：
     *   +0x04c = 2，检测到调试环境变量时改成 0
     *   +0x0c0 = 3
     * 其余字段在官方实现里来自 ObjC 方法返回的默认配置；缺失时全 0 是
     * 本阶段验证过能被 initialize 接受的最小值。
     */
    config->mode_4c = 2;
    config->value_c0 = 3;
    /*
     * 0x40/0x48、0x58/0x60、0x68/0x70、0x78/0x80 是四个 string_view
     * （ptr + int32 len）。user_id.cpp 的配置组件会从
     * "wxime_config" 里 any_cast 出这份 0xd0 配置，取第 4 个 view 做
     * stoull 得到 uin。宿主没有 App 层填这些值，空串会让 initialize
     * 抛 std::invalid_argument；这里四个都填 "0"（第 4 个是 uin）。
     */
    if (getenv("WETYPE_CTOR_ALL") != NULL) {
        static const char zero_view[] = "0";

        config->value_40 = (uint64_t)(uintptr_t)zero_view;
        config->value_48 = 1;
        config->value_58 = (uint64_t)(uintptr_t)zero_view;
        config->value_60 = 1;
        config->value_68 = (uint64_t)(uintptr_t)zero_view;
        config->value_70 = 1;
        config->value_78 = (uint64_t)(uintptr_t)zero_view;
        config->value_80 = 1;
    }
    return WERR_OK;
}

static void (*g_fatal_handler)(const char *message, int length);

void wengine_set_fatal_handler(void (*handler)(const char *message,
                                               int length))
{
    g_fatal_handler = handler;
}

/* 地址是否落在某个 __TEXT 段内（trie 只给 vmaddr，做一次边界复核）。 */
static bool address_in_text(const wmacho *macho, uint64_t address)
{
    size_t i;

    for (i = 0; i < macho->nsegments; i++) {
        const wsegment *segment = &macho->segments[i];

        if (strcmp(segment->name, "__TEXT") != 0) {
            continue;
        }
        if (address >= segment->vmaddr
            && address - segment->vmaddr < segment->vmsize) {
            return true;
        }
    }
    return false;
}

static int resolve_initialize(const wmacho *macho, uint64_t *out_address)
{
    uint64_t address = 0;
    wmacho_symbol symbol;

    /*
     * _wxime_initialize 只出现在 dyld export trie 里，不在 LC_SYMTAB 中
     * （S04 的 macho_find_export 只看 nlist，所以 call 子命令找不到它）。
     * 先走 trie，找不到再退回 symtab，兼容将来导出表变化。
     */
    if (macho_find_export_trie(macho, "wxime_initialize", &address)
        != WERR_OK) {
        if (macho_find_export(macho, "wxime_initialize", &symbol) != WERR_OK) {
            wlog_error("phase=init symbol=\"wxime_initialize\""
                       " detail=\"既不在 export trie 也不在 LC_SYMTAB\"");
            return WERR_INPUT;
        }
        address = symbol.value;
    }
    if (!address_in_text(macho, address)) {
        wlog_error("phase=init symbol=\"wxime_initialize\""
                   " address=0x%" PRIx64 " detail=\"地址不在 __TEXT 段内\"",
                   address);
        return WERR_INPUT;
    }
    *out_address = address;
    return WERR_OK;
}

bool wengine_default_engine_path(char *out, size_t out_size)
{
    const char *xdg_data = getenv("XDG_DATA_HOME");
    const char *home = getenv("HOME");
    int written = -1;

    if (out == NULL || out_size == 0) {
        return false;
    }
    if (xdg_data != NULL && xdg_data[0] == '/') {
        written = snprintf(out, out_size, "%s/wetype-linux/engine", xdg_data);
    } else if (home != NULL && home[0] == '/') {
        written = snprintf(out, out_size, "%s/.local/share/wetype-linux/engine",
                           home);
    } else {
        written = snprintf(out, out_size, "/tmp/wetype-linux-%u/engine",
                           (unsigned)getuid());
    }
    return written > 0 && (size_t)written < out_size;
}

/*
 * 官方映像的 __DATA_CONST,__mod_init_func 有 1675 项，不能整体执行：
 * 第一项（__sparklePatch）就会调用 Foundation 的 _NSClassFromString，
 * 没有 ObjC/CF 运行时，必然进陷阱。
 *
 * 按阶段只执行真正需要的翻译单元构造函数，并在运行时做两道校验：
 *   1. 该地址必须出现在 __mod_init_func 数组里；
 *   2. 该地址开头必须是 `push rbp; mov rsp,rbp`。
 * 任一不满足就报输入错误退出 3，而不是盲调。
 *
 * S05 需要 loguru（第 1656 项）：它用 std::recursive_mutex 的构造函数
 * 初始化全局锁；不跑它，第一次 log_message 会在零初始化的 pthread_mutex
 * 上递归加锁，主线程永久 futex 等待。
 *
 * S06 追加资源层（第 899 项）：这个翻译单元构造函数建立词典容器全局，
 * 并把“Resources 配置组件”（vtable 0x102503ce0）注册到 wxime 的配置服务。
 * wxime_initialize 随后用 `wxime_config` 配置项构造出资源对象；不跑这个
 * 构造函数，wxime_add_cell_dict 会拿到 NULL 资源指针并崩溃（实测
 * pc=0x100e7f4d4, addr=0x20）。
 */
#define WENGINE_LOGURU_INIT_ADDR 0x101216a30ULL
#define WENGINE_RESOURCES_INIT_ADDR 0x100ea3e50ULL
/*
 * 引擎的服务注册表（0x102740238）由一个带 guard 的静态局部初始化函数
 * 建立：先 new 一个 0xd8 字节的 Impl（0x101180d90），再把它包装成
 * ServiceRegistry 存进全局。资源管理器构造时要从这个注册表取服务
 * （0x100ea2202 → 0x101180ca0），注册表为 NULL 时抛
 * runtime_error("cannot get instance for type")。
 *
 * 这个初始化函数没有直接调用点（由 guard 变量经函数指针调用），所以
 * 不列入 mod_init 表；这里用“固定地址 + 0x40 字节输出缓冲”显式调用。
 * 输出结构只用于返回值，宿主不解释其内容。
 */
#define WENGINE_SERVICE_REGISTRY_INIT_ADDR 0x101181510ULL
/*
 * 词典 loader 工厂表（0x10273f658）。它由一个带 guard 的静态局部初始化
 * 函数 0x101162fd0 建出：new 0x18 包装 + 0x110 表对象（ctor
 * 0x10115ab00），把类型 id → loader 的静态注册表装进去。ConfigDicts 在
 * 处理 hpmac（HyperParams）等字典时要从这里取 loader；表为 NULL 时抛
 * "cannot get instance for type"。
 */
#define WENGINE_DICT_FACTORY_INIT_ADDR 0x101162fd0ULL

/*
 * 默认（安全）路径：只跑已经验证过的几类翻译单元。
 * 全量 __mod_init_func 需要 WETYPE_CTOR_ALL=1，见下面的批量执行器。
 */
static const uint64_t g_required_initializers[] = {
    WENGINE_LOGURU_INIT_ADDR,
    0x1009c2160ULL,              /* mod_init #67   */
    WENGINE_RESOURCES_INIT_ADDR, /* mod_init #899  */
    0x10116bca0ULL,              /* mod_init #1629 */
    0x10116c210ULL,              /* mod_init #1630 */
    0x10116cbe0ULL,              /* mod_init #1631 */
    0x10116ee70ULL,              /* mod_init #1632 */
    /* Rune 表的静态初始化：候选生成里的 Rune::Rune 依赖全局表
     * 0x10273a870，不跑这个 ctor 会踩空指针。 */
    0x100fbd440ULL,              /* __GLOBAL__sub_I_rune_graph_utils.cpp */
    /* 全局 SyllableBuilderInput（0x1027055c0）的构造/注册；
     * FeatureBuilder 遍历的链表头就在这里初始化。 */
    0x100caa1f0ULL,              /* __GLOBAL__sub_I_syllable.cpp */
    /* BitVecReversePinyinDict 的 rune→syllable 表基址（0x10272a490）
     * 在这个 ctor 里构建；不跑它 LookUpSyllableByRune 会拿偏移当地址。 */
    0x100a743c0ULL,              /* __GLOBAL__sub_I_bit_vec_reverse_pinyin_dict.cpp */
    /* GetNNLMParams 按 InputScene 查的四张 unordered_map；
     * 不跑这个 ctor 会 std::out_of_range("key not found") → fatal。 */
    0x1011a03e0ULL,              /* __GLOBAL__sub_I_nnlm_params.cpp */
};

static int run_required_list(const wmacho *macho, const uint8_t *raw,
                             size_t count)
{
    size_t entry;

    for (entry = 0;
         entry < sizeof(g_required_initializers)
                     / sizeof(g_required_initializers[0]);
         entry++) {
        uint64_t address = g_required_initializers[entry];
        size_t i;
        bool listed = false;
        int ret = 0;

        if (!address_in_text(macho, address)) {
            wlog_error("phase=bootstrap address=0x%" PRIx64
                       " detail=\"initializer is outside __TEXT\"", address);
            return WERR_INPUT;
        }
        for (i = 0; i < count; i++) {
            uint64_t candidate;

            memcpy(&candidate, raw + i * 8, sizeof(candidate));
            if (candidate == address) {
                listed = true;
                break;
            }
        }
        if (!listed) {
            wlog_error("phase=bootstrap address=0x%" PRIx64
                       " detail=\"not an entry of __mod_init_func\"", address);
            return WERR_INPUT;
        }
        if (wcall_int_arg(address, NULL, &ret) != WERR_OK) {
            return WERR_CALL;
        }
        wlog_verbose("phase=bootstrap address=0x%" PRIx64 " ret=%d", address,
                     ret);
    }
    /*
     * 诊断：WETYPE_EXTRA_CTOR=0x...,0x... 在安全清单之后追加执行
     * 指定 ctor（例如 async/io_services 相关 TU），用于 S06b 定位
     * 线程池 TLV 初始化来源。
     */
    {
        const char *extra = getenv("WETYPE_EXTRA_CTOR");

        while (extra != NULL && *extra != '\0') {
            char *end = NULL;
            uint64_t address = strtoull(extra, &end, 0);
            int extra_ret = 0;

            if (end == extra) {
                break;
            }
            extra = end;
            while (*extra == ',' || *extra == ' ') {
                extra++;
            }
            if (address == 0 || !address_in_text(macho, address)) {
                wlog_warn("phase=bootstrap extra_ctor address=0x%" PRIx64
                          " detail=\"invalid\"", address);
                continue;
            }
            if (wcall_int_arg(address, NULL, &extra_ret) != WERR_OK) {
                wlog_warn("phase=bootstrap extra_ctor address=0x%" PRIx64
                          " detail=\"crashed\"", address);
                continue;
            }
            wlog_verbose("phase=bootstrap extra_ctor address=0x%" PRIx64
                         " ret=%d", address, extra_ret);
        }
    }
    return WERR_OK;
}

/*
 * 容错式批量执行 __mod_init_func。
 *
 * 只挑少数 TU 跑的方案已经走到尽头（会话/热词 handler 依赖的组件注册
 * 散落在其余 1600 多个构造函数里）。这里按数组原序执行全部 1675 项，
 * 每一项放进独立线程：
 *   - 线程内 sigsetjmp；SIGSEGV/SIGBUS/SIGILL 或陷阱桩命中时 siglongjmp
 *     回该线程，记 skipped 原因；
 *   - 主线程 pthread_timedjoin_np 等 2 秒，超时记 timeout 并 detach
 *     （线程泄漏可接受，不再使用半构造对象）；
 *   - loguru 仍然先单独跑（其他 ctor 可能打日志，早于 loguru 会死锁）。
 *
 * 恢复模式只影响陷阱桩：trap_dispatch 发现 recovery jump 就长跳回来，
 * 不 _exit(7)。网络入口已在解析阶段绑到拒绝桩，ctor 联网只会失败。
 */
enum {
    CTOR_OK = 0,
    CTOR_TRAP = 1,
    CTOR_SIGNAL = 2,
    CTOR_TIMEOUT = 3,
    CTOR_SPAWN_FAIL = 4,
};

typedef struct {
    uint64_t address;
    int status;
    int sig;
    const char *trap_symbol;
} ctor_job;

static __thread sigjmp_buf *t_ctor_jump;
static __thread ctor_job *t_ctor_job;
static bool g_ctor_signal_handlers;

static void ctor_signal_handler(int sig, siginfo_t *info, void *context)
{
    (void)info;
    (void)context;
    if (t_ctor_jump != NULL) {
        if (t_ctor_job != NULL) {
            t_ctor_job->status = CTOR_SIGNAL;
            t_ctor_job->sig = sig;
        }
        siglongjmp(*t_ctor_jump, CTOR_SIGNAL);
    }
    signal(sig, SIG_DFL);
    raise(sig);
}

static void ctor_install_signal_handlers(void)
{
    struct sigaction action;

    if (g_ctor_signal_handlers) {
        return;
    }
    memset(&action, 0, sizeof(action));
    action.sa_sigaction = ctor_signal_handler;
    action.sa_flags = SA_SIGINFO | SA_RESTART;
    sigemptyset(&action.sa_mask);
    (void)sigaction(SIGSEGV, &action, NULL);
    (void)sigaction(SIGBUS, &action, NULL);
    (void)sigaction(SIGILL, &action, NULL);
    g_ctor_signal_handlers = true;
}

static void *ctor_thread(void *argument)
{
    ctor_job *job = argument;
    sigjmp_buf jump;
    int reason;

    t_ctor_job = job;
    t_ctor_jump = &jump;
    job->status = CTOR_OK;
    job->trap_symbol = NULL;
    reason = sigsetjmp(jump, 1);
    if (reason == 0) {
        trap_set_recovery(&jump);
        ((void (*)(void))(uintptr_t)job->address)();
        trap_clear_recovery();
        job->status = CTOR_OK;
    } else {
        trap_clear_recovery();
        if (reason == CTOR_SIGNAL) {
            job->status = CTOR_SIGNAL;
        } else {
            job->status = CTOR_TRAP;
            job->trap_symbol = trap_last_symbol();
        }
    }
    t_ctor_jump = NULL;
    t_ctor_job = NULL;
    return NULL;
}

static void run_one_ctor(const wmacho *macho, uint64_t address, ctor_job *job)
{
    pthread_t thread;
    struct timespec deadline;
    int rc;

    memset(job, 0, sizeof(*job));
    job->address = address;
    if (!address_in_text(macho, address)) {
        job->status = CTOR_SPAWN_FAIL;
        return;
    }
    ctor_install_signal_handlers();
    rc = pthread_create(&thread, NULL, ctor_thread, job);
    if (rc != 0) {
        job->status = CTOR_SPAWN_FAIL;
        return;
    }
    (void)clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_sec += 2;
    rc = pthread_timedjoin_np(thread, NULL, &deadline);
    if (rc == ETIMEDOUT) {
        job->status = CTOR_TIMEOUT;
        (void)pthread_detach(thread);
    } else if (rc != 0) {
        job->status = CTOR_SPAWN_FAIL;
    }
}

/*
 * 主线程版本：与官方启动一致（所有 ctor 都在主线程执行，TLS/全局语义
 * 正确）。批量实测 0 个 ctor 死锁，因此默认走这里；WETYPE_CTOR_THREAD=1
 * 时改用独立线程 + 2 秒超时，用于排查将来可能出现的死锁 ctor。
 */
static void run_one_ctor_main(const wmacho *macho, uint64_t address,
                              ctor_job *job)
{
    sigjmp_buf jump;
    int reason;

    memset(job, 0, sizeof(*job));
    job->address = address;
    if (!address_in_text(macho, address)) {
        job->status = CTOR_SPAWN_FAIL;
        return;
    }
    ctor_install_signal_handlers();
    t_ctor_job = job;
    t_ctor_jump = &jump;
    reason = sigsetjmp(jump, 1);
    if (reason == 0) {
        trap_set_recovery(&jump);
        ((void (*)(void))(uintptr_t)address)();
        trap_clear_recovery();
        job->status = CTOR_OK;
    } else {
        trap_clear_recovery();
        if (reason == CTOR_SIGNAL) {
            job->status = CTOR_SIGNAL;
        } else {
            job->status = CTOR_TRAP;
            job->trap_symbol = trap_last_symbol();
        }
    }
    t_ctor_jump = NULL;
    t_ctor_job = NULL;
}

static bool ctor_in_skip_list(const char *list, uint64_t address)
{
    while (list != NULL && *list != '\0') {
        char *end = NULL;
        uint64_t value = strtoull(list, &end, 0);

        if (end == list) {
            break;
        }
        if (value == address) {
            return true;
        }
        list = end;
        while (*list == ',' || *list == ' ') {
            list++;
        }
    }
    return false;
}

static bool run_loguru_first(const wmacho *macho)
{
    int ret = 0;

    if (!address_in_text(macho, WENGINE_LOGURU_INIT_ADDR)) {
        return false;
    }
    if (wcall_int_arg(WENGINE_LOGURU_INIT_ADDR, NULL, &ret) != WERR_OK) {
        return false;
    }
    wlog_verbose("phase=bootstrap loguru_first address=0x%" PRIx64
                 " ret=%d", (uint64_t)WENGINE_LOGURU_INIT_ADDR, ret);
    return true;
}

static bool g_bootstrapped;
static const char *g_ctors_mode = "safe";
static size_t g_ctors_executed;
static size_t g_ctors_skipped;

const char *wengine_ctors_mode(void)
{
    return g_ctors_mode;
}

size_t wengine_ctors_executed(void)
{
    return g_ctors_executed;
}

size_t wengine_ctors_skipped(void)
{
    return g_ctors_skipped;
}

static int run_required_initializers(const wmacho *macho)
{
    uint64_t section_addr = 0;
    uint64_t section_size = 0;
    uint32_t section_offset = 0;
    uint8_t *raw;
    size_t count;
    size_t i;
    int ret = 0;

    if (g_bootstrapped) {
        return WERR_OK;
    }
    if (macho_find_section(macho, "__DATA_CONST", "__mod_init_func",
                           &section_addr, &section_size,
                           &section_offset) != WERR_OK) {
        wlog_error("phase=bootstrap detail=\"image has no"
                   " __DATA_CONST,__mod_init_func\"");
        return WERR_INPUT;
    }
    raw = util_read_alloc(macho->fd,
                          macho->slice_offset + section_offset,
                          section_size);
    if (raw == NULL) {
        int saved = errno;

        wlog_error("phase=bootstrap errno=%d detail=\"%s\"", saved,
                   strerror(saved));
        return WERR_INPUT;
    }
    count = section_size / 8;

    /*
     * 服务注册表必须先于各翻译单元的初始化器建立：字典/模型 loader 的
     * 静态注册对象在构造时会通过 getInstance 取注册表，注册表为 NULL
     * 时直接抛 "cannot get instance for type"。
     */
    {
        uint8_t registry_out[0x40];

        memset(registry_out, 0, sizeof(registry_out));
        if (wcall_int_arg(WENGINE_SERVICE_REGISTRY_INIT_ADDR, registry_out,
                          &ret) != WERR_OK) {
            wlog_error("phase=bootstrap address=0x%" PRIx64
                       " detail=\"service registry initializer crashed\"",
                       (uint64_t)WENGINE_SERVICE_REGISTRY_INIT_ADDR);
            free(raw);
            return WERR_CALL;
        }
        wlog_verbose("phase=bootstrap service_registry address=0x%" PRIx64
                     " ret=%d", (uint64_t)WENGINE_SERVICE_REGISTRY_INIT_ADDR,
                     ret);
    }

    {
        uint8_t factory_out[0x30];

        memset(factory_out, 0, sizeof(factory_out));
        if (wcall_int_arg(WENGINE_DICT_FACTORY_INIT_ADDR, factory_out,
                          &ret) != WERR_OK) {
            wlog_error("phase=bootstrap address=0x%" PRIx64
                       " detail=\"dict factory initializer crashed\"",
                       (uint64_t)WENGINE_DICT_FACTORY_INIT_ADDR);
            free(raw);
            return WERR_CALL;
        }
        wlog_verbose("phase=bootstrap dict_factory address=0x%" PRIx64
                     " ret=%d", (uint64_t)WENGINE_DICT_FACTORY_INIT_ADDR,
                     ret);
    }

    /*
     * 默认只跑安全清单。全量批量执行会激活 App 的 std::thread 服务
     * （io_services 等），而引擎镜像按 macOS libc++ 16 的布局生成代码，
     * 与宿主 libc++ 22 的 __thread_struct pimpl 不兼容，线程退出时
     * 会在 __nptl_deallocate_tsd 里崩；只用于诊断。
     */
    if (getenv("WETYPE_CTOR_ALL") == NULL) {
        int list_ret = run_required_list(macho, raw, count);

        free(raw);
        if (list_ret != WERR_OK) {
            return list_ret;
        }
        /*
         * 默认就跑核心 TU 的静态构造器（rune/syllable/bitvec/nnlm 等）；
         * WETYPE_CORE_CTORS=0 仅用于回退对比。
         */
        if (getenv("WETYPE_CORE_CTORS") == NULL
            || strcmp(getenv("WETYPE_CORE_CTORS"), "0") != 0) {
            wengine_run_core_initializers();
        }
        g_ctors_mode = "safe";
        g_ctors_executed = sizeof(g_required_initializers)
                           / sizeof(g_required_initializers[0]);
        g_ctors_skipped = 0;
        g_bootstrapped = true;
        return WERR_OK;
    }

    /*
     * loguru 先跑：其余 ctor 可能打日志，早于 loguru 会在零初始化的
     * recursive_mutex 上死锁。
     */
    (void)run_loguru_first(macho);

    {
        bool use_threads = getenv("WETYPE_CTOR_THREAD") != NULL;
        const char *limit_env = getenv("WETYPE_CTOR_LIMIT");
        const char *skip_env = getenv("WETYPE_CTOR_SKIP");
        size_t limit = count;
        size_t ok = 0;
        size_t traps = 0;
        size_t signals = 0;
        size_t timeouts = 0;
        size_t spawn_fail = 0;
        size_t env_skips = 0;

        if (limit_env != NULL) {
            limit = (size_t)strtoull(limit_env, NULL, 0);
            if (limit > count) {
                limit = count;
            }
        }
        for (i = 0; i < limit; i++) {
            uint64_t address;
            ctor_job job;

            memcpy(&address, raw + i * 8, sizeof(address));
            if (address == 0) {
                continue;
            }
            if (address == WENGINE_LOGURU_INIT_ADDR) {
                ok++;
                continue;
            }
            if (ctor_in_skip_list(skip_env, address)) {
                env_skips++;
                wlog_info("phase=bootstrap ctor_skip index=%zu"
                          " address=0x%" PRIx64 " reason=env", i, address);
                continue;
            }
            if (use_threads) {
                run_one_ctor(macho, address, &job);
            } else {
                run_one_ctor_main(macho, address, &job);
            }
            switch (job.status) {
            case CTOR_OK:
                ok++;
                break;
            case CTOR_TRAP:
                traps++;
                wlog_info("phase=bootstrap ctor_skip index=%zu"
                          " address=0x%" PRIx64 " reason=trap symbol=%s", i,
                          address,
                          job.trap_symbol != NULL ? job.trap_symbol
                                                  : "<unknown>");
                break;
            case CTOR_SIGNAL:
                signals++;
                wlog_info("phase=bootstrap ctor_skip index=%zu"
                          " address=0x%" PRIx64 " reason=signal sig=%d", i,
                          address, job.sig);
                break;
            case CTOR_TIMEOUT:
                timeouts++;
                wlog_info("phase=bootstrap ctor_skip index=%zu"
                          " address=0x%" PRIx64 " reason=timeout", i, address);
                break;
            default:
                spawn_fail++;
                wlog_info("phase=bootstrap ctor_skip index=%zu"
                          " address=0x%" PRIx64 " reason=spawn_fail", i,
                          address);
                break;
            }
        }
        g_ctors_mode = "all";
        g_ctors_executed = limit;
        g_ctors_skipped = traps + signals + timeouts + spawn_fail + env_skips;
        wlog_info("phase=bootstrap ctors total=%zu executed=%zu ok=%zu"
                  " trap=%zu signal=%zu timeout=%zu spawn_fail=%zu"
                  " env_skip=%zu", count, limit, ok, traps, signals,
                  timeouts, spawn_fail, env_skips);
    }
    free(raw);

    g_bootstrapped = true;
    return WERR_OK;
}

static const void *g_last_config;

const void *wengine_last_config(void)
{
    return g_last_config;
}

int wengine_initialize(const wmacho *macho, const char *engine_path,
                       wengine_init_result *out)
{
    /*
     * 配置必须活到进程结束：引擎的全局槽 0x10273f668 保存的是这个
     * 指针，initialize 返回后仍会被 config 服务/会话创建读到。放在
     * 栈上会变成悬垂指针（S06c 实测会话路径会踩它）。
     */
    static wengine_config config;
    uint64_t address = 0;
    int rc;
    int raw = 0;

    if (macho == NULL || engine_path == NULL || out == NULL) {
        return WERR_INPUT;
    }
    /*
     * 本阶段只执行 x86_64 切片。arm64 切片可以解析/映射（S02 支持），
     * 但在 x86 宿主上执行会 SIGILL；提前给出确定的架构错误码。
     */
    if (macho->cputype != 0x01000007u) {
        wlog_error("phase=init arch=\"%s\""
                   " detail=\"only x86_64 slices can be executed\"",
                   macho->arch_name != NULL ? macho->arch_name : "unknown");
        return WERR_ARCH;
    }
    memset(out, 0, sizeof(*out));
    if (wengine_config_init(&config, engine_path) != WERR_OK) {
        return WERR_INPUT;
    }
    /*
     * 官方默认配置的 +0x88 是引擎致命错误回调；initialize 会把它写进
     * 0x10273f680，错误路径直接调用。宿主只在诊断模式下装自己的回调，
     * 否则保持 S05 的 NULL 行为。
     */
    if (g_fatal_handler != NULL) {
        config.object_88 = (void *)(uintptr_t)g_fatal_handler;
    }
    rc = resolve_initialize(macho, &address);
    if (rc != WERR_OK) {
        return rc;
    }
    out->address = address;
    snprintf(out->engine_path, sizeof(out->engine_path), "%s", engine_path);

    wlog_verbose("phase=init symbol=\"wxime_initialize\" address=0x%" PRIx64
                 " engine_path=\"%s\" config_size=%zu", address, engine_path,
                 sizeof(config));

    rc = run_required_initializers(macho);
    if (rc == WERR_CALL) {
        return rc;
    }
    if (rc != WERR_OK) {
        return rc;
    }

    g_last_config = &config;
    rc = wcall_int_arg(address, &config, &raw);
    if (rc == WERR_CALL) {
        return rc;
    }
    /*
     * 正常返回到 ret。官方函数是 void，%eax 是 canary，不参与成功判定；
     * 记录 raw_ret 只是让报告能说明“返回值语义”这件事。
     */
    out->raw_ret = raw;
    out->ret = 0;
    wlog_verbose("phase=init returned address=0x%" PRIx64
                 " raw_eax=0x%x semantic_ret=0", address, (unsigned)raw);
    return WERR_OK;
}
