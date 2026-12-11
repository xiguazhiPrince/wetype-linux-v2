#include "common/log.h"
#include "common/timing.h"
#include "common/util.h"
#include "engine/call.h"
#include "engine/init.h"
#include "engine/session.h"
#include "client/client.h"
#include "engine/type.h"
#include "host/host.h"
#include "image/image.h"
#include "install/install.h"
#include "macho/macho.h"
#include "shim/data.h"
#include "shim/resolver.h"
#include "store/store.h"

#include <errno.h>
#include <dlfcn.h>
#include <execinfo.h>
#include <inttypes.h>
#include <limits.h>
#include <signal.h>
#include <ucontext.h>
#include <stdbool.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct {
    const char *app;
    const char *arch;
    const char *dump_binds;
    const char *probe;
    const char *symbol;
    const char *init;
    const char *engine_dir;
    const char *text;
    const char *dict_dir;
    const char *socket_path;
    int select;
    bool json;
    bool verbose;
    bool init_given;
    bool engine_dir_given;
    bool select_given;
    bool keys;
    bool load_all;
    bool no_dicts;
    bool dump_events;
    bool sandbox;
    bool sandbox_given;
    bool sandbox_launched;
    long listen_fd;
    bool listen_fd_given;
    long status_fd;
    bool status_fd_given;
    long pid_fd;
    bool pid_fd_given;
    long restarts;
    bool restarts_given;
    const char *host_netns;
} options;

typedef enum {
    CMD_LOAD = 0,
    CMD_BIND,
    CMD_CALL,
    CMD_INIT,
    CMD_TYPE,
    CMD_RUNTIME_REPORT,
    CMD_DICTS,
    CMD_HOST,
    CMD_HOST_WORKER,
    CMD_HEALTH,
    CMD_SELFTEST
} wcommand;

static void print_usage(FILE *stream)
{
    fputs(
        "wetype - WeType Linux 运行时、fcitx5/IBus 前端与安装工具\n"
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
        "  wetype type --app <WeType.app> --text <pinyin>\n"
        "              [--json] [--select N] [--keys] [--verbose]\n"
        "              [--engine-dir DIR] [--dict-dir DIR]\n"
        "              [--load-all] [--no-dicts] [--dump-events]\n"
        "  wetype runtime-report --app <WeType.app> [--json] [--verbose]\n"
        "              [--engine-dir DIR]\n"
        "  wetype dicts --app <WeType.app> [--json] [--verbose]\n"
        "              [--engine-dir DIR]\n"
        "  wetype host --app <WeType.app> [--socket <path>]\n"
        "              [--sandbox|--no-sandbox] [--json] [--verbose]\n"
        "  wetype health --socket <path> [--json]\n"
        "  wetype config get [--socket <path>] [--json]\n"
        "  wetype config set [--socket <path>] [--json]\n"
        "              --fuzzy-zh-z=0|1 ... --page-size=N\n"
        "              [--phrases=0|1] [--clipboard=0|1]\n"
        "  wetype host-worker --listen-fd N [--status-fd N] [--pid-fd N]\n"
        "              --app <WeType.app> [--restarts N]\n"
        "              [--sandbox-launched] [--host-netns <netns>]\n"
        "              [--verbose]      (由 wetype host 内部调用)\n"
        "  wetype phrase add <trigger> <text>\n"
        "  wetype phrase list [--json]\n"
        "  wetype phrase remove <trigger>\n"
        "  wetype clip add [<text>]\n"
        "  wetype clip list [--json] [--limit N]\n"
        "  wetype clip get <index>\n"
        "  wetype clip clear\n"
        "  wetype install [--app <WeType.app>] [--prefix <dir>] [--copy]\n"
        "              [--no-plugin] [--no-autostart]\n"
        "              [--enable-autostart] [--json]\n"
        "  wetype doctor [--prefix <dir>] [--socket <path>] [--json]\n"
        "  wetype uninstall [--prefix <dir>] [--keep-config] [--json]\n"
        "  wetype version [--app <WeType.app>] [--json]\n"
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

static bool parse_nonnegative_long(const char *text, long *out)
{
    char *end = NULL;
    long value;

    if (text == NULL || text[0] == '\0') {
        return false;
    }
    errno = 0;
    value = strtol(text, &end, 10);
    if (end == text || *end != '\0' || errno == ERANGE || value < 0) {
        return false;
    }
    *out = value;
    return true;
}

static bool parse_options(int argc, char **argv, options *opt,
                          bool *want_help, bool app_required)
{
    int i;

    memset(opt, 0, sizeof(*opt));
    opt->arch = WMACHO_DEFAULT_ARCH;
    opt->sandbox = true;
    opt->listen_fd = -1;
    opt->status_fd = -1;
    opt->pid_fd = -1;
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
        if (strcmp(arg, "--socket") == 0) {
            if (i + 1 >= argc) {
                wlog_error("phase=args key=--socket detail=\"missing"
                           " value\"");
                return false;
            }
            opt->socket_path = argv[++i];
            continue;
        }
        if (strncmp(arg, "--socket=", 9) == 0) {
            opt->socket_path = arg + 9;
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
        if (strcmp(arg, "--text") == 0) {
            if (i + 1 >= argc) {
                wlog_error("phase=args key=--text detail=\"missing value\"");
                return false;
            }
            opt->text = argv[++i];
            continue;
        }
        if (strncmp(arg, "--text=", 7) == 0) {
            opt->text = arg + 7;
            continue;
        }
        if (strcmp(arg, "--select") == 0) {
            char *end = NULL;
            long value;

            if (i + 1 >= argc) {
                wlog_error("phase=args key=--select detail=\"missing value\"");
                return false;
            }
            value = strtol(argv[++i], &end, 10);
            if (end == argv[i] || *end != '\0' || value < 1
                || value > 100000) {
                wlog_error("phase=args key=--select value=\"%s\""
                           " detail=\"需要 1..100000 的整数\"", argv[i]);
                return false;
            }
            opt->select = (int)value;
            opt->select_given = true;
            continue;
        }
        if (strncmp(arg, "--select=", 9) == 0) {
            char *end = NULL;
            long value = strtol(arg + 9, &end, 10);

            if (end == arg + 9 || *end != '\0' || value < 1
                || value > 100000) {
                wlog_error("phase=args key=--select value=\"%s\""
                           " detail=\"需要 1..100000 的整数\"", arg + 9);
                return false;
            }
            opt->select = (int)value;
            opt->select_given = true;
            continue;
        }
        if (strcmp(arg, "--dict-dir") == 0) {
            if (i + 1 >= argc) {
                wlog_error("phase=args key=--dict-dir"
                           " detail=\"missing value\"");
                return false;
            }
            opt->dict_dir = argv[++i];
            continue;
        }
        if (strncmp(arg, "--dict-dir=", 11) == 0) {
            opt->dict_dir = arg + 11;
            continue;
        }
        if (strcmp(arg, "--keys") == 0) {
            opt->keys = true;
            continue;
        }
        if (strcmp(arg, "--load-all") == 0) {
            opt->load_all = true;
            continue;
        }
        if (strcmp(arg, "--no-dicts") == 0) {
            opt->no_dicts = true;
            continue;
        }
        if (strcmp(arg, "--dump-events") == 0) {
            opt->dump_events = true;
            continue;
        }
        if (strcmp(arg, "--sandbox") == 0) {
            opt->sandbox = true;
            opt->sandbox_given = true;
            continue;
        }
        if (strcmp(arg, "--no-sandbox") == 0) {
            opt->sandbox = false;
            opt->sandbox_given = true;
            continue;
        }
        if (strcmp(arg, "--sandbox-launched") == 0) {
            opt->sandbox_launched = true;
            continue;
        }
        if (strcmp(arg, "--listen-fd") == 0) {
            if (i + 1 >= argc || !parse_nonnegative_long(argv[++i],
                                                        &opt->listen_fd)) {
                wlog_error("phase=args key=--listen-fd"
                           " detail=\"需要非负整数\"");
                return false;
            }
            opt->listen_fd_given = true;
            continue;
        }
        if (strncmp(arg, "--listen-fd=", 12) == 0) {
            if (!parse_nonnegative_long(arg + 12, &opt->listen_fd)) {
                wlog_error("phase=args key=--listen-fd"
                           " detail=\"需要非负整数\"");
                return false;
            }
            opt->listen_fd_given = true;
            continue;
        }
        if (strcmp(arg, "--status-fd") == 0) {
            if (i + 1 >= argc || !parse_nonnegative_long(argv[++i],
                                                        &opt->status_fd)) {
                wlog_error("phase=args key=--status-fd"
                           " detail=\"需要非负整数\"");
                return false;
            }
            opt->status_fd_given = true;
            continue;
        }
        if (strcmp(arg, "--pid-fd") == 0) {
            if (i + 1 >= argc || !parse_nonnegative_long(argv[++i],
                                                        &opt->pid_fd)) {
                wlog_error("phase=args key=--pid-fd"
                           " detail=\"需要非负整数\"");
                return false;
            }
            opt->pid_fd_given = true;
            continue;
        }
        if (strcmp(arg, "--restarts") == 0) {
            if (i + 1 >= argc || !parse_nonnegative_long(argv[++i],
                                                        &opt->restarts)) {
                wlog_error("phase=args key=--restarts"
                           " detail=\"需要非负整数\"");
                return false;
            }
            opt->restarts_given = true;
            continue;
        }
        if (strncmp(arg, "--restarts=", 11) == 0) {
            if (!parse_nonnegative_long(arg + 11, &opt->restarts)) {
                wlog_error("phase=args key=--restarts"
                           " detail=\"需要非负整数\"");
                return false;
            }
            opt->restarts_given = true;
            continue;
        }
        if (strcmp(arg, "--host-netns") == 0) {
            if (i + 1 >= argc) {
                wlog_error("phase=args key=--host-netns"
                           " detail=\"missing value\"");
                return false;
            }
            opt->host_netns = argv[++i];
            continue;
        }
        if (strncmp(arg, "--host-netns=", 13) == 0) {
            opt->host_netns = arg + 13;
            continue;
        }
        if (arg[0] != '-' && opt->symbol == NULL) {
            opt->symbol = arg;
            continue;
        }
        wlog_error("phase=args arg=\"%s\" detail=\"unknown option\"", arg);
        return false;
    }

    if (app_required && (opt->app == NULL || opt->app[0] == '\0')) {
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
static int prepared_open_app(prepared_image *prep, const char *app,
                             const char *arch, bool keep_bind_records)
{
    char binary[4096];
    size_t i;
    int rc;
    int64_t t_step = wtiming_now_us();

    if (app == NULL || !util_path_resolve_app(app, binary, sizeof(binary))) {
        return WERR_INPUT;
    }
    rc = macho_open(binary, arch, &prep->macho);
    if (rc != WERR_OK) {
        return rc;
    }
    wtiming_log("worker", "prep_macho_open", t_step);
    t_step = wtiming_now_us();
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
    wtiming_log("worker", "prep_image_map", t_step);
    t_step = wtiming_now_us();

    rc = macho_read_undefined(&prep->macho, &prep->undefined);
    if (rc != WERR_OK) {
        return rc;
    }
    wtiming_log("worker", "prep_undefined", t_step);
    t_step = wtiming_now_us();
    rc = resolver_build(&prep->resolver,
                        (const char *const *)prep->undefined.names,
                        prep->undefined.count);
    if (rc != WERR_OK) {
        return rc;
    }
    wtiming_log("worker", "prep_resolver", t_step);
    t_step = wtiming_now_us();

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
    wtiming_log("worker", "prep_traps", t_step);
    t_step = wtiming_now_us();

    rc = image_rebase(&prep->image, &prep->macho, &prep->rebase);
    if (rc != WERR_OK) {
        return rc;
    }
    wtiming_log("worker", "prep_rebase", t_step);
    t_step = wtiming_now_us();
    rc = image_bind_all(&prep->image, &prep->macho, &prep->resolver,
                        &prep->traps, keep_bind_records, &prep->bind);
    if (rc != WERR_OK) {
        return rc;
    }
    wtiming_log("worker", "prep_bind", t_step);
    if (prep->bind.write_outside_image != 0
        || prep->rebase.targets_outside_image != 0
        || prep->rebase.slots_outside_segment != 0) {
        return WERR_BIND;
    }
    /*
     * S13：绑定完成后 __LINKEDIT 不再被任何人读取（fixup/symtab 都经
     * fd 读取），把文件映射页从 RSS 里丢掉，常驻内存少约 30 MB。
     * 只有文件映射的段才丢，匿名映射会读到 0，函数内部已判断。
     */
    (void)image_advise_dontneed(&prep->image, &prep->macho, "__LINKEDIT");
    return WERR_OK;
}

static int prepared_open(prepared_image *prep, const options *opt)
{
    return prepared_open_app(prep, opt->app, opt->arch,
                             opt->dump_binds != NULL);
}

/*
 * 用与 S04 `call` 相同的映射/绑定/信号保护流程读取 wxime_get_version。
 * install 写 config.json 与 doctor 现场体检都用这一份实现，避免出现
 * “安装时写的版本”和“体检时探测的版本”两套路径。
 */
static int engine_probe_version(const char *app, char *out, size_t out_cap,
                                char *err, size_t err_cap)
{
    prepared_image prep;
    wmacho_symbol symbol;
    wcall_result result;
    int rc;

    if (out == NULL || out_cap == 0) {
        return WERR_INPUT;
    }
    out[0] = '\0';
    if (err != NULL && err_cap > 0) {
        err[0] = '\0';
    }
    prepared_init(&prep);
    rc = prepared_open_app(&prep, app, WMACHO_DEFAULT_ARCH, false);
    if (rc == WERR_OK) {
        rc = macho_find_export(&prep.macho, "wxime_get_version", &symbol);
    }
    if (rc == WERR_OK) {
        rc = wcall_cstring(symbol.value, &result);
    }
    if (rc == WERR_OK) {
        if (result.text[0] == '\0') {
            rc = WERR_RESULT;
            if (err != NULL && err_cap > 0) {
                snprintf(err, err_cap, "wxime_get_version 返回空字符串");
            }
        } else if (snprintf(out, out_cap, "%s", result.text) <= 0) {
            rc = WERR_RESULT;
        }
    } else {
        if (rc == WERR_CALL) {
            const wcall_fault *fault = wcall_last_fault();

            if (err != NULL && err_cap > 0) {
                snprintf(err, err_cap,
                         "调用 wxime_get_version 触发信号 sig=%d addr=0x%"
                         PRIx64, fault->sig, fault->addr);
            }
        } else if (err != NULL && err_cap > 0) {
            snprintf(err, err_cap,
                     "读取 wxime_get_version 失败（rc=%d）", rc);
        }
    }
    prepared_free(&prep);
    return rc;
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
    if (fault->rsp != 0 && wcall_readable_span(fault->rsp, 8) >= 8) {
        uint64_t ret = 0;

        memcpy(&ret, (const void *)(uintptr_t)fault->rsp, sizeof(ret));
        fprintf(stderr, "RET  *(rsp)=0x%016" PRIx64 "\n", ret);
    }
}

/*
 * 诊断用：向进程发 SIGUSR1，打印当前线程的 C 栈。官方代码阻塞在
 * 互斥量/条件变量时，ptrace 可能被系统策略挡住，这个处理器只依赖
 * 宿主 libc 的 backtrace()，不会进入映像代码。
 */
static void debug_stack_handler(int sig, siginfo_t *info, void *context)
{
    void *frames[64];
    int count;
    const ucontext_t *uc = (const ucontext_t *)context;

    (void)sig;
    (void)info;
    count = backtrace(frames, (int)(sizeof(frames) / sizeof(frames[0])));
    backtrace_symbols_fd(frames, count, STDERR_FILENO);
    if (uc != NULL) {
        uint64_t rip = (uint64_t)uc->uc_mcontext.gregs[REG_RIP];
        uint64_t rbp = (uint64_t)uc->uc_mcontext.gregs[REG_RBP];
        int frame;

        fprintf(stderr, "RBPCHAIN rip=0x%" PRIx64 " rbp=0x%" PRIx64 "\n", rip,
                rbp);
        for (frame = 0; frame < 32 && rbp != 0; frame++) {
            uint64_t next = 0;
            uint64_t ret = 0;
            size_t span = wcall_readable_span((uintptr_t)rbp, 16);

            if (span < 16) {
                break;
            }
            memcpy(&next, (const void *)(uintptr_t)rbp, sizeof(next));
            memcpy(&ret, (const void *)(uintptr_t)(rbp + 8), sizeof(ret));
            fprintf(stderr, "RBPCHAIN #%d rbp=0x%" PRIx64 " ret=0x%" PRIx64
                    "\n", frame, rbp, ret);
            if (next <= rbp) {
                break;
            }
            rbp = next;
        }
    }
}

static void install_debug_stack_handler(void)
{
    struct sigaction action;

    memset(&action, 0, sizeof(action));
    action.sa_sigaction = debug_stack_handler;
    action.sa_flags = SA_RESTART | SA_SIGINFO;
    sigemptyset(&action.sa_mask);
    (void)sigaction(SIGUSR1, &action, NULL);
}

/*
 * runtime-report：跑一次 initialize，然后报告“运行时适配”实际用了什么。
 * libcxx 版本不写死：用 dladdr 取实际加载的 libc++.so.1 路径，再做
 * realpath；路径里出现 llvm-16/llvm16 就报 16。
 */
static int run_runtime_report(const options *opt)
{
    prepared_image prep;
    wengine_init_result result;
    char default_engine_path[4096];
    char resolved[PATH_MAX];
    const char *engine_path = opt->engine_dir;
    const char *libcxx_path = "unknown";
    char libcxx_version[16] = "unknown";
    void *thread_struct = NULL;
    Dl_info info;
    void *shim_address = NULL;
    bool stack_guard;
    bool stderr_shim;
    bool rune_locale;
    int appender_rc;
    int rc;

    if (engine_path == NULL || engine_path[0] == '\0') {
        if (!wengine_default_engine_path(default_engine_path,
                                         sizeof(default_engine_path))) {
            wlog_error("phase=runtime-report detail=\"cannot determine"
                       " engine dir; use --engine-dir\"");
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
    if (rc != WERR_OK) {
        goto done;
    }

    appender_rc = wtype_patch_log_appender();
    thread_struct = dlsym(RTLD_DEFAULT, "_ZNSt3__115__thread_structC1Ev");
    if (thread_struct != NULL && dladdr(thread_struct, &info) != 0
        && info.dli_fname != NULL) {
        const char *real = realpath(info.dli_fname, resolved);

        libcxx_path = real != NULL ? resolved : info.dli_fname;
        if (strstr(libcxx_path, "llvm-16") != NULL
            || strstr(libcxx_path, "llvm16") != NULL) {
            snprintf(libcxx_version, sizeof(libcxx_version), "16");
        }
    }
    stack_guard = shim_lookup("____chkstk_darwin", &shim_address, NULL);
    stderr_shim = shim_lookup("___stderrp", &shim_address, NULL);
    rune_locale = shim_lookup("__DefaultRuneLocale", &shim_address, NULL);

    if (opt->json) {
        fputs("{\"libcxx\":{\"version\":", stdout);
        json_string(stdout, libcxx_version);
        fputs(",\"path\":", stdout);
        json_string(stdout, libcxx_path);
        fputs("},\"shims\":{\"stack_guard\":", stdout);
        fputs(stack_guard ? "true" : "false", stdout);
        fputs(",\"stderr\":", stdout);
        fputs(stderr_shim ? "true" : "false", stdout);
        fputs(",\"rune_locale\":", stdout);
        fputs(rune_locale ? "true" : "false", stdout);
        fputs("},\"log_appender\":", stdout);
        json_string(stdout,
                    appender_rc == WERR_OK ? "patched" : "unavailable");
        fputs(",\"tlv\":\"tu-shared\",\"network\":\"denied\"", stdout);
        fputs(",\"ctors\":{\"mode\":", stdout);
        json_string(stdout, wengine_ctors_mode());
        printf(",\"executed\":%zu,\"skipped\":%zu}",
               wengine_ctors_executed(), wengine_ctors_skipped());
        fputs(",\"engine\":{\"initialized\":true}}\n", stdout);
    } else {
        printf("libcxx: %s (%s)\n", libcxx_version, libcxx_path);
        printf("shims: stack_guard=%d stderr=%d rune_locale=%d\n",
               stack_guard ? 1 : 0, stderr_shim ? 1 : 0,
               rune_locale ? 1 : 0);
        printf("log_appender: %s\n",
               appender_rc == WERR_OK ? "patched" : "unavailable");
        printf("tlv: tu-shared\nnetwork: denied\n");
        printf("ctors: mode=%s executed=%zu skipped=%zu\n",
               wengine_ctors_mode(), wengine_ctors_executed(),
               wengine_ctors_skipped());
        printf("engine: initialized=true\n");
    }
    if (fflush(stdout) != 0) {
        int saved = errno;

        wlog_error("phase=runtime-report fd=stdout errno=%d detail=\"%s\"",
                   saved, strerror(saved));
        rc = WERR_RESULT;
        goto done;
    }
    if (strcmp(libcxx_version, "16") != 0) {
        wlog_error("phase=runtime-report libcxx=\"%s\""
                   " detail=\"实际加载的不是 libc++16，检查 LLVM16_PREFIX/"
                   "rpath\"", libcxx_path);
        rc = WERR_RESULT;
        goto done;
    }
    if (appender_rc != WERR_OK) {
        wlog_error("phase=runtime-report step=log_appender rc=%d", appender_rc);
        rc = appender_rc;
        goto done;
    }
    wlog_info("phase=runtime-report libcxx=\"%s\" ctors=%s/%zu/%zu",
              libcxx_path, wengine_ctors_mode(), wengine_ctors_executed(),
              wengine_ctors_skipped());
    rc = WERR_OK;

done:
    /*
     * 不在这里 prepared_free：config_dict 之后引擎的 async worker 线程
     * 仍在跑，munmap 镜像会让它们踩到已解除映射的代码（strace 下稳定
     * 复现 SIGSEGV）。进程马上 _exit，交给内核回收即可。
     */
    fflush(NULL);
    _exit(rc);
}

/* ------------------------------------------------------------------ */
/* dicts：按 index.json 全量装载词典并输出清单（不建会话）             */
/* ------------------------------------------------------------------ */

typedef struct {
    char name[256];
    int32_t type;
    int32_t dict_type;
    int32_t version;
    bool is_cell;
} index_dict;

static char *read_whole_file(const char *path, size_t *out_size)
{
    FILE *file;
    long size;
    char *buffer;
    size_t read_size;

    file = fopen(path, "rb");
    if (file == NULL) {
        return NULL;
    }
    if (fseek(file, 0, SEEK_END) != 0) {
        fclose(file);
        return NULL;
    }
    size = ftell(file);
    if (size <= 0 || fseek(file, 0, SEEK_SET) != 0) {
        fclose(file);
        return NULL;
    }
    buffer = malloc((size_t)size + 1);
    if (buffer == NULL) {
        fclose(file);
        return NULL;
    }
    read_size = fread(buffer, 1, (size_t)size, file);
    fclose(file);
    buffer[read_size] = '\0';
    *out_size = read_size;
    return buffer;
}

static bool index_string_field(const char *begin, const char *end,
                               const char *key, char *out, size_t out_size)
{
    const char *p = begin;
    size_t key_len = strlen(key);

    while (p < end) {
        const char *hit = strstr(p, key);
        const char *quote;
        const char *close;
        size_t len;

        if (hit == NULL || hit + key_len > end) {
            return false;
        }
        quote = strchr(hit + key_len, '"');
        if (quote == NULL || quote >= end) {
            return false;
        }
        close = strchr(quote + 1, '"');
        if (close == NULL || close >= end) {
            return false;
        }
        len = (size_t)(close - quote - 1);
        if (len >= out_size) {
            len = out_size - 1;
        }
        memcpy(out, quote + 1, len);
        out[len] = '\0';
        return true;
    }
    return false;
}

static bool index_int_field(const char *begin, const char *end,
                            const char *key, int32_t *out)
{
    const char *hit = strstr(begin, key);
    const char *colon;
    char *number_end = NULL;
    long value;

    if (hit == NULL || hit + strlen(key) > end) {
        return false;
    }
    colon = strchr(hit + strlen(key), ':');
    if (colon == NULL || colon >= end) {
        return false;
    }
    value = strtol(colon + 1, &number_end, 0);
    if (number_end == colon + 1) {
        return false;
    }
    *out = (int32_t)value;
    return true;
}

static bool index_bool_field(const char *begin, const char *end,
                             const char *key, bool *out)
{
    const char *hit = strstr(begin, key);
    const char *colon;

    if (hit == NULL || hit + strlen(key) > end) {
        return false;
    }
    colon = strchr(hit + strlen(key), ':');
    if (colon == NULL || colon >= end) {
        return false;
    }
    *out = strncmp(colon + 1, " true", 5) == 0
           || strncmp(colon + 1, "true", 4) == 0;
    return true;
}

static size_t parse_index_json(const char *path, index_dict *out, size_t max)
{
    size_t size = 0;
    char *buffer = read_whole_file(path, &size);
    char *p;
    size_t count = 0;

    if (buffer == NULL) {
        return 0;
    }
    p = buffer;
    while (count < max && p != NULL && *p != '\0') {
        char *begin = strchr(p, '{');
        char *end;
        index_dict entry;

        if (begin == NULL) {
            break;
        }
        end = strchr(begin, '}');
        if (end == NULL) {
            break;
        }
        memset(&entry, 0, sizeof(entry));
        entry.version = 0;
        if (index_string_field(begin, end, "\"name\"", entry.name,
                               sizeof(entry.name))
            && index_int_field(begin, end, "\"type\"", &entry.type)
            && index_int_field(begin, end, "\"dict_type\"",
                               &entry.dict_type)
            && index_int_field(begin, end, "\"version\"",
                               &entry.version)
            && index_bool_field(begin, end, "\"is_cell\"", &entry.is_cell)) {
            out[count++] = entry;
        }
        p = end + 1;
    }
    free(buffer);
    return count;
}

/*
 * 已知 type → DictManager kind 的映射。来自 S06b 的 Add 打点实测：
 *   bwcnmac 0x10000→0、bwcnenmac 0x10001→1、bccn 0x10002→2、
 *   bwcjpmac 0x1000a→10、ckvdmac 0x10056→86、editpinyin 0x10059→89。
 * 其余（md/mdltrpc/nlrgpt2/prism/mpd 等）是模型资源，统一报 "model"。
 */
static bool dict_kind_of(const char *name, int32_t type, int32_t *kind)
{
    (void)name;
    switch (type) {
    case 0x10000:
        *kind = 0;
        return true;
    case 0x10001:
        *kind = 1;
        return true;
    case 0x10002:
        *kind = 2;
        return true;
    case 0x1000a:
        *kind = 10;
        return true;
    case 0x10056:
        *kind = 86;
        return true;
    case 0x10059:
        *kind = 89;
        return true;
    default:
        return false;
    }
}

static int run_dicts(const options *opt)
{
    prepared_image prep;
    wengine_init_result init_result;
    wsession_api api;
    wsession_dict_entry entries[64];
    char paths[64][4096];
    index_dict index_entries[64];
    size_t loaded_from[64];
    size_t index_count;
    size_t entry_count = 0;
    char dict_dir[4096];
    char engine_path[4096];
    char user_dict[4096];
    char index_path[4096];
    size_t i;
    int ret = 0;
    int rc;

    prepared_init(&prep);
    rc = prepared_open(&prep, opt);
    if (rc != WERR_OK) {
        goto done;
    }
    if (opt->engine_dir != NULL && opt->engine_dir[0] != '\0') {
        snprintf(engine_path, sizeof(engine_path), "%s", opt->engine_dir);
    } else if (!wtype_default_engine_dir(engine_path, sizeof(engine_path))) {
        wlog_error("phase=dicts detail=\"cannot determine engine dir\"");
        rc = WERR_INPUT;
        goto done;
    }
    if (snprintf(user_dict, sizeof(user_dict), "%s/user_dict",
                 engine_path) <= 0
        || strlen(user_dict) >= sizeof(user_dict) - 1) {
        wlog_error("phase=dicts detail=\"user_dict 路径过长\"");
        rc = WERR_INPUT;
        goto done;
    }
    if (mkdir(user_dict, 0775) != 0 && errno != EEXIST) {
        int saved = errno;

        wlog_error("phase=dicts path=\"%s\" errno=%d detail=\"%s\"",
                   user_dict, saved, strerror(saved));
        rc = WERR_INPUT;
        goto done;
    }
    if (!wtype_locate_dict_dir(opt->app, opt->dict_dir, dict_dir,
                               sizeof(dict_dir))) {
        wlog_error("phase=dicts detail=\"cannot locate imeData.bundle\"");
        rc = WERR_INPUT;
        goto done;
    }
    if (snprintf(index_path, sizeof(index_path), "%s/index.json", dict_dir)
            <= 0
        || strlen(index_path) >= sizeof(index_path) - 1) {
        wlog_error("phase=dicts detail=\"index.json 路径过长\"");
        rc = WERR_INPUT;
        goto done;
    }
    index_count = parse_index_json(index_path, index_entries,
                                   sizeof(index_entries)
                                       / sizeof(index_entries[0]));
    if (index_count == 0) {
        wlog_error("phase=dicts path=\"%s\" detail=\"index.json 解析为空\"",
                   index_path);
        rc = WERR_INPUT;
        goto done;
    }

    rc = wengine_initialize(&prep.macho, engine_path, &init_result);
    if (rc == WERR_CALL) {
        const wcall_fault *fault = wcall_last_fault();

        fprintf(stderr, "SIGNAL sig=%d addr=0x%" PRIx64 " pc=0x%" PRIx64
                "\n", fault->sig, fault->addr, fault->pc);
    }
    if (rc != WERR_OK) {
        goto done;
    }
    rc = wtype_patch_log_appender();
    if (rc != WERR_OK) {
        wlog_error("phase=dicts step=log_appender rc=%d", rc);
        goto done;
    }
    memset(&api, 0, sizeof(api));
    rc = wsession_api_resolve(&prep.macho, &api);
    if (rc != WERR_OK) {
        goto done;
    }

    for (i = 0; i < index_count && entry_count < 64; i++) {
        struct stat st;

        if (index_entries[i].is_cell
            || strcmp(index_entries[i].name, "mdltrpc.bin") == 0) {
            continue;
        }
        snprintf(paths[entry_count], sizeof(paths[0]), "%s/%s", dict_dir,
                 index_entries[i].name);
        if (stat(paths[entry_count], &st) != 0
            || !S_ISREG(st.st_mode)) {
            wlog_warn("phase=dicts dict=\"%s\" detail=\"文件不存在，跳过\"",
                      paths[entry_count]);
            continue;
        }
        entries[entry_count].fd_or_null = 0;
        entries[entry_count].path = paths[entry_count];
        entries[entry_count].id = index_entries[i].type;
        entries[entry_count].version = index_entries[i].version;
        loaded_from[entry_count] = i;
        wlog_info("phase=dicts dict=\"%s\" type=0x%x version=%d",
                  paths[entry_count], (unsigned)index_entries[i].type,
                  index_entries[i].version);
        entry_count++;
    }
    if (entry_count == 0) {
        wlog_error("phase=dicts detail=\"没有可装载的词典\"");
        rc = WERR_INPUT;
        goto done;
    }
    rc = wsession_config_dicts(&prep.macho, &api, entries, entry_count,
                               user_dict, &ret);
    if (rc != WERR_OK) {
        if (rc == WERR_CALL) {
            const wcall_fault *fault = wcall_last_fault();

            fprintf(stderr, "SIGNAL sig=%d addr=0x%" PRIx64 " pc=0x%"
                    PRIx64 " phase=config_dict\n", fault->sig, fault->addr,
                    fault->pc);
        }
        wlog_error("phase=dicts step=config_dict rc=%d", rc);
        goto done;
    }
    wlog_info("phase=dicts count=%zu ret=%d dir=\"%s\"", entry_count, ret,
              dict_dir);

    if (opt->json) {
        printf("{\"count\":%zu,\"loaded\":[", entry_count);
        for (i = 0; i < entry_count; i++) {
            int32_t kind;

            if (i > 0) {
                fputc(',', stdout);
            }
            fputs("{\"name\":", stdout);
            json_string(stdout, index_entries[loaded_from[i]].name);
            printf(",\"type\":\"0x%x\",\"kind\":", (unsigned)entries[i].id);
            if (dict_kind_of(index_entries[loaded_from[i]].name, entries[i].id,
                             &kind)) {
                printf("%d", (int)kind);
            } else {
                json_string(stdout, "model");
            }
            fputc('}', stdout);
        }
        printf("],\"user_dict\":");
        json_string(stdout, user_dict);
        fputs(",\"network\":\"denied\"}\n", stdout);
    } else {
        printf("loaded %zu dicts from %s\n", entry_count, dict_dir);
        for (i = 0; i < entry_count; i++) {
            int32_t kind;

            printf("  %-28s type=0x%x kind=", entries[i].path
                   + strlen(dict_dir) + 1, (unsigned)entries[i].id);
            if (dict_kind_of(index_entries[loaded_from[i]].name, entries[i].id,
                             &kind)) {
                printf("%d\n", (int)kind);
            } else {
                fputs("model\n", stdout);
            }
        }
        printf("user_dict: %s\nnetwork: denied\n", user_dict);
    }
    if (fflush(stdout) != 0) {
        int saved = errno;

        wlog_error("phase=dicts fd=stdout errno=%d detail=\"%s\"", saved,
                   strerror(saved));
        rc = WERR_RESULT;
        goto done;
    }
    rc = WERR_OK;

done:
    /*
     * 不在这里 prepared_free：config_dict 之后引擎的 async worker 线程
     * 仍在跑，munmap 镜像会让它们踩到已解除映射的代码（strace 下稳定
     * 复现 SIGSEGV）。进程马上 _exit，交给内核回收即可。
     */
    fflush(NULL);
    _exit(rc);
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

/* ------------------------------------------------------------------ */
/* type（S06）                                                         */
/* ------------------------------------------------------------------ */

static void print_type_json(const wtype_result *result)
{
    size_t i;

    fputs("{\"input\": ", stdout);
    json_string(stdout, result->input);
    fputs(", \"candidates\": [", stdout);
    for (i = 0; i < result->count; i++) {
        const wtype_candidate *candidate = &result->candidates[i];

        if (i != 0) {
            fputs(", ", stdout);
        }
        printf("{\"index\": %d, \"text\": ", candidate->index);
        json_string(stdout, candidate->text);
        if (candidate->comment[0] != '\0') {
            fputs(", \"comment\": ", stdout);
            json_string(stdout, candidate->comment);
        }
        fputc('}', stdout);
    }
    fputs("], \"committed\": ", stdout);
    if (result->committed) {
        json_string(stdout, result->committed_text);
    } else {
        fputs("null", stdout);
    }
    fputs("}\n", stdout);
}

static void print_type_human(const wtype_result *result)
{
    size_t i;

    printf("input: %s\n", result->input);
    for (i = 0; i < result->count; i++) {
        const wtype_candidate *candidate = &result->candidates[i];

        if (candidate->comment[0] != '\0') {
            printf("  %2d: %s  (%s)\n", candidate->index, candidate->text,
                   candidate->comment);
        } else {
            printf("  %2d: %s\n", candidate->index, candidate->text);
        }
    }
    if (result->committed) {
        printf("committed: %s\n", result->committed_text);
    }
}

static int run_type(const options *opt)
{
    prepared_image prep;
    wsession_api api;
    wtype_options wopt;
    wtype_result result;
    int rc;

    if (opt->text == NULL || opt->text[0] == '\0') {
        wlog_error("phase=args key=--text detail=\"type 需要非空 --text\"");
        return WERR_USAGE;
    }
    memset(&wopt, 0, sizeof(wopt));
    wopt.app = opt->app;
    wopt.engine_dir = opt->engine_dir;
    wopt.dict_dir = opt->dict_dir;
    wopt.text = opt->text;
    wopt.select = opt->select;
    wopt.json = opt->json;
    wopt.keys = opt->keys;
    wopt.load_all = opt->load_all;
    wopt.no_dicts = opt->no_dicts;
    wopt.dump_events = opt->dump_events;

    prepared_init(&prep);
    rc = prepared_open(&prep, opt);
    if (rc != WERR_OK) {
        goto done;
    }
    rc = wsession_api_resolve(&prep.macho, &api);
    if (rc != WERR_OK) {
        goto done;
    }
    rc = wtype_run(&prep.macho, &api, &wopt, &result);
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
        print_type_json(&result);
    } else {
        print_type_human(&result);
    }
    if (fflush(stdout) != 0) {
        int saved = errno;

        wlog_error("phase=output fd=stdout errno=%d detail=\"%s\"", saved,
                   strerror(saved));
        rc = WERR_RESULT;
        goto done;
    }
    wlog_info("phase=done subcommand=type input=\"%s\" candidates=%zu"
              " committed=%d", result.input, result.count,
              result.committed ? 1 : 0);
    rc = WERR_OK;

done:
    /*
     * 不在这里 prepared_free：config_dict 之后引擎的 async worker 线程
     * 仍在跑，munmap 镜像会让它们踩到已解除映射的代码（strace 下稳定
     * 复现 SIGSEGV）。进程马上 _exit，交给内核回收即可。
     */
    fflush(NULL);
    _exit(rc);
}

static int run_selftest(const options *opt)
{
    if (opt->socket_path == NULL) {
        wlog_error("phase=args key=--socket detail=\"selftest 需要"
                   " --socket\"");
        return WERR_USAGE;
    }
    return wclient_selftest(opt->socket_path, opt->json);
}

static int run_host(const options *opt)
{
    int rc;

    if (opt->app == NULL) {
        wlog_error("phase=args key=--app detail=\"host 需要 --app\"");
        return WERR_USAGE;
    }
    /*
     * 监督进程自己不碰引擎映像：只创建监听 socket、fork/exec 引擎
     * 子进程、维护重启策略，并在 degraded 时代为回应协议错误。
     */
    rc = whost_supervise(opt->app, opt->socket_path, opt->sandbox,
                         opt->json, opt->verbose);
    fflush(NULL);
    _exit(rc);
}

static int run_host_worker(const options *opt)
{
    prepared_image prep;
    wsession_api api;
    whost_worker_options worker;
    int64_t t_step = wtiming_now_us();
    int rc;

    if (opt->app == NULL) {
        wlog_error("phase=args key=--app detail=\"host-worker 需要 --app\"");
        return WERR_USAGE;
    }
    if (!opt->listen_fd_given || opt->listen_fd > INT_MAX) {
        wlog_error("phase=args key=--listen-fd"
                   " detail=\"host-worker 需要 --listen-fd\"");
        return WERR_USAGE;
    }
    prepared_init(&prep);
    rc = prepared_open(&prep, opt);
    if (rc != WERR_OK) {
        return rc;
    }
    wtiming_log("worker", "image_prepare", t_step);
    t_step = wtiming_now_us();
    rc = wsession_api_resolve(&prep.macho, &api);
    if (rc != WERR_OK) {
        return rc;
    }
    wtiming_log("worker", "api_resolve", t_step);
    memset(&worker, 0, sizeof(worker));
    worker.listen_fd = (int)opt->listen_fd;
    worker.status_fd =
        opt->status_fd_given ? (int)opt->status_fd : -1;
    worker.pid_fd = opt->pid_fd_given ? (int)opt->pid_fd : -1;
    worker.restarts = opt->restarts;
    worker.sandbox_launched = opt->sandbox_launched;
    worker.host_netns = opt->host_netns;
    worker.json = opt->json;
    worker.verbose = opt->verbose;
    rc = whost_worker_run(opt->app, &prep.macho, &api, &worker);
    if (rc == WERR_CALL) {
        const wcall_fault *fault = wcall_last_fault();

        fprintf(stderr, "SIGNAL sig=%d addr=0x%" PRIx64 " pc=0x%" PRIx64
                " phase=%s\n", fault->sig, fault->addr, fault->pc,
                fault->during_call ? "call" : "read");
        print_register_snapshot(fault);
        fflush(stderr);
    }
    /*
     * 与 type 一样不 munmap：引擎的 async worker 线程还在跑，提前解除
     * 映射会让它们踩到已释放的代码页。worker 退出也会走 _exit，避免
     * atexit 里 loguru/引擎线程的析构把进程卡住。
     */
    fflush(NULL);
    _exit(rc);
}

static int run_health(const options *opt)
{
    char default_path[4096];
    const char *socket_path = opt->socket_path;
    int rc;

    if (socket_path == NULL || socket_path[0] == '\0') {
        whost_default_socket_path(default_path, sizeof(default_path));
        socket_path = default_path;
    }
    rc = wclient_health(socket_path, opt->json);
    if (fflush(stdout) != 0) {
        return WERR_RESULT;
    }
    return rc == 0 ? WERR_OK : WERR_RESULT;
}

/* ------------------------------------------------------------------ */
/* phrase / clip（S09）                                                */
/* ------------------------------------------------------------------ */

typedef struct {
    const char *positional[4];
    int count;
    bool json;
    bool help;
    bool has_limit;
    long limit;
} simple_args;

static bool parse_positive_long(const char *text, long *out)
{
    char *end = NULL;
    long value;

    if (text == NULL || text[0] == '\0') {
        return false;
    }
    value = strtol(text, &end, 10);
    if (end == text || *end != '\0' || value < 1 || value > 1000000) {
        return false;
    }
    *out = value;
    return true;
}

static bool parse_integer(const char *text, long *out)
{
    char *end = NULL;
    long value;

    if (text == NULL || text[0] == '\0') {
        return false;
    }
    errno = 0;
    value = strtol(text, &end, 10);
    if (end == text || *end != '\0' || errno == ERANGE) {
        return false;
    }
    *out = value;
    return true;
}

/*
 * phrase/clip 子命令的参数解析：动作在 argv[2]，这里处理其后的位置参数与
 * --json/--limit/-- 选项。与主命令的 --app 解析器分开，避免要求 --app。
 */
static bool parse_simple_args(int argc, char **argv, simple_args *args)
{
    bool end_of_options = false;
    int i;

    memset(args, 0, sizeof(*args));
    for (i = 3; i < argc; i++) {
        const char *arg = argv[i];

        if (!end_of_options && strcmp(arg, "--") == 0) {
            end_of_options = true;
            continue;
        }
        if (!end_of_options && strcmp(arg, "--json") == 0) {
            args->json = true;
            continue;
        }
        if (!end_of_options
            && (strcmp(arg, "--help") == 0 || strcmp(arg, "-h") == 0)) {
            args->help = true;
            continue;
        }
        if (!end_of_options && strcmp(arg, "--limit") == 0) {
            long value;

            if (i + 1 >= argc || !parse_positive_long(argv[++i], &value)) {
                wlog_error("phase=args key=--limit detail=\"需要一个正整数\"");
                return false;
            }
            args->limit = value;
            args->has_limit = true;
            continue;
        }
        if (!end_of_options && strncmp(arg, "--limit=", 8) == 0) {
            long value;

            if (!parse_positive_long(arg + 8, &value)) {
                wlog_error("phase=args key=--limit value=\"%s\""
                           " detail=\"需要一个正整数\"", arg + 8);
                return false;
            }
            args->limit = value;
            args->has_limit = true;
            continue;
        }
        if (!end_of_options && arg[0] == '-' && arg[1] != '\0') {
            wlog_error("phase=args arg=\"%s\" detail=\"unknown option\"",
                       arg);
            return false;
        }
        if (args->count >= (int)(sizeof(args->positional)
                                 / sizeof(args->positional[0]))) {
            wlog_error("phase=args detail=\"参数过多\"");
            return false;
        }
        args->positional[args->count++] = arg;
    }
    return true;
}

static int flush_stdout(void)
{
    if (fflush(stdout) != 0) {
        int saved = errno;

        wlog_error("phase=output fd=stdout errno=%d detail=\"%s\"", saved,
                   strerror(saved));
        return WERR_RESULT;
    }
    return WERR_OK;
}

static void print_phrase_help_error(void)
{
    fprintf(stderr,
            "phrase: 用法\n"
            "  wetype phrase add <trigger> <text>\n"
            "  wetype phrase list [--json]\n"
            "  wetype phrase remove <trigger>\n");
}

static int run_phrase(int argc, char **argv)
{
    const char *action = argc > 2 ? argv[2] : NULL;
    simple_args args;
    wstore store;
    int rc;

    if (action == NULL) {
        print_phrase_help_error();
        return WERR_USAGE;
    }
    if (strcmp(action, "--help") == 0 || strcmp(action, "-h") == 0) {
        print_usage(stdout);
        return WERR_OK;
    }
    if (!parse_simple_args(argc, argv, &args)) {
        print_phrase_help_error();
        return WERR_USAGE;
    }
    if (args.help) {
        print_usage(stdout);
        return WERR_OK;
    }

    if (strcmp(action, "add") == 0) {
        if (args.count != 2 || args.has_limit) {
            print_phrase_help_error();
            return WERR_USAGE;
        }
        rc = wstore_open(&store);
        if (rc == WERR_OK) {
            rc = wstore_phrase_add(&store, args.positional[0],
                                   args.positional[1]);
            wstore_close(&store);
        }
        if (rc == WERR_INPUT) {
            fprintf(stderr, "phrase: trigger 必须是 1–16 字节可打印 ASCII，"
                    "text 最长 %d 字节\n", WSTORE_PHRASE_TEXT_MAX);
            return WERR_INPUT;
        }
        if (rc != WERR_OK) {
            return rc;
        }
        if (args.json) {
            fputs("{\"ok\":true,\"trigger\":", stdout);
            json_string(stdout, args.positional[0]);
            fputs(",\"text\":", stdout);
            json_string(stdout, args.positional[1]);
            fputs("}\n", stdout);
        } else {
            printf("added %s\n", args.positional[0]);
        }
        return flush_stdout();
    }
    if (strcmp(action, "list") == 0) {
        size_t i;

        if (args.count != 0 || args.has_limit) {
            print_phrase_help_error();
            return WERR_USAGE;
        }
        rc = wstore_open(&store);
        if (rc != WERR_OK) {
            return rc;
        }
        if (args.json) {
            fputs("{\"ok\":true,\"phrases\":[", stdout);
            for (i = 0; i < store.phrase_count; i++) {
                if (i > 0) {
                    fputc(',', stdout);
                }
                fputs("{\"trigger\":", stdout);
                json_string(stdout, store.phrases[i].trigger);
                fputs(",\"text\":", stdout);
                json_string(stdout, store.phrases[i].text);
                printf(",\"updated\":%lld}", store.phrases[i].updated);
            }
            fputs("]}\n", stdout);
        } else {
            for (i = 0; i < store.phrase_count; i++) {
                printf("%s\t%s\n", store.phrases[i].trigger,
                       store.phrases[i].text);
            }
        }
        wstore_close(&store);
        return flush_stdout();
    }
    if (strcmp(action, "remove") == 0) {
        bool removed = false;

        if (args.count != 1 || args.has_limit) {
            print_phrase_help_error();
            return WERR_USAGE;
        }
        rc = wstore_open(&store);
        if (rc == WERR_OK) {
            rc = wstore_phrase_remove(&store, args.positional[0], &removed);
            wstore_close(&store);
        }
        if (rc == WERR_INPUT) {
            fprintf(stderr, "phrase: trigger 必须是 1–16 字节可打印 ASCII\n");
            return WERR_INPUT;
        }
        if (rc != WERR_OK) {
            return rc;
        }
        if (args.json) {
            printf("{\"ok\":true,\"removed\":%s}\n",
                   removed ? "true" : "false");
        } else {
            printf("%s\n", removed ? "removed" : "not found");
        }
        return flush_stdout();
    }

    print_phrase_help_error();
    return WERR_USAGE;
}

static void print_clip_help_error(void)
{
    fprintf(stderr,
            "clip: 用法\n"
            "  wetype clip add [<text>]\n"
            "  wetype clip list [--json] [--limit N]\n"
            "  wetype clip get <index>\n"
            "  wetype clip clear\n");
}

/*
 * 从 stdin 读取剪贴板文本：最多 WSTORE_CLIP_TEXT_MAX 字节（允许一个换行
 * 结尾，CRLF 也剥掉）。超长时读完再报错，避免把上游管道写崩。
 */
static int read_stdin_clip(char **out_text)
{
    const size_t hard_limit = WSTORE_CLIP_TEXT_MAX + 3;
    size_t capacity = 4096;
    size_t length = 0;
    char *buffer = malloc(capacity);

    if (buffer == NULL) {
        return WERR_RESULT;
    }
    for (;;) {
        size_t got;

        if (length == capacity) {
            size_t next = capacity * 2;
            char *grown;

            if (next > hard_limit) {
                next = hard_limit;
            }
            if (next == capacity) {
                char drain[4096];

                while (fread(drain, 1, sizeof(drain), stdin) > 0) {
                }
                free(buffer);
                return WERR_INPUT;
            }
            grown = realloc(buffer, next);
            if (grown == NULL) {
                free(buffer);
                return WERR_RESULT;
            }
            buffer = grown;
            capacity = next;
        }
        got = fread(buffer + length, 1, capacity - length, stdin);
        if (got == 0) {
            break;
        }
        length += got;
    }
    if (ferror(stdin)) {
        free(buffer);
        return WERR_RESULT;
    }
    if (length > 0 && buffer[length - 1] == '\n') {
        length--;
        if (length > 0 && buffer[length - 1] == '\r') {
            length--;
        }
    }
    if (length > WSTORE_CLIP_TEXT_MAX
        || memchr(buffer, '\0', length) != NULL) {
        free(buffer);
        return WERR_INPUT;
    }
    buffer[length] = '\0';
    *out_text = buffer;
    return WERR_OK;
}

static int run_clip(int argc, char **argv)
{
    const char *action = argc > 2 ? argv[2] : NULL;
    simple_args args;
    wstore store;
    int rc;

    if (action == NULL) {
        print_clip_help_error();
        return WERR_USAGE;
    }
    if (strcmp(action, "--help") == 0 || strcmp(action, "-h") == 0) {
        print_usage(stdout);
        return WERR_OK;
    }
    if (!parse_simple_args(argc, argv, &args)) {
        print_clip_help_error();
        return WERR_USAGE;
    }
    if (args.help) {
        print_usage(stdout);
        return WERR_OK;
    }

    if (strcmp(action, "add") == 0) {
        const char *text = NULL;
        char *stdin_text = NULL;
        char hash[WSTORE_HASH_HEX + 1];

        if (args.count > 1 || args.has_limit) {
            print_clip_help_error();
            return WERR_USAGE;
        }
        if (args.count == 1) {
            text = args.positional[0];
            if (strlen(text) > WSTORE_CLIP_TEXT_MAX) {
                fprintf(stderr, "clip: 文本超过 %d 字节，已丢弃\n",
                        WSTORE_CLIP_TEXT_MAX);
                return WERR_INPUT;
            }
        } else {
            rc = read_stdin_clip(&stdin_text);
            if (rc == WERR_INPUT) {
                fprintf(stderr, "clip: 文本超过 %d 字节或含 NUL，已丢弃\n",
                        WSTORE_CLIP_TEXT_MAX);
                return WERR_INPUT;
            }
            if (rc != WERR_OK) {
                return rc;
            }
            text = stdin_text;
        }
        rc = wstore_open(&store);
        if (rc == WERR_OK) {
            rc = wstore_clip_add(&store, text);
            wstore_close(&store);
        }
        if (rc == WERR_INPUT) {
            free(stdin_text);
            fprintf(stderr, "clip: 文本超过 %d 字节，已丢弃\n",
                    WSTORE_CLIP_TEXT_MAX);
            return WERR_INPUT;
        }
        if (rc != WERR_OK) {
            free(stdin_text);
            return rc;
        }
        wstore_hash_hex16(text, hash);
        if (args.json) {
            fputs("{\"ok\":true,\"text\":", stdout);
            json_string(stdout, text);
            fputs(",\"hash\":", stdout);
            json_string(stdout, hash);
            fputs("}\n", stdout);
        } else {
            fputs("added\n", stdout);
        }
        free(stdin_text);
        return flush_stdout();
    }
    if (strcmp(action, "list") == 0) {
        size_t count;
        size_t i;

        if (args.count != 0) {
            print_clip_help_error();
            return WERR_USAGE;
        }
        rc = wstore_open(&store);
        if (rc != WERR_OK) {
            return rc;
        }
        count = store.clip_count;
        if (args.has_limit && (size_t)args.limit < count) {
            count = (size_t)args.limit;
        }
        if (args.json) {
            fputs("{\"ok\":true,\"items\":[", stdout);
            for (i = 0; i < count; i++) {
                if (i > 0) {
                    fputc(',', stdout);
                }
                printf("{\"index\":%zu,\"text\":", i + 1);
                json_string(stdout, store.clips[i].text);
                printf(",\"updated\":%lld}", store.clips[i].updated);
            }
            fputs("]}\n", stdout);
        } else {
            for (i = 0; i < count; i++) {
                printf("%zu\t%s\n", i + 1, store.clips[i].text);
            }
        }
        wstore_close(&store);
        return flush_stdout();
    }
    if (strcmp(action, "get") == 0) {
        long index;

        if (args.count != 1 || args.has_limit) {
            print_clip_help_error();
            return WERR_USAGE;
        }
        if (!parse_integer(args.positional[0], &index)) {
            fprintf(stderr, "clip: index 必须是整数\n");
            return WERR_USAGE;
        }
        rc = wstore_open(&store);
        if (rc != WERR_OK) {
            return rc;
        }
        if (index < 1 || (size_t)index > store.clip_count) {
            size_t total = store.clip_count;

            wstore_close(&store);
            fprintf(stderr, "clip: index %ld 超出范围（共 %zu 条）\n",
                    index, total);
            return WERR_INPUT;
        }
        if (args.json) {
            fputs("{\"ok\":true,\"index\":", stdout);
            printf("%ld,\"text\":", index);
            json_string(stdout, store.clips[index - 1].text);
            fputs("}\n", stdout);
        } else {
            size_t length = strlen(store.clips[index - 1].text);

            if (fwrite(store.clips[index - 1].text, 1, length, stdout)
                    != length
                || fputc('\n', stdout) == EOF) {
                wstore_close(&store);
                return WERR_RESULT;
            }
        }
        wstore_close(&store);
        return flush_stdout();
    }
    if (strcmp(action, "clear") == 0) {
        size_t cleared = 0;

        if (args.count != 0 || args.has_limit) {
            print_clip_help_error();
            return WERR_USAGE;
        }
        rc = wstore_open(&store);
        if (rc == WERR_OK) {
            rc = wstore_clip_clear(&store, &cleared);
            wstore_close(&store);
        }
        if (rc != WERR_OK) {
            return rc;
        }
        if (args.json) {
            printf("{\"ok\":true,\"cleared\":%zu}\n", cleared);
        } else {
            printf("cleared %zu\n", cleared);
        }
        return flush_stdout();
    }

    print_clip_help_error();
    return WERR_USAGE;
}

/* ------------------------------------------------------------------ */
/* config（S11）                                                       */
/* ------------------------------------------------------------------ */

typedef struct {
    bool json;
    bool help;
    const char *socket_path;
    bool fuzzy_given[WHOST_FUZZY_OPTION_COUNT];
    bool fuzzy_value[WHOST_FUZZY_OPTION_COUNT];
    bool page_size_given;
    long page_size;
    bool phrases_given;
    bool phrases;
    bool clipboard_given;
    bool clipboard;
} config_args;

static void print_config_help_error(void)
{
    fprintf(stderr,
            "config: 用法\n"
            "  wetype config get [--socket <path>] [--json]\n"
            "  wetype config set [--socket <path>] [--json]\n"
            "      --fuzzy-zh-z=0|1 --fuzzy-ch-c=0|1 --fuzzy-sh-s=0|1\n"
            "      --fuzzy-n-l=0|1 --fuzzy-an-ang=0|1 --fuzzy-en-eng=0|1\n"
            "      --fuzzy-in-ing=0|1 --fuzzy-hui-fei=0|1\n"
            "      --fuzzy-huang-wang=0|1 --page-size=3..9\n"
            "      [--phrases=0|1] [--clipboard=0|1]\n");
}

static bool parse_config_bool(const char *text, bool *out)
{
    if (text == NULL) {
        return false;
    }
    if (strcmp(text, "1") == 0 || strcmp(text, "true") == 0
        || strcmp(text, "on") == 0) {
        *out = true;
        return true;
    }
    if (strcmp(text, "0") == 0 || strcmp(text, "false") == 0
        || strcmp(text, "off") == 0) {
        *out = false;
        return true;
    }
    return false;
}

/*
 * --fuzzy-<name>[=BOOL]：名字里的 '-' 换成 '_' 后按 host/config.c 的规范名
 * 或别名查表（zh-z → zh_z，n-l → n_l）。省略值等价于 1。
 */
static bool parse_config_fuzzy(const char *key, const char *value,
                               config_args *args)
{
    char name[64];
    size_t length;
    size_t i;
    bool enabled;
    int index;

    if (value == NULL) {
        return false;
    }
    length = strlen(key);
    if (length == 0 || length >= sizeof(name)) {
        return false;
    }
    for (i = 0; i < length; i++) {
        name[i] = key[i] == '-' ? '_' : key[i];
    }
    name[length] = '\0';
    index = whost_fuzzy_option_index(name);
    if (index < 0) {
        wlog_error("phase=args key=--fuzzy-%s detail=\"未知模糊音选项\"", key);
        return false;
    }
    if (!parse_config_bool(value, &enabled)) {
        wlog_error("phase=args key=--fuzzy-%s value=\"%s\""
                   " detail=\"需要 0/1\"", key, value);
        return false;
    }
    args->fuzzy_given[index] = true;
    args->fuzzy_value[index] = enabled;
    return true;
}

static bool parse_config_args(int argc, char **argv, config_args *args)
{
    int i;

    memset(args, 0, sizeof(*args));
    for (i = 3; i < argc; i++) {
        const char *arg = argv[i];

        if (strcmp(arg, "--json") == 0) {
            args->json = true;
            continue;
        }
        if (strcmp(arg, "--help") == 0 || strcmp(arg, "-h") == 0) {
            args->help = true;
            continue;
        }
        if (strcmp(arg, "--socket") == 0) {
            if (i + 1 >= argc) {
                wlog_error("phase=args key=--socket detail=\"missing value\"");
                return false;
            }
            args->socket_path = argv[++i];
            continue;
        }
        if (strncmp(arg, "--socket=", 9) == 0) {
            args->socket_path = arg + 9;
            continue;
        }
        if (strncmp(arg, "--fuzzy-", 8) == 0) {
            const char *key = arg + 8;
            const char *equal = strchr(key, '=');
            const char *value;

            if (equal != NULL) {
                char key_buffer[64];
                size_t length = (size_t)(equal - key);

                if (length == 0 || length >= sizeof(key_buffer)) {
                    return false;
                }
                memcpy(key_buffer, key, length);
                key_buffer[length] = '\0';
                value = equal + 1;
                if (!parse_config_fuzzy(key_buffer, value, args)) {
                    return false;
                }
            } else {
                if (i + 1 >= argc) {
                    wlog_error("phase=args arg=\"%s\""
                               " detail=\"缺少布尔值\"", arg);
                    return false;
                }
                if (!parse_config_fuzzy(key, argv[++i], args)) {
                    return false;
                }
            }
            continue;
        }
        if (strncmp(arg, "--page-size", 11) == 0
            && (arg[11] == '\0' || arg[11] == '=')) {
            const char *value;
            long parsed = 0;

            if (arg[11] == '=') {
                value = arg + 12;
            } else {
                if (i + 1 >= argc) {
                    wlog_error("phase=args key=--page-size"
                               " detail=\"缺少值\"");
                    return false;
                }
                value = argv[++i];
            }
            if (!parse_integer(value, &parsed)
                || !whost_config_page_size_valid(parsed)) {
                wlog_error("phase=args key=--page-size value=\"%s\""
                           " detail=\"需要 %d..%d 的整数\"", value,
                           WHOST_PAGE_SIZE_MIN, WHOST_PAGE_SIZE_MAX);
                return false;
            }
            args->page_size = parsed;
            args->page_size_given = true;
            continue;
        }
        if (strncmp(arg, "--phrases", 9) == 0
            && (arg[9] == '\0' || arg[9] == '=')) {
            bool value = true;

            if (arg[9] == '=') {
                if (!parse_config_bool(arg + 10, &value)) {
                    wlog_error("phase=args key=--phrases value=\"%s\""
                               " detail=\"需要 0/1\"", arg + 10);
                    return false;
                }
            } else if (i + 1 < argc && argv[i + 1][0] != '-') {
                if (!parse_config_bool(argv[i + 1], &value)) {
                    wlog_error("phase=args key=--phrases value=\"%s\""
                               " detail=\"需要 0/1\"", argv[i + 1]);
                    return false;
                }
                i++;
            }
            args->phrases = value;
            args->phrases_given = true;
            continue;
        }
        if (strncmp(arg, "--clipboard", 11) == 0
            && (arg[11] == '\0' || arg[11] == '=')) {
            bool value = true;

            if (arg[11] == '=') {
                if (!parse_config_bool(arg + 12, &value)) {
                    wlog_error("phase=args key=--clipboard value=\"%s\""
                               " detail=\"需要 0/1\"", arg + 12);
                    return false;
                }
            } else if (i + 1 < argc && argv[i + 1][0] != '-') {
                if (!parse_config_bool(argv[i + 1], &value)) {
                    wlog_error("phase=args key=--clipboard value=\"%s\""
                               " detail=\"需要 0/1\"", argv[i + 1]);
                    return false;
                }
                i++;
            }
            args->clipboard = value;
            args->clipboard_given = true;
            continue;
        }
        wlog_error("phase=args arg=\"%s\" detail=\"unknown option\"", arg);
        return false;
    }
    return true;
}

static bool config_args_has_fields(const config_args *args)
{
    int i;

    for (i = 0; i < WHOST_FUZZY_OPTION_COUNT; i++) {
        if (args->fuzzy_given[i]) {
            return true;
        }
    }
    return args->page_size_given || args->phrases_given
           || args->clipboard_given;
}

static bool append_request_text(char *out, size_t cap, size_t *used,
                                const char *fmt, ...)
{
    va_list va;
    int written;

    if (*used >= cap) {
        return false;
    }
    va_start(va, fmt);
    written = vsnprintf(out + *used, cap - *used, fmt, va);
    va_end(va);
    if (written < 0 || (size_t)written >= cap - *used) {
        return false;
    }
    *used += (size_t)written;
    return true;
}

static bool build_config_set_request(const config_args *args, char *out,
                                     size_t cap)
{
    size_t used = 0;
    int i;
    bool first = true;

    if (!append_request_text(out, cap, &used, "{\"op\":\"config_set\"")) {
        return false;
    }
    for (i = 0; i < WHOST_FUZZY_OPTION_COUNT; i++) {
        if (!args->fuzzy_given[i]) {
            continue;
        }
        if (first) {
            if (!append_request_text(out, cap, &used, ",\"fuzzy\":{")) {
                return false;
            }
            first = false;
        } else if (!append_request_text(out, cap, &used, ",")) {
            return false;
        }
        if (!append_request_text(out, cap, &used, "\"%s\":%s",
                                 whost_fuzzy_options[i].name,
                                 args->fuzzy_value[i] ? "true" : "false")) {
            return false;
        }
    }
    if (!first && !append_request_text(out, cap, &used, "}")) {
        return false;
    }
    if (args->page_size_given
        && !append_request_text(out, cap, &used, ",\"page_size\":%ld",
                                args->page_size)) {
        return false;
    }
    if (args->phrases_given
        && !append_request_text(out, cap, &used, ",\"phrases\":%s",
                                args->phrases ? "true" : "false")) {
        return false;
    }
    if (args->clipboard_given
        && !append_request_text(out, cap, &used, ",\"clipboard\":%s",
                                args->clipboard ? "true" : "false")) {
        return false;
    }
    return append_request_text(out, cap, &used, "}");
}

static const char *config_json_field(const char *json, const char *key)
{
    char pattern[64];
    const char *p;

    snprintf(pattern, sizeof(pattern), "\"%s\"", key);
    p = strstr(json, pattern);
    if (p == NULL) {
        return NULL;
    }
    p += strlen(pattern);
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    if (*p != ':') {
        return NULL;
    }
    p++;
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    return p;
}

static bool config_json_bool(const char *json, const char *key, bool *out)
{
    const char *p = config_json_field(json, key);

    if (p == NULL) {
        return false;
    }
    if (strncmp(p, "true", 4) == 0) {
        *out = true;
        return true;
    }
    if (strncmp(p, "false", 5) == 0) {
        *out = false;
        return true;
    }
    return false;
}

static bool config_json_long(const char *json, const char *key, long *out)
{
    const char *p = config_json_field(json, key);
    char *end = NULL;
    long value;

    if (p == NULL) {
        return false;
    }
    value = strtol(p, &end, 10);
    if (end == p) {
        return false;
    }
    *out = value;
    return true;
}

static bool config_json_string(const char *json, const char *key, char *out,
                               size_t cap)
{
    const char *p = config_json_field(json, key);
    size_t used = 0;

    if (p == NULL || *p != '"') {
        return false;
    }
    p++;
    while (*p != '\0' && *p != '"') {
        if (used + 1 < cap) {
            out[used] = *p;
        }
        used++;
        p++;
    }
    if (*p != '"') {
        return false;
    }
    if (cap > 0) {
        out[used < cap ? used : cap - 1] = '\0';
    }
    return true;
}

static void print_config_response(const char *response)
{
    char session_bytes[WHOST_SESSION_HEX_CAP] = "";
    long page_size = 0;
    bool value = false;
    int i;

    fputs("fuzzy", stdout);
    for (i = 0; i < WHOST_FUZZY_OPTION_COUNT; i++) {
        if (config_json_bool(response, whost_fuzzy_options[i].name, &value)) {
            printf(" %s=%s", whost_fuzzy_options[i].name,
                   value ? "on" : "off");
        }
    }
    fputc('\n', stdout);
    if (config_json_long(response, "page_size", &page_size)) {
        printf("page_size %ld\n", page_size);
    }
    if (config_json_bool(response, "phrases", &value)) {
        printf("phrases %s\n", value ? "on" : "off");
    }
    if (config_json_bool(response, "clipboard", &value)) {
        printf("clipboard %s\n", value ? "on" : "off");
    }
    if (config_json_string(response, "session_bytes", session_bytes,
                           sizeof(session_bytes))) {
        printf("session_bytes %s\n", session_bytes);
    }
}

static int run_config(int argc, char **argv)
{
    const char *action = argc > 2 ? argv[2] : NULL;
    config_args args;
    char default_path[4096];
    const char *socket_path;
    char request[2048];
    char response[4096];
    char error[256] = "";
    bool is_get;
    wclient *client;

    if (action == NULL) {
        print_config_help_error();
        return WERR_USAGE;
    }
    if (strcmp(action, "--help") == 0 || strcmp(action, "-h") == 0) {
        print_usage(stdout);
        return WERR_OK;
    }
    if (strcmp(action, "get") != 0 && strcmp(action, "set") != 0) {
        wlog_error("phase=args action=\"%s\" detail=\"config 只支持 get/set\"",
                   action);
        print_config_help_error();
        return WERR_USAGE;
    }
    is_get = strcmp(action, "get") == 0;
    if (!parse_config_args(argc, argv, &args)) {
        print_config_help_error();
        return WERR_USAGE;
    }
    if (args.help) {
        print_usage(stdout);
        return WERR_OK;
    }
    if (is_get && config_args_has_fields(&args)) {
        wlog_error("phase=args detail=\"config get 不接受输入选项\"");
        print_config_help_error();
        return WERR_USAGE;
    }
    if (!is_get && !config_args_has_fields(&args)) {
        wlog_error("phase=args detail=\"config set 至少需要一个选项\"");
        print_config_help_error();
        return WERR_USAGE;
    }
    socket_path = args.socket_path;
    if (socket_path == NULL || socket_path[0] == '\0') {
        whost_default_socket_path(default_path, sizeof(default_path));
        socket_path = default_path;
    }
    if (is_get) {
        snprintf(request, sizeof(request), "{\"op\":\"config_get\"}");
    } else if (!build_config_set_request(&args, request, sizeof(request))) {
        wlog_error("phase=args detail=\"配置请求过长\"");
        return WERR_USAGE;
    }
    client = wclient_new();
    if (client == NULL) {
        return WERR_RESULT;
    }
    if (wclient_connect(client, socket_path, error, sizeof(error)) != 0) {
        fprintf(stderr, "config: 无法连接宿主 %s: %s\n", socket_path, error);
        wclient_free(client);
        return WERR_RESULT;
    }
    if (wclient_request(client, request, response, sizeof(response), error,
                        sizeof(error))
        != 0) {
        fprintf(stderr, "config: %s\n", error);
        wclient_free(client);
        return WERR_RESULT;
    }
    wclient_free(client);
    if (strstr(response, "\"ok\":true") == NULL) {
        fprintf(stderr, "config: %s\n", response);
        return WERR_RESULT;
    }
    if (args.json) {
        printf("%s\n", response);
    } else if (is_get) {
        print_config_response(response);
    } else {
        printf("ok\n");
    }
    return flush_stdout();
}

/* ------------------------------------------------------------------ */
/* install / doctor / uninstall / version（S12）                       */
/* ------------------------------------------------------------------ */

typedef struct {
    const char *app;
    const char *prefix;
    bool copy;
    bool no_plugin;
    bool no_autostart;
    bool enable_autostart;
    bool json;
    bool help;
} install_args;

static void print_install_help_error(void)
{
    fprintf(stderr,
            "install: 用法\n"
            "  wetype install [--app <WeType.app>] [--prefix <dir>] [--copy]\n"
            "      [--no-plugin] [--no-autostart] [--enable-autostart]\n"
            "      [--json]\n"
            "  总是安装 IBus 引擎与组件；--no-plugin 只跳过 fcitx5 插件。\n");
}

/* 处理 "--name value" 与 "--name=value" 两种写法。 */
static bool take_option_value(int argc, char **argv, int *index,
                              const char *arg, const char *name,
                              const char **out)
{
    size_t length = strlen(name);

    if (strcmp(arg, name) == 0) {
        if (*index + 1 >= argc) {
            wlog_error("phase=args key=%s detail=\"missing value\"", name);
            return false;
        }
        *out = argv[++(*index)];
        return true;
    }
    if (strncmp(arg, name, length) == 0 && arg[length] == '=') {
        *out = arg + length + 1;
        return true;
    }
    return false;
}

static bool parse_install_args(int argc, char **argv, install_args *args)
{
    int i;

    memset(args, 0, sizeof(*args));
    for (i = 2; i < argc; i++) {
        const char *arg = argv[i];

        if (strcmp(arg, "--json") == 0) {
            args->json = true;
            continue;
        }
        if (strcmp(arg, "--help") == 0 || strcmp(arg, "-h") == 0) {
            args->help = true;
            continue;
        }
        if (strcmp(arg, "--copy") == 0) {
            args->copy = true;
            continue;
        }
        if (strcmp(arg, "--no-plugin") == 0) {
            args->no_plugin = true;
            continue;
        }
        if (strcmp(arg, "--no-autostart") == 0) {
            args->no_autostart = true;
            continue;
        }
        if (strcmp(arg, "--enable-autostart") == 0) {
            args->enable_autostart = true;
            continue;
        }
        if (take_option_value(argc, argv, &i, arg, "--app", &args->app)) {
            continue;
        }
        if (take_option_value(argc, argv, &i, arg, "--prefix",
                              &args->prefix)) {
            continue;
        }
        wlog_error("phase=args arg=\"%s\" detail=\"unknown option\"", arg);
        return false;
    }
    if (args->no_autostart && args->enable_autostart) {
        wlog_error("phase=args detail=\"--no-autostart 与 --enable-autostart"
                   " 不能同时使用\"");
        return false;
    }
    return true;
}

static int flush_stdout_checked(const char *phase)
{
    if (fflush(stdout) != 0) {
        int saved = errno;

        wlog_error("phase=%s fd=stdout errno=%d detail=\"%s\"", phase, saved,
                   strerror(saved));
        return WERR_RESULT;
    }
    return WERR_OK;
}

static void print_probe_failure_json(const char *error)
{
    fputs("{\"ok\":false,\"error\":", stdout);
    json_string(stdout, error);
    fputs("}\n", stdout);
}

/* install 与 doctor 共用：解析 prefix，并尽量读出已有 config。 */
static int resolve_install_prefix(const char *raw, char *out, size_t cap,
                                  char *err, size_t err_cap)
{
    char discovered[4096];

    if (raw == NULL || raw[0] == '\0') {
        if (!winstall_prefix_discover(discovered, sizeof(discovered))) {
            if (err != NULL && err_cap > 0) {
                snprintf(err, err_cap, "无法确定安装 prefix");
            }
            return WERR_INPUT;
        }
        raw = discovered;
    }
    if (!winstall_prefix_absolute(raw, out, cap)) {
        if (err != NULL && err_cap > 0) {
            snprintf(err, err_cap, "prefix 路径无效: %.300s", raw);
        }
        return WERR_INPUT;
    }
    return WERR_OK;
}

static int run_install(int argc, char **argv)
{
    install_args args;
    char prefix[4096];
    char error[WINSTALL_ERROR_CAP] = "";
    char version[WINSTALL_VERSION_CAP];
    winstall_config installed_config;
    const char *app;
    int rc;
    winstall_options options;

    if (!parse_install_args(argc, argv, &args)) {
        print_install_help_error();
        return WERR_USAGE;
    }
    if (args.help) {
        print_usage(stdout);
        return WERR_OK;
    }
    rc = resolve_install_prefix(args.prefix, prefix, sizeof(prefix), error,
                                sizeof(error));
    if (rc != WERR_OK) {
        if (args.json) {
            print_probe_failure_json(error);
        } else {
            fprintf(stderr, "install: %s\n", error);
        }
        flush_stdout_checked("install");
        return rc;
    }
    app = args.app;
    if (app == NULL || app[0] == '\0') {
        if (winstall_config_read(prefix, &installed_config) == WERR_OK
            && installed_config.app_path[0] != '\0') {
            app = installed_config.app_path;
        }
    }
    if (app == NULL || app[0] == '\0') {
        wlog_error("phase=args key=--app detail=\"install 需要 --app\"");
        print_install_help_error();
        return WERR_USAGE;
    }
    rc = engine_probe_version(app, version, sizeof(version), error,
                              sizeof(error));
    if (rc != WERR_OK) {
        wlog_error("phase=install step=version app=\"%s\" rc=%d"
                   " detail=\"%s\"", app, rc, error);
        if (args.json) {
            print_probe_failure_json(error);
        } else {
            fprintf(stderr, "install: 无法从 App 读取引擎版本: %s\n", error);
        }
        flush_stdout_checked("install");
        return WERR_RESULT;
    }
    memset(&options, 0, sizeof(options));
    options.app = app;
    options.prefix = prefix;
    options.copy = args.copy;
    options.no_plugin = args.no_plugin;
    options.no_autostart = args.no_autostart;
    options.enable_autostart = args.enable_autostart;
    options.json = args.json;
    return winstall_run(&options, version);
}

typedef struct {
    const char *prefix;
    const char *socket_path;
    bool json;
    bool help;
} doctor_args;

static void print_doctor_help_error(void)
{
    fprintf(stderr,
            "doctor: 用法\n"
            "  wetype doctor [--prefix <dir>] [--socket <path>] [--json]\n");
}

static bool parse_doctor_args(int argc, char **argv, doctor_args *args)
{
    int i;

    memset(args, 0, sizeof(*args));
    for (i = 2; i < argc; i++) {
        const char *arg = argv[i];

        if (strcmp(arg, "--json") == 0) {
            args->json = true;
            continue;
        }
        if (strcmp(arg, "--help") == 0 || strcmp(arg, "-h") == 0) {
            args->help = true;
            continue;
        }
        if (take_option_value(argc, argv, &i, arg, "--prefix",
                              &args->prefix)) {
            continue;
        }
        if (take_option_value(argc, argv, &i, arg, "--socket",
                              &args->socket_path)) {
            continue;
        }
        wlog_error("phase=args arg=\"%s\" detail=\"unknown option\"", arg);
        return false;
    }
    return true;
}

static int run_doctor(int argc, char **argv)
{
    doctor_args args;
    char prefix[4096];
    char error[WINSTALL_ERROR_CAP] = "";
    winstall_config config;
    wdoctor_probe probe;
    wdoctor_options options;
    int rc;

    if (!parse_doctor_args(argc, argv, &args)) {
        print_doctor_help_error();
        return WERR_USAGE;
    }
    if (args.help) {
        print_usage(stdout);
        return WERR_OK;
    }
    rc = resolve_install_prefix(args.prefix, prefix, sizeof(prefix), error,
                                sizeof(error));
    if (rc != WERR_OK) {
        if (args.json) {
            print_probe_failure_json(error);
        } else {
            fprintf(stderr, "doctor: %s\n", error);
        }
        flush_stdout_checked("doctor");
        return rc;
    }
    memset(&probe, 0, sizeof(probe));
    memset(&config, 0, sizeof(config));
    rc = winstall_config_read(prefix, &config);
    if (rc == WERR_OK && config.app_path[0] != '\0') {
        probe.probed = true;
        probe.ok = engine_probe_version(config.app_path, probe.version,
                                        sizeof(probe.version), probe.error,
                                        sizeof(probe.error))
                   == WERR_OK;
    }
    memset(&options, 0, sizeof(options));
    options.prefix = prefix;
    options.socket_path = args.socket_path;
    options.json = args.json;
    return wdoctor_run(&options, rc == WERR_OK ? &config : NULL, &probe);
}

typedef struct {
    const char *prefix;
    bool keep_config;
    bool json;
    bool help;
} uninstall_args;

static void print_uninstall_help_error(void)
{
    fprintf(stderr,
            "uninstall: 用法\n"
            "  wetype uninstall [--prefix <dir>] [--keep-config] [--json]\n");
}

static bool parse_uninstall_args(int argc, char **argv,
                                 uninstall_args *args)
{
    int i;

    memset(args, 0, sizeof(*args));
    for (i = 2; i < argc; i++) {
        const char *arg = argv[i];

        if (strcmp(arg, "--json") == 0) {
            args->json = true;
            continue;
        }
        if (strcmp(arg, "--help") == 0 || strcmp(arg, "-h") == 0) {
            args->help = true;
            continue;
        }
        if (strcmp(arg, "--keep-config") == 0) {
            args->keep_config = true;
            continue;
        }
        if (take_option_value(argc, argv, &i, arg, "--prefix",
                              &args->prefix)) {
            continue;
        }
        wlog_error("phase=args arg=\"%s\" detail=\"unknown option\"", arg);
        return false;
    }
    return true;
}

static int run_uninstall(int argc, char **argv)
{
    uninstall_args args;
    wuninstall_options options;

    if (!parse_uninstall_args(argc, argv, &args)) {
        print_uninstall_help_error();
        return WERR_USAGE;
    }
    if (args.help) {
        print_usage(stdout);
        return WERR_OK;
    }
    memset(&options, 0, sizeof(options));
    options.prefix = args.prefix;
    options.keep_config = args.keep_config;
    options.json = args.json;
    return wuninstall_run(&options);
}

typedef struct {
    const char *app;
    bool json;
    bool help;
} version_args;

static bool parse_version_args(int argc, char **argv, version_args *args)
{
    int i;

    memset(args, 0, sizeof(*args));
    for (i = 2; i < argc; i++) {
        const char *arg = argv[i];

        if (strcmp(arg, "--json") == 0) {
            args->json = true;
            continue;
        }
        if (strcmp(arg, "--help") == 0 || strcmp(arg, "-h") == 0) {
            args->help = true;
            continue;
        }
        if (take_option_value(argc, argv, &i, arg, "--app", &args->app)) {
            continue;
        }
        wlog_error("phase=args arg=\"%s\" detail=\"unknown option\"", arg);
        return false;
    }
    return true;
}

static int run_version(int argc, char **argv)
{
    version_args args;
    char prefix[4096];
    char error[WINSTALL_ERROR_CAP] = "";
    char version[WINSTALL_VERSION_CAP];
    winstall_config config;
    const char *app;
    int rc;

    if (!parse_version_args(argc, argv, &args)) {
        fprintf(stderr, "version: 用法\n"
                        "  wetype version [--app <WeType.app>] [--json]\n");
        return WERR_USAGE;
    }
    if (args.help) {
        print_usage(stdout);
        return WERR_OK;
    }
    app = args.app;
    if (app == NULL || app[0] == '\0') {
        rc = resolve_install_prefix(NULL, prefix, sizeof(prefix), error,
                                    sizeof(error));
        if (rc == WERR_OK
            && winstall_config_read(prefix, &config) == WERR_OK
            && config.app_path[0] != '\0') {
            app = config.app_path;
        }
    }
    if (app == NULL || app[0] == '\0') {
        wlog_error("phase=args key=--app detail=\"version 需要 --app，"
                   "或先运行 wetype install\"");
        return WERR_USAGE;
    }
    rc = engine_probe_version(app, version, sizeof(version), error,
                              sizeof(error));
    if (rc != WERR_OK) {
        if (args.json) {
            print_probe_failure_json(error);
        } else {
            fprintf(stderr, "version: %s\n", error);
        }
        flush_stdout_checked("version");
        return WERR_RESULT;
    }
    if (args.json) {
        fputs("{\"ok\":true,\"app_path\":", stdout);
        json_string(stdout, app);
        fputs(",\"version\":", stdout);
        json_string(stdout, version);
        fputs("}\n", stdout);
    } else {
        printf("%s\n", version);
    }
    return flush_stdout_checked("version");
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
    if (strcmp(argv[1], "phrase") == 0) {
        return run_phrase(argc, argv);
    }
    if (strcmp(argv[1], "clip") == 0) {
        return run_clip(argc, argv);
    }
    if (strcmp(argv[1], "config") == 0) {
        return run_config(argc, argv);
    }
    if (strcmp(argv[1], "install") == 0) {
        return run_install(argc, argv);
    }
    if (strcmp(argv[1], "doctor") == 0) {
        return run_doctor(argc, argv);
    }
    if (strcmp(argv[1], "uninstall") == 0) {
        return run_uninstall(argc, argv);
    }
    if (strcmp(argv[1], "version") == 0) {
        return run_version(argc, argv);
    }
    if (strcmp(argv[1], "load") == 0) {
        command = CMD_LOAD;
    } else if (strcmp(argv[1], "bind") == 0) {
        command = CMD_BIND;
    } else if (strcmp(argv[1], "call") == 0) {
        command = CMD_CALL;
    } else if (strcmp(argv[1], "init") == 0) {
        command = CMD_INIT;
    } else if (strcmp(argv[1], "type") == 0) {
        command = CMD_TYPE;
    } else if (strcmp(argv[1], "runtime-report") == 0) {
        command = CMD_RUNTIME_REPORT;
    } else if (strcmp(argv[1], "dicts") == 0) {
        command = CMD_DICTS;
    } else if (strcmp(argv[1], "host") == 0) {
        command = CMD_HOST;
    } else if (strcmp(argv[1], "host-worker") == 0) {
        command = CMD_HOST_WORKER;
    } else if (strcmp(argv[1], "health") == 0) {
        command = CMD_HEALTH;
    } else if (strcmp(argv[1], "selftest") == 0) {
        command = CMD_SELFTEST;
    } else {
        wlog_error("phase=args subcommand=\"%s\" detail=\"unknown subcommand\"",
                   argv[1]);
        print_usage(stderr);
        return WERR_USAGE;
    }
    if (!parse_options(argc, argv, &opt, &want_help,
                       command != CMD_SELFTEST && command != CMD_HEALTH)) {
        print_usage(stderr);
        return WERR_USAGE;
    }
    if (want_help) {
        print_usage(stdout);
        return WERR_OK;
    }
    if (command != CMD_HOST && command != CMD_HOST_WORKER
        && (opt.sandbox_given || opt.sandbox_launched
            || opt.listen_fd_given || opt.status_fd_given
            || opt.pid_fd_given || opt.restarts_given
            || opt.host_netns != NULL)) {
        wlog_error("phase=args detail=\"该子命令不接受沙箱/worker 选项\"");
        print_usage(stderr);
        return WERR_USAGE;
    }

    if (command == CMD_CALL) {
        if (opt.symbol == NULL) {
            wlog_error("phase=args detail=\"call 需要一个符号名\"");
            print_usage(stderr);
            return WERR_USAGE;
        }
    } else if (command == CMD_INIT || command == CMD_RUNTIME_REPORT
               || command == CMD_DICTS) {
        if (opt.symbol != NULL) {
            wlog_error("phase=args arg=\"%s\""
                       " detail=\"该子命令不接受位置参数\"",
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
        if (opt.text != NULL || opt.select_given || opt.keys
            || opt.dict_dir != NULL || opt.load_all || opt.no_dicts
            || opt.dump_events) {
            wlog_error("phase=args detail=\"init 不接受 type 子命令的选项\"");
            print_usage(stderr);
            return WERR_USAGE;
        }
    } else if (command == CMD_TYPE) {
        if (opt.symbol != NULL) {
            wlog_error("phase=args arg=\"%s\""
                       " detail=\"type 不接受位置参数\"", opt.symbol);
            print_usage(stderr);
            return WERR_USAGE;
        }
        if (opt.init_given) {
            wlog_error("phase=args key=--init"
                       " detail=\"只有 call 支持 --init\"");
            print_usage(stderr);
            return WERR_USAGE;
        }
    } else if (command == CMD_HOST) {
        if (opt.symbol != NULL) {
            wlog_error("phase=args arg=\"%s\""
                       " detail=\"host 不接受位置参数\"", opt.symbol);
            print_usage(stderr);
            return WERR_USAGE;
        }
        if (opt.init_given || opt.engine_dir_given || opt.text != NULL
            || opt.select_given || opt.keys || opt.dict_dir != NULL
            || opt.load_all || opt.no_dicts || opt.dump_events) {
            wlog_error("phase=args detail=\"host 不接受该选项组合\"");
            print_usage(stderr);
            return WERR_USAGE;
        }
        if (opt.listen_fd_given || opt.status_fd_given || opt.pid_fd_given
            || opt.restarts_given || opt.sandbox_launched
            || opt.host_netns != NULL) {
            wlog_error("phase=args detail=\"host-worker 的选项只能由"
                       " wetype host 内部使用\"");
            print_usage(stderr);
            return WERR_USAGE;
        }
    } else if (command == CMD_HOST_WORKER) {
        if (opt.symbol != NULL) {
            wlog_error("phase=args arg=\"%s\""
                       " detail=\"host-worker 不接受位置参数\"", opt.symbol);
            print_usage(stderr);
            return WERR_USAGE;
        }
        if (!opt.listen_fd_given) {
            wlog_error("phase=args key=--listen-fd"
                       " detail=\"host-worker 需要 --listen-fd\"");
            print_usage(stderr);
            return WERR_USAGE;
        }
        if (opt.sandbox_given) {
            wlog_error("phase=args detail=\"host-worker 用 --sandbox-launched"
                       " 表示沙箱状态\"");
            print_usage(stderr);
            return WERR_USAGE;
        }
        if (opt.init_given || opt.engine_dir_given || opt.text != NULL
            || opt.select_given || opt.keys || opt.dict_dir != NULL
            || opt.load_all || opt.no_dicts || opt.dump_events) {
            wlog_error("phase=args detail=\"host-worker 不接受该选项组合\"");
            print_usage(stderr);
            return WERR_USAGE;
        }
    } else if (command == CMD_HEALTH) {
        if (opt.symbol != NULL || opt.init_given || opt.engine_dir_given
            || opt.text != NULL || opt.select_given || opt.keys
            || opt.dict_dir != NULL || opt.load_all || opt.no_dicts
            || opt.dump_events) {
            wlog_error("phase=args detail=\"health 只接受 --socket/--json\"");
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
        if (opt.text != NULL || opt.select_given || opt.keys
            || opt.dict_dir != NULL || opt.load_all || opt.no_dicts
            || opt.dump_events) {
            wlog_error("phase=args detail=\"该子命令不接受 type 的选项\"");
            print_usage(stderr);
            return WERR_USAGE;
        }
    }

    wlog_set_verbose(opt.verbose);
    install_debug_stack_handler();
    switch (command) {
    case CMD_LOAD:
        return run_load(&opt);
    case CMD_BIND:
        return run_bind(&opt);
    case CMD_CALL:
        return run_call(&opt);
    case CMD_TYPE:
        return run_type(&opt);
    case CMD_RUNTIME_REPORT:
        return run_runtime_report(&opt);
    case CMD_DICTS:
        return run_dicts(&opt);
    case CMD_HOST:
        return run_host(&opt);
    case CMD_HOST_WORKER:
        return run_host_worker(&opt);
    case CMD_HEALTH:
        return run_health(&opt);
    case CMD_SELFTEST:
        return run_selftest(&opt);
    default:
        return run_init(&opt);
    }
}
