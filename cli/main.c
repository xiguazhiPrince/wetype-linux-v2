#include "common/log.h"
#include "common/util.h"
#include "engine/call.h"
#include "engine/init.h"
#include "image/image.h"
#include "macho/macho.h"
#include "shim/resolver.h"

#include <errno.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct {
    const char *app;
    const char *arch;
    const char *dump_binds;
    const char *probe;
    const char *symbol;
    const char *init;
    const char *engine_dir;
    bool json;
    bool verbose;
    bool init_given;
    bool engine_dir_given;
} options;

typedef enum {
    CMD_LOAD = 0,
    CMD_BIND,
    CMD_CALL,
    CMD_INIT
} wcommand;

static void print_usage(FILE *stream)
{
    fputs(
        "wetype - WeType Mach-O image loader (S05)\n"
        "\n"
        "usage:\n"
        "  wetype load --app <WeType.app | Mach-O> [--arch x86_64|arm64]\n"
        "              [--json] [--verbose]\n"
        "  wetype bind --app <WeType.app | Mach-O> [--arch x86_64|arm64]\n"
        "              [--json] [--verbose] [--dump-binds FILE] [--probe SYM]\n"
        "  wetype call --app <WeType.app | Mach-O> <SYMBOL>\n"
        "              [--arch x86_64|arm64] [--json] [--verbose]\n"
        "              [--init none]\n"
        "  wetype init --app <WeType.app | Mach-O>\n"
        "              [--arch x86_64|arm64] [--json] [--verbose]\n"
        "              [--engine-dir DIR]\n"
        "  wetype --help\n"
        "\n"
        "exit codes:\n"
        "  0 success, 2 usage error, 3 invalid input,\n"
        "  4 unsupported architecture, 5 mapping failure,\n"
        "  6 binding failure, 7 trap triggered,\n"
        "  8 signal during call, 9 invalid return value\n",
        stream);
}

static void json_string(FILE *stream, const char *value)
{
    const unsigned char *p = (const unsigned char *)value;

    fputc('"', stream);
    for (; *p != '\0'; p++) {
        switch (*p) {
        case '"':
            fputs("\\\"", stream);
            break;
        case '\\':
            fputs("\\\\", stream);
            break;
        case '\b':
            fputs("\\b", stream);
            break;
        case '\f':
            fputs("\\f", stream);
            break;
        case '\n':
            fputs("\\n", stream);
            break;
        case '\r':
            fputs("\\r", stream);
            break;
        case '\t':
            fputs("\\t", stream);
            break;
        default:
            if (*p < 0x20) {
                fprintf(stream, "\\u%04x", *p);
            } else {
                fputc(*p, stream);
            }
            break;
        }
    }
    fputc('"', stream);
}

static bool parse_options(int argc, char **argv, options *opt,
                          bool *want_help)
{
    int i;

    memset(opt, 0, sizeof(*opt));
    opt->arch = WMACHO_DEFAULT_ARCH;
    *want_help = false;

    for (i = 2; i < argc; i++) {
        const char *arg = argv[i];

        if (strcmp(arg, "--help") == 0 || strcmp(arg, "-h") == 0) {
            *want_help = true;
            return true;
        }
        if (strcmp(arg, "--json") == 0) {
            opt->json = true;
            continue;
        }
        if (strcmp(arg, "--verbose") == 0 || strcmp(arg, "-v") == 0) {
            opt->verbose = true;
            continue;
        }
        if (strcmp(arg, "--app") == 0) {
            if (i + 1 >= argc) {
                wlog_error("phase=args key=--app detail=\"missing value\"");
                return false;
            }
            opt->app = argv[++i];
            continue;
        }
        if (strncmp(arg, "--app=", 6) == 0) {
            opt->app = arg + 6;
            continue;
        }
        if (strcmp(arg, "--arch") == 0) {
            if (i + 1 >= argc) {
                wlog_error("phase=args key=--arch detail=\"missing value\"");
                return false;
            }
            opt->arch = argv[++i];
            continue;
        }
        if (strncmp(arg, "--arch=", 7) == 0) {
            opt->arch = arg + 7;
            continue;
        }
        if (strcmp(arg, "--dump-binds") == 0) {
            if (i + 1 >= argc) {
                wlog_error("phase=args key=--dump-binds"
                           " detail=\"missing value\"");
                return false;
            }
            opt->dump_binds = argv[++i];
            continue;
        }
        if (strncmp(arg, "--dump-binds=", 13) == 0) {
            opt->dump_binds = arg + 13;
            continue;
        }
        if (strcmp(arg, "--probe") == 0) {
            if (i + 1 >= argc) {
                wlog_error("phase=args key=--probe detail=\"missing value\"");
                return false;
            }
            opt->probe = argv[++i];
            continue;
        }
        if (strncmp(arg, "--probe=", 8) == 0) {
            opt->probe = arg + 8;
            continue;
        }
        if (strcmp(arg, "--init") == 0) {
            if (i + 1 >= argc) {
                wlog_error("phase=args key=--init detail=\"missing value\"");
                return false;
            }
            opt->init = argv[++i];
            opt->init_given = true;
            continue;
        }
        if (strncmp(arg, "--init=", 7) == 0) {
            opt->init = arg + 7;
            opt->init_given = true;
            continue;
        }
        if (strcmp(arg, "--engine-dir") == 0) {
            if (i + 1 >= argc) {
                wlog_error("phase=args key=--engine-dir"
                           " detail=\"missing value\"");
                return false;
            }
            opt->engine_dir = argv[++i];
            opt->engine_dir_given = true;
            continue;
        }
        if (strncmp(arg, "--engine-dir=", 13) == 0) {
            opt->engine_dir = arg + 13;
            opt->engine_dir_given = true;
            continue;
        }
        if (arg[0] != '-' && opt->symbol == NULL) {
            opt->symbol = arg;
            continue;
        }
        wlog_error("phase=args arg=\"%s\" detail=\"unknown option\"", arg);
        return false;
    }

    if (opt->app == NULL || opt->app[0] == '\0') {
        wlog_error("phase=args detail=\"--app is required\"");
        return false;
    }
    if (opt->arch == NULL || opt->arch[0] == '\0') {
        wlog_error("phase=args key=--arch detail=\"empty architecture name\"");
        return false;
    }
    if (opt->init == NULL) {
        opt->init = "none";
    }
    return true;
}

/* ------------------------------------------------------------------ */
/* load（S02）                                                         */
/* ------------------------------------------------------------------ */

static int print_load_json(const wmacho *m, const wimage *image)
{
    size_t i;

    fputs("{\n  \"arch\": ", stdout);
    json_string(stdout, m->arch_name != NULL ? m->arch_name : "unknown");
    printf(",\n  \"base\": \"0x%" PRIx64 "\",\n", m->base);
    fputs("  \"segments\": [\n", stdout);
    for (i = 0; i < m->nsegments; i++) {
        const wsegment *seg = &m->segments[i];
        char prot[4];

        image_prot_string(seg->initprot, prot);
        fputs("    {\"name\": ", stdout);
        json_string(stdout, seg->name);
        printf(", \"vmaddr\": \"0x%" PRIx64 "\", \"vmsize\": %" PRIu64
               ", \"fileoff\": %" PRIu64 ", \"filesize\": %" PRIu64
               ", \"initprot\": \"%s\"}%s\n",
               seg->vmaddr, seg->vmsize, seg->fileoff, seg->filesize,
               prot, (i + 1 < m->nsegments) ? "," : "");
    }
    fputs("  ],\n", stdout);
    printf("  \"mapped\": %s,\n", image->mapped ? "true" : "false");
    printf("  \"maps_verified\": %s\n",
           image->maps_verified ? "true" : "false");
    fputs("}\n", stdout);
    return 0;
}

static int print_load_human(const wmacho *m, const wimage *image)
{
    size_t i;

    printf("arch: %s\n", m->arch_name != NULL ? m->arch_name : "unknown");
    printf("base: 0x%" PRIx64 "\n", m->base);
    printf("slice: offset=%" PRIu64 " size=%" PRIu64 " is_fat=%d\n",
           m->slice_offset, m->slice_size, m->is_fat ? 1 : 0);
    fputs("segments:\n", stdout);
    printf("  %-16s %-18s %12s %12s %12s  %-4s %s\n",
           "name", "vmaddr", "vmsize", "fileoff", "filesize", "prot",
           "mapped");
    for (i = 0; i < m->nsegments; i++) {
        const wsegment *seg = &m->segments[i];
        char prot[4];
        bool pagezero = strcmp(seg->name, WMACHO_PAGEZERO_NAME) == 0;

        image_prot_string(seg->initprot, prot);
        printf("  %-16s 0x%-16" PRIx64 " %12" PRIu64 " %12" PRIu64
               " %12" PRIu64 "  %-4s %s\n",
               seg->name, seg->vmaddr, seg->vmsize, seg->fileoff,
               seg->filesize, prot, pagezero ? "no" : "yes");
    }
    printf("mapped=%s maps_verified=%s\n",
           image->mapped ? "true" : "false",
           image->maps_verified ? "true" : "false");
    fputs("S02 MAPPED OK\n", stdout);
    return 0;
}

static int run_load(const options *opt)
{
    char binary[4096];
    wmacho macho;
    wimage image;
    int rc;

    if (!util_path_resolve_app(opt->app, binary, sizeof(binary))) {
        return WERR_INPUT;
    }
    rc = macho_open(binary, opt->arch, &macho);
    if (rc != WERR_OK) {
        macho_close(&macho);
        return rc;
    }

    image_init(&image);
    rc = image_map(&image, &macho);
    if (rc == WERR_OK) {
        rc = image_verify(&image, &macho);
    }
    if (rc != WERR_OK) {
        (void)image_unmap(&image);
        macho_close(&macho);
        return rc;
    }

    if (!image_unmap(&image)) {
        macho_close(&macho);
        return WERR_MAP;
    }
    if (opt->json) {
        print_load_json(&macho, &image);
    } else {
        print_load_human(&macho, &image);
    }
    if (fflush(stdout) != 0) {
        int saved = errno;

        wlog_error("phase=output fd=stdout errno=%d detail=\"%s\"",
                   saved, strerror(saved));
        macho_close(&macho);
        return WERR_MAP;
    }

    wlog_info("phase=done mapped=1 maps_verified=1 arch=\"%s\"",
              macho.arch_name != NULL ? macho.arch_name : "unknown");
    macho_close(&macho);
    return WERR_OK;
}

/* ------------------------------------------------------------------ */
/* bind（S03）                                                         */
/* ------------------------------------------------------------------ */

static const char *bind_kind_name(int kind)
{
    switch (kind) {
    case 0:
        return "bind";
    case 1:
        return "weak";
    default:
        return "lazy";
    }
}

static void print_bind_json(const wmacho *m, const wresolver *resolver,
                            const wrebase_stats *rebase,
                            const wbind_stats *bind)
{
    fputs("{\n  \"arch\": ", stdout);
    json_string(stdout, m->arch_name != NULL ? m->arch_name : "unknown");
    printf(",\n  \"unique_symbols\": %zu,\n", resolver->count);
    printf("  \"binds\": %" PRIu64 ",\n", bind->binds);
    printf("  \"weak_binds\": %" PRIu64 ",\n", bind->weak_binds);
    printf("  \"lazy_binds\": %" PRIu64 ",\n", bind->lazy_binds);
    printf("  \"rebases\": %" PRIu64 ",\n", rebase->rebases);
    printf("  \"resolved\": %zu,\n", resolver_resolved_count(resolver));
    printf("  \"trapped\": %zu,\n", resolver_trapped_count(resolver));
    printf("  \"all_targets_in_image\": %s,\n",
           (bind->write_outside_image == 0
            && rebase->targets_outside_image == 0
            && rebase->slots_outside_segment == 0) ? "true" : "false");
    printf("  \"write_outside_image\": %" PRIu64 "\n",
           bind->write_outside_image);
    fputs("}\n", stdout);
}

static void print_bind_human(const wmacho *m, const wresolver *resolver,
                             const wrebase_stats *rebase,
                             const wbind_stats *bind)
{
    printf("arch: %s\n", m->arch_name != NULL ? m->arch_name : "unknown");
    printf("unique_symbols: %zu\n", resolver->count);
    printf("binds: %" PRIu64 "\n", bind->binds);
    printf("weak_binds: %" PRIu64 "\n", bind->weak_binds);
    printf("lazy_binds: %" PRIu64 "\n", bind->lazy_binds);
    printf("rebases: %" PRIu64 "\n", rebase->rebases);
    printf("resolved: %zu\n", resolver_resolved_count(resolver));
    printf("trapped: %zu\n", resolver_trapped_count(resolver));
    printf("all_targets_in_image: %s\n",
           (bind->write_outside_image == 0
            && rebase->targets_outside_image == 0
            && rebase->slots_outside_segment == 0) ? "true" : "false");
    printf("write_outside_image: %" PRIu64 "\n",
           bind->write_outside_image);
    fputs("S03 BOUND OK\n", stdout);
}

static int write_bind_dump(const char *path, const wbind_stats *bind)
{
    FILE *fp;
    size_t i;

    fp = fopen(path, "w");
    if (fp == NULL) {
        int saved = errno;

        wlog_error("phase=dump path=\"%s\" errno=%d detail=\"%s\"",
                   path, saved, strerror(saved));
        return WERR_INPUT;
    }
    fputs("[\n", fp);
    for (i = 0; i < bind->count; i++) {
        const wbind_record *record = &bind->records[i];

        fputs("  {\"addr\": \"0x", fp);
        fprintf(fp, "%" PRIx64, record->addr);
        fputs("\", \"symbol\": ", fp);
        json_string(fp, record->symbol);
        fprintf(fp, ", \"lib\": %d, \"kind\": \"%s\", \"target\": ",
                record->lib, bind_kind_name(record->kind));
        if (record->target_kind == 1) {
            fputs("\"trap\"", fp);
        } else if (record->target_kind == 2) {
            fputs("\"0x0\"", fp);
        } else {
            fprintf(fp, "\"0x%" PRIx64 "\"", record->target);
        }
        fprintf(fp, "}%s\n", (i + 1 < bind->count) ? "," : "");
    }
    fputs("]\n", fp);
    if (fclose(fp) != 0) {
        int saved = errno;

        wlog_error("phase=dump path=\"%s\" errno=%d detail=\"%s\"",
                   path, saved, strerror(saved));
        return WERR_INPUT;
    }
    wlog_verbose("phase=dump path=\"%s\" rows=%zu", path, bind->count);
    return WERR_OK;
}

/* ------------------------------------------------------------------ */
/* 共享准备流程（S02 映射 + S03 rebase/bind）                          */
/* ------------------------------------------------------------------ */

typedef struct {
    wmacho macho;
    wimage image;
    wundefined_list undefined;
    wresolver resolver;
    wtrap_table traps;
    wbind_stats bind;
    wrebase_stats rebase;
} prepared_image;

static void prepared_init(prepared_image *prep)
{
    memset(prep, 0, sizeof(*prep));
    prep->macho.fd = -1;
}

/* 无论准备到哪一步失败都可以调用；各模块的释放函数对空表安全。 */
static void prepared_free(prepared_image *prep)
{
    image_bind_stats_free(&prep->bind);
    trap_free(&prep->traps);
    resolver_free(&prep->resolver);
    macho_undefined_free(&prep->undefined);
    (void)image_unmap(&prep->image);
    macho_close(&prep->macho);
}

/*
 * 打开映像 → 按段映射 → 解析导入符号 → 安装陷阱桩 → rebase → 急切绑定。
 * bind 与 call 共用这条流水线，让“能调用的前提”只有一份实现。
 */
static int prepared_open(prepared_image *prep, const options *opt)
{
    char binary[4096];
    size_t i;
    int rc;

    if (!util_path_resolve_app(opt->app, binary, sizeof(binary))) {
        return WERR_INPUT;
    }
    rc = macho_open(binary, opt->arch, &prep->macho);
    if (rc != WERR_OK) {
        return rc;
    }
    if (!prep->macho.dyld_info.present || !prep->macho.symtab.present) {
        wlog_error("phase=bind detail=\"映像缺少 LC_DYLD_INFO 或 LC_SYMTAB\"");
        return WERR_INPUT;
    }

    rc = image_map(&prep->image, &prep->macho);
    if (rc == WERR_OK) {
        rc = image_verify(&prep->image, &prep->macho);
    }
    if (rc != WERR_OK) {
        return rc;
    }

    rc = macho_read_undefined(&prep->macho, &prep->undefined);
    if (rc != WERR_OK) {
        return rc;
    }
    rc = resolver_build(&prep->resolver,
                        (const char *const *)prep->undefined.names,
                        prep->undefined.count);
    if (rc != WERR_OK) {
        return rc;
    }

    rc = trap_init(&prep->traps, resolver_trapped_count(&prep->resolver));
    if (rc != WERR_OK) {
        return rc;
    }
    for (i = 0; i < prep->resolver.count; i++) {
        wresolved_symbol *entry = &prep->resolver.entries[i];
        size_t index;
        uint64_t address;

        if (entry->address != NULL) {
            continue;
        }
        index = prep->traps.count;
        rc = trap_install(&prep->traps, entry->symbol, &address);
        if (rc != WERR_OK) {
            return rc;
        }
        entry->trap_addr = address;
        entry->trap_index = index;
    }
    rc = trap_seal(&prep->traps);
    if (rc != WERR_OK) {
        return rc;
    }
    trap_set_macho(&prep->traps, &prep->macho);

    rc = image_rebase(&prep->image, &prep->macho, &prep->rebase);
    if (rc != WERR_OK) {
        return rc;
    }
    rc = image_bind_all(&prep->image, &prep->macho, &prep->resolver,
                        &prep->traps, &prep->bind);
    if (rc != WERR_OK) {
        return rc;
    }
    if (prep->bind.write_outside_image != 0
        || prep->rebase.targets_outside_image != 0
        || prep->rebase.slots_outside_segment != 0) {
        return WERR_BIND;
    }
    return WERR_OK;
}

static int run_bind(const options *opt)
{
    prepared_image prep;
    int rc;

    prepared_init(&prep);
    rc = prepared_open(&prep, opt);
    if (rc != WERR_OK) {
        goto done;
    }

    if (opt->json) {
        print_bind_json(&prep.macho, &prep.resolver, &prep.rebase, &prep.bind);
    } else {
        print_bind_human(&prep.macho, &prep.resolver, &prep.rebase, &prep.bind);
    }
    if (fflush(stdout) != 0) {
        int saved = errno;

        wlog_error("phase=output fd=stdout errno=%d detail=\"%s\"",
                   saved, strerror(saved));
        rc = WERR_BIND;
        goto done;
    }

    if (opt->dump_binds != NULL) {
        rc = write_bind_dump(opt->dump_binds, &prep.bind);
        if (rc != WERR_OK) {
            goto done;
        }
    }

    if (opt->probe != NULL) {
        const wresolved_symbol *entry =
            resolver_find(&prep.resolver, opt->probe);

        if (entry == NULL) {
            fprintf(stderr, "PROBE symbol=%s status=unknown"
                    " detail=\"符号不在本映像的未定义符号表里\"\n",
                    opt->probe);
            rc = WERR_INPUT;
            goto done;
        }
        if (entry->address != NULL) {
            fprintf(stderr, "PROBE symbol=%s status=resolved target=0x%"
                    PRIxPTR " detail=\"改用 call，真实调用留给 S04\"\n",
                    opt->probe, (uintptr_t)entry->address);
            rc = WERR_INPUT;
            goto done;
        }
        if (entry->trap_addr == 0) {
            fprintf(stderr, "PROBE symbol=%s status=missing"
                    " detail=\"陷阱桩未安装\"\n", opt->probe);
            rc = WERR_BIND;
            goto done;
        }
        fflush(stdout);
        fflush(stderr);
        ((void (*)(void))(uintptr_t)entry->trap_addr)();
        rc = WERR_TRAP; /* 不会到这里：trap_dispatch 以 _exit(7) 结束 */
        goto done;
    }

    rc = WERR_OK;

done:
    prepared_free(&prep);
    return rc;
}

/* ------------------------------------------------------------------ */
/* call（S04）                                                         */
/* ------------------------------------------------------------------ */

/* 对外展示的符号名去掉 Mach-O 的前导下划线。 */
static const char *symbol_display_name(const char *name)
{
    return (name[0] == '_') ? name + 1 : name;
}

static void print_call_success(const options *opt, const wmacho_symbol *symbol,
                               const wcall_result *result)
{
    if (opt->json) {
        fputs("{\"symbol\": ", stdout);
        json_string(stdout, symbol_display_name(symbol->name));
        fputs(", \"result\": ", stdout);
        json_string(stdout, result->text);
        fputs("}\n", stdout);
        return;
    }
    printf("%s\n", result->text);
}

/* 把已读到的前缀渲染成 "30 2e 34" 形式的十六进制预览。 */
static void format_preview(const wcall_result *result, char *out,
                           size_t out_size)
{
    size_t i;
    size_t used = 0;

    if (result->preview_length == 0) {
        snprintf(out, out_size, "none");
        return;
    }
    out[0] = '\0';
    for (i = 0; i < result->preview_length && used + 3 < out_size; i++) {
        int written = snprintf(out + used, out_size - used, "%s%02x",
                               (i == 0) ? "" : " ",
                               (unsigned)result->preview[i]);

        if (written <= 0) {
            break;
        }
        used += (size_t)written;
    }
}

static void print_call_failure(const wmacho_symbol *symbol,
                               const wcall_result *result)
{
    char preview[WCALL_PREVIEW * 3 + 1];

    format_preview(result, preview, sizeof(preview));
    fprintf(stderr, "RESULT symbol=%s ptr=0x%" PRIx64 " length=%zu"
            " detail=\"%s\" preview=%s\n",
            symbol_display_name(symbol->name), result->result, result->length,
            result->invalid != NULL ? result->invalid : "unknown", preview);
    fflush(stderr);
}

static int run_call(const options *opt)
{
    prepared_image prep;
    wmacho_symbol symbol;
    wcall_result result;
    int rc;

    if (strcmp(opt->init, "none") != 0) {
        if (strcmp(opt->init, "all") == 0) {
            wlog_error("phase=init value=all"
                       " detail=\"初始化器执行由 S05 提供，本阶段只接受 none\"");
            fflush(stderr);
            fprintf(stderr, "S05 才会执行 __mod_init_func；当前只支持"
                    " --init none\n");
        } else {
            wlog_error("phase=args key=--init value=\"%s\""
                       " detail=\"--init 只接受 none 或 all\"", opt->init);
        }
        return WERR_USAGE;
    }

    prepared_init(&prep);
    rc = prepared_open(&prep, opt);
    if (rc != WERR_OK) {
        goto done;
    }

    rc = macho_find_export(&prep.macho, opt->symbol, &symbol);
    if (rc != WERR_OK) {
        goto done;
    }

    wlog_verbose("phase=call symbol=%s address=0x%" PRIx64 " segment=%s",
                 symbol.name, symbol.value, symbol.segment);

    rc = wcall_cstring(symbol.value, &result);
    if (rc == WERR_CALL) {
        const wcall_fault *fault = wcall_last_fault();

        fprintf(stderr, "SIGNAL sig=%d addr=0x%" PRIx64 " pc=0x%" PRIx64
                " phase=%s\n", fault->sig, fault->addr, fault->pc,
                fault->during_call ? "call" : "read");
        fflush(stderr);
        goto done;
    }
    if (rc != WERR_OK) {
        print_call_failure(&symbol, &result);
        goto done;
    }

    wlog_verbose("phase=call symbol=%s address=0x%" PRIx64 " result=0x%" PRIx64
                 " length=%zu", symbol.name, symbol.value, result.result,
                 result.length);
    print_call_success(opt, &symbol, &result);
    if (fflush(stdout) != 0) {
        int saved = errno;

        wlog_error("phase=output fd=stdout errno=%d detail=\"%s\"",
                   saved, strerror(saved));
        rc = WERR_RESULT;
        goto done;
    }
    wlog_info("phase=done symbol=%s address=0x%" PRIx64 " length=%zu",
              symbol_display_name(symbol.name), symbol.value, result.length);
    rc = WERR_OK;

done:
    prepared_free(&prep);
    return rc;
}

/* ------------------------------------------------------------------ */
/* init（S05）                                                         */
/* ------------------------------------------------------------------ */

static void print_register_snapshot(const wcall_fault *fault)
{
    fprintf(stderr,
            "REGS rax=0x%016" PRIx64 " rbx=0x%016" PRIx64
            " rcx=0x%016" PRIx64 " rdx=0x%016" PRIx64 "\n"
            "     rsi=0x%016" PRIx64 " rdi=0x%016" PRIx64
            " rbp=0x%016" PRIx64 " rsp=0x%016" PRIx64 "\n"
            "     r8=0x%016" PRIx64 " r9=0x%016" PRIx64
            " r10=0x%016" PRIx64 " r11=0x%016" PRIx64 "\n"
            "     r12=0x%016" PRIx64 " r13=0x%016" PRIx64
            " r14=0x%016" PRIx64 " r15=0x%016" PRIx64 "\n",
            fault->rax, fault->rbx, fault->rcx, fault->rdx, fault->rsi,
            fault->rdi, fault->rbp, fault->rsp, fault->r8, fault->r9,
            fault->r10, fault->r11, fault->r12, fault->r13, fault->r14,
            fault->r15);
}

static int run_init(const options *opt)
{
    prepared_image prep;
    wengine_init_result result;
    char default_engine_path[4096];
    const char *engine_path = opt->engine_dir;
    int rc;

    if (engine_path == NULL || engine_path[0] == '\0') {
        if (!wengine_default_engine_path(default_engine_path,
                                         sizeof(default_engine_path))) {
            wlog_error("phase=init detail=\"cannot determine engine dir;"
                       " use --engine-dir\"");
            return WERR_INPUT;
        }
        engine_path = default_engine_path;
    }

    prepared_init(&prep);
    rc = prepared_open(&prep, opt);
    if (rc != WERR_OK) {
        goto done;
    }

    rc = wengine_initialize(&prep.macho, engine_path, &result);
    if (rc == WERR_CALL) {
        const wcall_fault *fault = wcall_last_fault();

        fprintf(stderr, "SIGNAL sig=%d addr=0x%" PRIx64 " pc=0x%" PRIx64
                " phase=%s\n", fault->sig, fault->addr, fault->pc,
                fault->during_call ? "call" : "read");
        print_register_snapshot(fault);
        fflush(stderr);
        goto done;
    }
    if (rc != WERR_OK) {
        goto done;
    }

    if (opt->json) {
        printf("{\"initialized\": true, \"ret\": %d}\n", result.ret);
    } else {
        fputs("S05 INIT OK\n", stdout);
    }
    if (fflush(stdout) != 0) {
        int saved = errno;

        wlog_error("phase=output fd=stdout errno=%d detail=\"%s\"",
                   saved, strerror(saved));
        rc = WERR_RESULT;
        goto done;
    }
    wlog_info("phase=done initialized=1 address=0x%" PRIx64
              " engine_path=\"%s\"",
              result.address, result.engine_path);
    rc = WERR_OK;

done:
    prepared_free(&prep);
    /*
     * 官方 initialize 会通过 __cxa_atexit 注册析构/清理回调，函数体就在
     * 映像里。prepared_free 已经 munmap 掉映像，正常 return 会让 glibc
     * 在退出时执行这些回调并跳到未映射地址（实测 SIGSEGV）。
     * init 子命令的语义就是“跑完初始化并报告结果”，这里主动 _exit，
     * 跳过进程级 atexit；stdout/stderr 已在上面的路径里显式 flush。
     */
    fflush(NULL);
    _exit(rc);
}

int main(int argc, char **argv)
{
    options opt;
    bool want_help = false;
    wcommand command;

    if (argc < 2) {
        wlog_error("phase=args detail=\"missing subcommand\"");
        print_usage(stderr);
        return WERR_USAGE;
    }
    if (strcmp(argv[1], "--help") == 0 || strcmp(argv[1], "-h") == 0) {
        print_usage(stdout);
        return WERR_OK;
    }
    if (strcmp(argv[1], "load") == 0) {
        command = CMD_LOAD;
    } else if (strcmp(argv[1], "bind") == 0) {
        command = CMD_BIND;
    } else if (strcmp(argv[1], "call") == 0) {
        command = CMD_CALL;
    } else if (strcmp(argv[1], "init") == 0) {
        command = CMD_INIT;
    } else {
        wlog_error("phase=args subcommand=\"%s\" detail=\"unknown subcommand\"",
                   argv[1]);
        print_usage(stderr);
        return WERR_USAGE;
    }
    if (!parse_options(argc, argv, &opt, &want_help)) {
        print_usage(stderr);
        return WERR_USAGE;
    }
    if (want_help) {
        print_usage(stdout);
        return WERR_OK;
    }

    if (command == CMD_CALL) {
        if (opt.symbol == NULL) {
            wlog_error("phase=args detail=\"call 需要一个符号名\"");
            print_usage(stderr);
            return WERR_USAGE;
        }
    } else if (command == CMD_INIT) {
        if (opt.symbol != NULL) {
            wlog_error("phase=args arg=\"%s\""
                       " detail=\"init does not take a positional argument\"",
                       opt.symbol);
            print_usage(stderr);
            return WERR_USAGE;
        }
        if (opt.init_given) {
            wlog_error("phase=args key=--init"
                       " detail=\"init is self-initializing; --init is not"
                       " accepted\"");
            print_usage(stderr);
            return WERR_USAGE;
        }
    } else {
        if (opt.symbol != NULL) {
            wlog_error("phase=args arg=\"%s\""
                       " detail=\"该子命令不接受位置参数\"", opt.symbol);
            print_usage(stderr);
            return WERR_USAGE;
        }
        if (opt.init_given) {
            wlog_error("phase=args key=--init"
                       " detail=\"只有 call 支持 --init\"");
            print_usage(stderr);
            return WERR_USAGE;
        }
        if (opt.engine_dir_given) {
            wlog_error("phase=args key=--engine-dir"
                       " detail=\"只有 init 支持 --engine-dir\"");
            print_usage(stderr);
            return WERR_USAGE;
        }
    }

    wlog_set_verbose(opt.verbose);
    switch (command) {
    case CMD_LOAD:
        return run_load(&opt);
    case CMD_BIND:
        return run_bind(&opt);
    case CMD_CALL:
        return run_call(&opt);
    default:
        return run_init(&opt);
    }
}
