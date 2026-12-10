#include "common/log.h"
#include "common/util.h"
#include "image/image.h"
#include "macho/macho.h"
#include "shim/resolver.h"

#include <errno.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    const char *app;
    const char *arch;
    const char *dump_binds;
    const char *probe;
    bool json;
    bool verbose;
} options;

static void print_usage(FILE *stream)
{
    fputs(
        "wetype - WeType Mach-O image loader (S03)\n"
        "\n"
        "usage:\n"
        "  wetype load --app <WeType.app | Mach-O> [--arch x86_64|arm64]\n"
        "              [--json] [--verbose]\n"
        "  wetype bind --app <WeType.app | Mach-O> [--arch x86_64|arm64]\n"
        "              [--json] [--verbose] [--dump-binds FILE] [--probe SYM]\n"
        "  wetype --help\n"
        "\n"
        "exit codes:\n"
        "  0 success, 2 usage error, 3 invalid input,\n"
        "  4 unsupported architecture, 5 mapping failure,\n"
        "  6 binding failure, 7 trap triggered\n",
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

static int run_bind(const options *opt)
{
    char binary[4096];
    wmacho macho;
    wimage image;
    wundefined_list undefined;
    wresolver resolver;
    wtrap_table traps;
    wbind_stats bind_stats;
    wrebase_stats rebase_stats;
    size_t i;
    int rc;

    memset(&macho, 0, sizeof(macho));
    macho.fd = -1;
    memset(&undefined, 0, sizeof(undefined));
    memset(&traps, 0, sizeof(traps));
    memset(&bind_stats, 0, sizeof(bind_stats));
    memset(&rebase_stats, 0, sizeof(rebase_stats));
    resolver_init(&resolver);
    image_init(&image);

    if (!util_path_resolve_app(opt->app, binary, sizeof(binary))) {
        return WERR_INPUT;
    }
    rc = macho_open(binary, opt->arch, &macho);
    if (rc != WERR_OK) {
        macho_close(&macho);
        return rc;
    }
    if (!macho.dyld_info.present || !macho.symtab.present) {
        wlog_error("phase=bind detail=\"映像缺少 LC_DYLD_INFO 或 LC_SYMTAB\"");
        macho_close(&macho);
        return WERR_INPUT;
    }

    rc = image_map(&image, &macho);
    if (rc == WERR_OK) {
        rc = image_verify(&image, &macho);
    }
    if (rc != WERR_OK) {
        goto done;
    }

    rc = macho_read_undefined(&macho, &undefined);
    if (rc != WERR_OK) {
        goto done;
    }
    rc = resolver_build(&resolver, (const char *const *)undefined.names,
                        undefined.count);
    if (rc != WERR_OK) {
        goto done;
    }

    rc = trap_init(&traps, resolver_trapped_count(&resolver));
    if (rc != WERR_OK) {
        goto done;
    }
    for (i = 0; i < resolver.count; i++) {
        wresolved_symbol *entry = &resolver.entries[i];
        size_t index;
        uint64_t address;

        if (entry->address != NULL) {
            continue;
        }
        index = traps.count;
        rc = trap_install(&traps, entry->symbol, &address);
        if (rc != WERR_OK) {
            goto done;
        }
        entry->trap_addr = address;
        entry->trap_index = index;
    }
    rc = trap_seal(&traps);
    if (rc != WERR_OK) {
        goto done;
    }
    trap_set_macho(&traps, &macho);

    rc = image_rebase(&image, &macho, &rebase_stats);
    if (rc != WERR_OK) {
        goto done;
    }
    rc = image_bind_all(&image, &macho, &resolver, &traps, &bind_stats);
    if (rc != WERR_OK) {
        goto done;
    }
    if (bind_stats.write_outside_image != 0
        || rebase_stats.targets_outside_image != 0
        || rebase_stats.slots_outside_segment != 0) {
        rc = WERR_BIND;
        goto done;
    }

    if (opt->json) {
        print_bind_json(&macho, &resolver, &rebase_stats, &bind_stats);
    } else {
        print_bind_human(&macho, &resolver, &rebase_stats, &bind_stats);
    }
    if (fflush(stdout) != 0) {
        int saved = errno;

        wlog_error("phase=output fd=stdout errno=%d detail=\"%s\"",
                   saved, strerror(saved));
        rc = WERR_BIND;
        goto done;
    }

    if (opt->dump_binds != NULL) {
        rc = write_bind_dump(opt->dump_binds, &bind_stats);
        if (rc != WERR_OK) {
            goto done;
        }
    }

    if (opt->probe != NULL) {
        const wresolved_symbol *entry = resolver_find(&resolver, opt->probe);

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
    image_bind_stats_free(&bind_stats);
    trap_free(&traps);
    resolver_free(&resolver);
    macho_undefined_free(&undefined);
    (void)image_unmap(&image);
    macho_close(&macho);
    return rc;
}

int main(int argc, char **argv)
{
    options opt;
    bool want_help = false;
    bool bind_command;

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
        bind_command = false;
    } else if (strcmp(argv[1], "bind") == 0) {
        bind_command = true;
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

    wlog_set_verbose(opt.verbose);
    return bind_command ? run_bind(&opt) : run_load(&opt);
}
