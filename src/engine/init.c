#include "engine/init.h"

#include "common/log.h"
#include "common/util.h"
#include "engine/call.h"
#include "engine/config.h"

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <unistd.h>

int wengine_config_init(wengine_config *config, const char *engine_path)
{
    if (config == NULL || engine_path == NULL || engine_path[0] == '\0') {
        return WERR_INPUT;
    }
    memset(config, 0, sizeof(*config));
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
    return WERR_OK;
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
 * S05 没有 ObjC/CF 运行时，必然进陷阱。
 *
 * 初始化路径真正需要的是 loguru 那个翻译单元的构造函数：
 * - 它用 std::recursive_mutex 的构造函数初始化全局锁；
 * - 它填好 loguru 的启动时间/argv0 等全局。
 * 不跑它，initialize 里第一次 log_message 会在“零初始化的 pthread_mutex”
 * 上递归加锁：glibc 默认 mutex 不是递归的，主线程会永久 futex 等待。
 *
 * 条目地址来自对本映像 __mod_init_func 的静态分析（第 1656 项）。为了
 * 不把任意地址当代码执行，运行时先确认该地址确实在 mod_init 数组里，
 * 再校验函数序言；任一条件不满足就报输入错误，而不是盲调。
 */
#define WENGINE_LOGURU_INIT_ADDR 0x101216a30ULL

static bool g_bootstrapped;

static int run_required_initializers(const wmacho *macho)
{
    uint64_t section_addr = 0;
    uint64_t section_size = 0;
    uint32_t section_offset = 0;
    uint8_t *raw;
    size_t count;
    size_t i;
    bool listed = false;
    uint8_t prologue[4];
    uint64_t prologue_offset;
    int ret = 0;

    if (g_bootstrapped) {
        return WERR_OK;
    }
    if (!address_in_text(macho, WENGINE_LOGURU_INIT_ADDR)) {
        wlog_error("phase=bootstrap address=0x%" PRIx64
                   " detail=\"loguru initializer is outside __TEXT\"",
                   (uint64_t)WENGINE_LOGURU_INIT_ADDR);
        return WERR_INPUT;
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
    for (i = 0; i < count; i++) {
        uint64_t entry;

        memcpy(&entry, raw + i * 8, sizeof(entry));
        if (entry == WENGINE_LOGURU_INIT_ADDR) {
            listed = true;
            wlog_verbose("phase=bootstrap mod_init_index=%zu"
                         " address=0x%" PRIx64, i, entry);
            break;
        }
    }
    free(raw);
    if (!listed) {
        wlog_error("phase=bootstrap address=0x%" PRIx64
                   " detail=\"not an entry of __mod_init_func\"",
                   (uint64_t)WENGINE_LOGURU_INIT_ADDR);
        return WERR_INPUT;
    }

    prologue_offset = macho->slice_offset
        + ((uint64_t)WENGINE_LOGURU_INIT_ADDR - macho->base);
    if (util_pread_full(macho->fd, prologue, sizeof(prologue),
                        prologue_offset) != 0
        || prologue[0] != 0x55 || prologue[1] != 0x48
        || prologue[2] != 0x89 || prologue[3] != 0xe5) {
        wlog_error("phase=bootstrap address=0x%" PRIx64
                   " detail=\"not a push rbp; mov rsp,rbp prologue\"",
                   (uint64_t)WENGINE_LOGURU_INIT_ADDR);
        return WERR_INPUT;
    }

    if (wcall_int_arg(WENGINE_LOGURU_INIT_ADDR, NULL, &ret) != WERR_OK) {
        return WERR_CALL;
    }
    g_bootstrapped = true;
    wlog_verbose("phase=bootstrap address=0x%" PRIx64 " ret=%d",
                 (uint64_t)WENGINE_LOGURU_INIT_ADDR, ret);
    return WERR_OK;
}

int wengine_initialize(const wmacho *macho, const char *engine_path,
                       wengine_init_result *out)
{
    wengine_config config;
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
