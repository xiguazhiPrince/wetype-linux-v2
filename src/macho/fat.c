#include "macho/macho.h"

#include "common/log.h"
#include "common/util.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef enum {
    FAT_KIND_NONE = 0,
    FAT_KIND_32_BE,
    FAT_KIND_32_LE,
    FAT_KIND_64_BE,
    FAT_KIND_64_LE
} fat_kind;

static bool is_thin64_le(const uint8_t *head)
{
    return head[0] == 0xcf && head[1] == 0xfa
        && head[2] == 0xed && head[3] == 0xfe;
}

static bool is_thin32_le(const uint8_t *head)
{
    return head[0] == 0xce && head[1] == 0xfa
        && head[2] == 0xed && head[3] == 0xfe;
}

static bool is_thin_big_endian(const uint8_t *head)
{
    return head[0] == 0xfe && head[1] == 0xed && head[2] == 0xfa
        && (head[3] == 0xce || head[3] == 0xcf);
}

static fat_kind detect_fat_kind(const uint8_t *head)
{
    if (head[0] == 0xca && head[1] == 0xfe
        && head[2] == 0xba && head[3] == 0xbe) {
        return FAT_KIND_32_BE;
    }
    if (head[0] == 0xbe && head[1] == 0xba
        && head[2] == 0xfe && head[3] == 0xca) {
        return FAT_KIND_32_LE;
    }
    if (head[0] == 0xca && head[1] == 0xfe
        && head[2] == 0xba && head[3] == 0xbf) {
        return FAT_KIND_64_BE;
    }
    if (head[0] == 0xbf && head[1] == 0xba
        && head[2] == 0xfe && head[3] == 0xca) {
        return FAT_KIND_64_LE;
    }
    return FAT_KIND_NONE;
}

static bool fat_kind_is_64(fat_kind kind)
{
    return kind == FAT_KIND_64_BE || kind == FAT_KIND_64_LE;
}

static bool fat_kind_is_big_endian(fat_kind kind)
{
    return kind == FAT_KIND_32_BE || kind == FAT_KIND_64_BE;
}

static const char *fat_kind_name(fat_kind kind)
{
    switch (kind) {
    case FAT_KIND_32_BE:
        return "fat32-be";
    case FAT_KIND_32_LE:
        return "fat32-le";
    case FAT_KIND_64_BE:
        return "fat64-be";
    case FAT_KIND_64_LE:
        return "fat64-le";
    default:
        return "none";
    }
}

void macho_close(wmacho *out)
{
    if (out != NULL && out->fd >= 0) {
        close(out->fd);
        out->fd = -1;
    }
}

static void log_summary(const wmacho *m)
{
    wlog_info("phase=slice arch=\"%s\" is_fat=%d slice_offset=%" PRIu64
              " slice_size=%" PRIu64 " base=0x%" PRIx64 " segments=%zu",
              m->arch_name != NULL ? m->arch_name : "unknown",
              m->is_fat ? 1 : 0, m->slice_offset, m->slice_size,
              m->base, m->nsegments);
}

static int open_input(const char *path, wmacho *out)
{
    struct stat st;
    uint8_t head[8];
    int fd;
    size_t path_len;

    path_len = strlen(path);
    if (path_len >= sizeof(out->path)) {
        wlog_error("phase=open path=\"%s\" detail=\"path too long\"", path);
        return WERR_INPUT;
    }
    memcpy(out->path, path, path_len + 1);

    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        int saved = errno;

        wlog_error("phase=open path=\"%s\" errno=%d detail=\"%s\"",
                   path, saved, strerror(saved));
        return WERR_INPUT;
    }
    out->fd = fd;

    if (fstat(fd, &st) != 0) {
        int saved = errno;

        wlog_error("phase=fstat path=\"%s\" errno=%d detail=\"%s\"",
                   path, saved, strerror(saved));
        macho_close(out);
        return WERR_INPUT;
    }
    if (!S_ISREG(st.st_mode)) {
        wlog_error("phase=open path=\"%s\" detail=\"not a regular file\"",
                   path);
        macho_close(out);
        return WERR_INPUT;
    }
    if (st.st_size < 0) {
        wlog_error("phase=fstat path=\"%s\" detail=\"negative file size\"",
                   path);
        macho_close(out);
        return WERR_INPUT;
    }
    out->file_size = (uint64_t)st.st_size;
    if (out->file_size < sizeof(head)) {
        wlog_error("phase=open path=\"%s\" size=%" PRIu64
                   " detail=\"file too small for Mach-O/fat header\"",
                   path, out->file_size);
        macho_close(out);
        return WERR_INPUT;
    }
    if (util_pread_full(fd, head, sizeof(head), 0) != 0) {
        int saved = errno;

        wlog_error("phase=read path=\"%s\" errno=%d detail=\"%s\"",
                   path, saved, strerror(saved));
        macho_close(out);
        return WERR_INPUT;
    }

    if (is_thin64_le(head)) {
        int rc;

        out->is_fat = false;
        out->nfat_arch = 0;
        out->slice_offset = 0;
        out->slice_size = out->file_size;
        rc = macho_parse_thin_slice(out, 0, out->file_size);
        if (rc != WERR_OK) {
            macho_close(out);
            return rc;
        }
        return WERR_OK;
    }

    if (is_thin32_le(head)) {
        wlog_error("phase=parse path=\"%s\" detail=\"32-bit Mach-O is not supported\"",
                   path);
        macho_close(out);
        return WERR_INPUT;
    }
    if (is_thin_big_endian(head)) {
        wlog_error("phase=parse path=\"%s\" detail=\"big-endian Mach-O is not supported\"",
                   path);
        macho_close(out);
        return WERR_INPUT;
    }

    if (detect_fat_kind(head) != FAT_KIND_NONE) {
        fat_kind kind = detect_fat_kind(head);
        bool is_64 = fat_kind_is_64(kind);
        bool big_endian = fat_kind_is_big_endian(kind);
        uint64_t entry_size = is_64 ? 32u : 20u;
        uint32_t nfat;
        uint64_t table_size;
        uint8_t *table = NULL;
        uint64_t selected_offset = 0;
        uint64_t selected_size = 0;
        uint32_t selected_cpu = 0;
        bool found = false;
        int result = WERR_OK;
        uint32_t index;

        nfat = big_endian ? util_u32be(head + 4) : util_u32le(head + 4);
        if (nfat == 0 || nfat > 64) {
            wlog_error("phase=fat path=\"%s\" kind=%s nfat=%" PRIu32
                       " detail=\"invalid architecture count\"",
                       path, fat_kind_name(kind), nfat);
            macho_close(out);
            return WERR_INPUT;
        }
        if (!util_u64_mul(nfat, entry_size, &table_size)
            || !util_u64_add(table_size, 8, &table_size)) {
            wlog_error("phase=fat path=\"%s\" detail=\"architecture table overflow\"",
                       path);
            macho_close(out);
            return WERR_INPUT;
        }
        if (table_size > out->file_size) {
            wlog_error("phase=fat path=\"%s\" nfat=%" PRIu32
                       " table_size=%" PRIu64 " file_size=%" PRIu64
                       " detail=\"truncated architecture table\"",
                       path, nfat, table_size, out->file_size);
            macho_close(out);
            return WERR_INPUT;
        }
        table = util_read_alloc(fd, 0, table_size);
        if (table == NULL) {
            int saved = errno;

            wlog_error("phase=fat path=\"%s\" errno=%d detail=\"%s\"",
                       path, saved, strerror(saved));
            macho_close(out);
            return WERR_INPUT;
        }

        for (index = 0; index < nfat; index++) {
            uint64_t pos = 8 + (uint64_t)index * entry_size;
            uint32_t cputype;
            uint32_t cpusubtype;
            uint64_t offset;
            uint64_t size;
            uint32_t align;

            cputype = big_endian ? util_u32be(table + pos)
                                 : util_u32le(table + pos);
            cpusubtype = big_endian ? util_u32be(table + pos + 4)
                                    : util_u32le(table + pos + 4);
            if (is_64) {
                offset = big_endian ? util_u64be(table + pos + 8)
                                    : util_u64le(table + pos + 8);
                size = big_endian ? util_u64be(table + pos + 16)
                                  : util_u64le(table + pos + 16);
                align = big_endian ? util_u32be(table + pos + 24)
                                   : util_u32le(table + pos + 24);
            } else {
                offset = big_endian
                    ? (uint64_t)util_u32be(table + pos + 8)
                    : (uint64_t)util_u32le(table + pos + 8);
                size = big_endian
                    ? (uint64_t)util_u32be(table + pos + 12)
                    : (uint64_t)util_u32le(table + pos + 12);
                align = big_endian ? util_u32be(table + pos + 16)
                                   : util_u32le(table + pos + 16);
            }

            wlog_verbose("phase=fat index=%" PRIu32 " cputype=0x%08" PRIx32
                         " cpusubtype=0x%08" PRIx32 " offset=%" PRIu64
                         " size=%" PRIu64 " align=%" PRIu32,
                         index, cputype, cpusubtype, offset, size, align);

            if (size < 32 || offset > out->file_size
                || size > out->file_size - offset) {
                wlog_error("phase=fat index=%" PRIu32 " offset=%" PRIu64
                           " size=%" PRIu64 " file_size=%" PRIu64
                           " detail=\"slice range outside file\"",
                           index, offset, size, out->file_size);
                result = WERR_INPUT;
                goto fat_done;
            }

            if (!found && cputype == out->cputype) {
                found = true;
                selected_offset = offset;
                selected_size = size;
                selected_cpu = cputype;
            }
        }

        if (!found) {
            wlog_error("phase=arch requested=\"%s\" cputype=0x%08" PRIx32
                       " detail=\"fat binary has no matching slice\"",
                       out->arch_name != NULL ? out->arch_name : "?",
                       out->cputype);
            result = WERR_ARCH;
            goto fat_done;
        }

        out->is_fat = true;
        out->nfat_arch = nfat;
        result = macho_parse_thin_slice(out, selected_offset, selected_size);
        if (result != WERR_OK) {
            goto fat_done;
        }
        if (out->cputype != selected_cpu) {
            wlog_error("phase=fat index_offset=%" PRIu64
                       " detail=\"thin header cpu type does not match fat table\"",
                       selected_offset);
            result = WERR_INPUT;
            goto fat_done;
        }

fat_done:
        free(table);
        if (result != WERR_OK) {
            macho_close(out);
            return result;
        }
        return WERR_OK;
    }

    wlog_error("phase=parse path=\"%s\" detail=\"not a Mach-O or fat Mach-O file\"",
               path);
    macho_close(out);
    return WERR_INPUT;
}

int macho_open(const char *path, const char *arch, wmacho *out)
{
    uint32_t wanted = 0;
    const char *requested = arch;
    int rc;

    if (out == NULL) {
        return WERR_INPUT;
    }
    memset(out, 0, sizeof(*out));
    out->fd = -1;

    if (requested == NULL || requested[0] == '\0') {
        requested = WMACHO_DEFAULT_ARCH;
    }
    if (!macho_arch_cputype(requested, &wanted)) {
        wlog_error("phase=arch requested=\"%s\" detail=\"unsupported architecture\"",
                   requested);
        return WERR_ARCH;
    }
    out->cputype = wanted;
    out->arch_name = macho_cpu_name(wanted);

    rc = open_input(path, out);
    if (rc != WERR_OK) {
        return rc;
    }

    /*
     * open_input() 对 thin 文件直接解析；这里统一复核请求的架构。
     * fat 文件的切片已在表中匹配过，thin 头里的 cputype 也已校验。
     */
    if (out->cputype != wanted) {
        const char *actual = macho_cpu_name(out->cputype);

        wlog_error("phase=arch requested=\"%s\" actual=\"%s\""
                   " detail=\"thin Mach-O architecture mismatch\"",
                   requested, actual != NULL ? actual : "unknown");
        macho_close(out);
        return WERR_ARCH;
    }

    out->arch_name = macho_cpu_name(out->cputype);
    log_summary(out);
    return WERR_OK;
}
