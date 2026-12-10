#include "common/log.h"
#include "common/util.h"
#include "image/image.h"
#include "macho/macho.h"

#include <errno.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

typedef struct {
    const char *app;
    const char *arch;
    bool json;
    bool verbose;
} options;

static void print_usage(FILE *stream)
{
    fputs(
        "wetype - WeType Mach-O image loader (S02)\n"
        "\n"
        "usage:\n"
        "  wetype load --app <WeType.app | Mach-O> [--arch x86_64|arm64]\n"
        "              [--json] [--verbose]\n"
        "  wetype --help\n"
        "\n"
        "exit codes:\n"
        "  0 success, 2 usage error, 3 invalid input,\n"
        "  4 unsupported architecture, 5 mapping failure\n",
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

static int print_json(const wmacho *m, const wimage *image)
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

static int print_human(const wmacho *m, const wimage *image)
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

static bool parse_options(int argc, char **argv, options *opt, bool *want_help)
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

int main(int argc, char **argv)
{
    options opt;
    char binary[4096];
    wmacho macho;
    wimage image;
    int rc;

    if (argc < 2) {
        wlog_error("phase=args detail=\"missing subcommand\"");
        print_usage(stderr);
        return WERR_USAGE;
    }
    if (strcmp(argv[1], "--help") == 0 || strcmp(argv[1], "-h") == 0) {
        print_usage(stdout);
        return WERR_OK;
    }
    if (strcmp(argv[1], "load") != 0) {
        wlog_error("phase=args subcommand=\"%s\" detail=\"unknown subcommand\"",
                   argv[1]);
        print_usage(stderr);
        return WERR_USAGE;
    }
    {
        bool want_help = false;

        if (!parse_options(argc, argv, &opt, &want_help)) {
            print_usage(stderr);
            return WERR_USAGE;
        }
        if (want_help) {
            print_usage(stdout);
            return WERR_OK;
        }
    }

    wlog_set_verbose(opt.verbose);

    if (!util_path_resolve_app(opt.app, binary, sizeof(binary))) {
        return WERR_INPUT;
    }
    rc = macho_open(binary, opt.arch, &macho);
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
    if (opt.json) {
        print_json(&macho, &image);
    } else {
        print_human(&macho, &image);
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
