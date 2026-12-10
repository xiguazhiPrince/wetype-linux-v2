#include "macho/macho.h"

#include "common/log.h"
#include "common/util.h"

#include <errno.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

#define MH_MAGIC_64 0xfeedfacfu
#define MH_MAGIC_32 0xfeedfaceu
#define MH_CIGAM_64 0xcffaedfeu
#define MH_CIGAM_32 0xcefaedfeu

#define LC_SEGMENT_64 0x19u
#define SEGMENT_COMMAND_64_SIZE 72u
#define SECTION_64_SIZE 80u
#define MAX_LOAD_COMMANDS 10000u
#define MAX_SIZEOFCMDS (16u * 1024u * 1024u)

#define CPU_TYPE_X86_64 0x01000007u
#define CPU_TYPE_ARM64 0x0100000cu

bool macho_arch_cputype(const char *arch, uint32_t *cputype)
{
    if (arch == NULL || cputype == NULL) {
        return false;
    }
    if (strcmp(arch, "x86_64") == 0) {
        *cputype = CPU_TYPE_X86_64;
        return true;
    }
    if (strcmp(arch, "arm64") == 0) {
        *cputype = CPU_TYPE_ARM64;
        return true;
    }
    return false;
}

const char *macho_cpu_name(uint32_t cputype)
{
    switch (cputype) {
    case CPU_TYPE_X86_64:
        return "x86_64";
    case CPU_TYPE_ARM64:
        return "arm64";
    default:
        return NULL;
    }
}

static int fail_parse(const wmacho *m, const char *detail)
{
    wlog_error("phase=parse slice_offset=%" PRIu64 " detail=\"%s\"",
               m->slice_offset, detail);
    return WERR_INPUT;
}

int macho_parse_thin_slice(wmacho *m, uint64_t slice_offset, uint64_t slice_size)
{
    uint8_t header[32];
    uint32_t magic;
    uint32_t ncmds;
    uint32_t sizeofcmds;
    uint8_t *cmds;
    const char *detail = NULL;
    size_t pos = 0;
    uint32_t index;
    const wsegment *text = NULL;
    size_t page;
    size_t i;
    size_t j;

    if (m == NULL || m->fd < 0) {
        return WERR_INPUT;
    }
    if (slice_size < sizeof(header) || slice_offset > m->file_size
        || slice_size > m->file_size - slice_offset) {
        return fail_parse(m, "slice range is outside the file");
    }

    if (util_pread_full(m->fd, header, sizeof(header), slice_offset) != 0) {
        int saved = errno;

        wlog_error("phase=parse slice_offset=%" PRIu64
                   " errno=%d detail=\"%s\"",
                   slice_offset, saved, strerror(saved));
        return WERR_INPUT;
    }

    magic = util_u32le(header);
    if (magic != MH_MAGIC_64) {
        if (magic == MH_MAGIC_32) {
            detail = "32-bit Mach-O is not supported";
        } else if (magic == MH_CIGAM_64 || magic == MH_CIGAM_32) {
            detail = "big-endian Mach-O is not supported";
        } else {
            detail = "not a 64-bit little-endian Mach-O";
        }
        wlog_error("phase=parse slice_offset=%" PRIu64
                   " magic=0x%08" PRIx32 " detail=\"%s\"",
                   slice_offset, magic, detail);
        return WERR_INPUT;
    }

    m->slice_offset = slice_offset;
    m->slice_size = slice_size;
    m->cputype = util_u32le(header + 4);
    m->cpusubtype = util_u32le(header + 8);
    m->filetype = util_u32le(header + 12);
    ncmds = util_u32le(header + 16);
    sizeofcmds = util_u32le(header + 20);
    m->nsegments = 0;

    if (ncmds == 0 || ncmds > MAX_LOAD_COMMANDS) {
        return fail_parse(m, "invalid load command count");
    }
    if ((uint64_t)sizeofcmds > slice_size - sizeof(header)) {
        return fail_parse(m, "load commands exceed slice size");
    }
    if (sizeofcmds > MAX_SIZEOFCMDS) {
        return fail_parse(m, "load command block is unreasonably large");
    }

    cmds = util_read_alloc(m->fd, slice_offset + sizeof(header), sizeofcmds);
    if (cmds == NULL) {
        int saved = errno;

        wlog_error("phase=parse slice_offset=%" PRIu64
                   " errno=%d detail=\"%s\"",
                   slice_offset, saved, strerror(saved));
        return WERR_INPUT;
    }

    for (index = 0; index < ncmds; index++) {
        uint32_t cmd;
        uint32_t cmdsize;

        if (pos > sizeofcmds || sizeofcmds - pos < 8) {
            detail = "truncated load command";
            goto parse_fail;
        }
        cmd = util_u32le(cmds + pos);
        cmdsize = util_u32le(cmds + pos + 4);
        if (cmdsize < 8 || cmdsize > sizeofcmds - pos) {
            detail = "invalid load command size";
            goto parse_fail;
        }

        if (cmd == LC_SEGMENT_64) {
            wsegment *seg;
            uint32_t nsects;
            uint64_t sections_size;
            uint64_t end;

            if (cmdsize < SEGMENT_COMMAND_64_SIZE) {
                detail = "LC_SEGMENT_64 command is too short";
                goto parse_fail;
            }
            nsects = util_u32le(cmds + pos + 64);
            if (!util_u64_mul(nsects, SECTION_64_SIZE, &sections_size)
                || !util_u64_add(SEGMENT_COMMAND_64_SIZE, sections_size,
                                 &sections_size)
                || sections_size > cmdsize) {
                detail = "section table exceeds LC_SEGMENT_64";
                goto parse_fail;
            }
            if (m->nsegments >= WMACHO_MAX_SEGMENTS) {
                detail = "too many LC_SEGMENT_64 commands";
                goto parse_fail;
            }

            seg = &m->segments[m->nsegments];
            memset(seg, 0, sizeof(*seg));
            memcpy(seg->name, cmds + pos + 8, 16);
            seg->name[16] = '\0';
            seg->vmaddr = util_u64le(cmds + pos + 24);
            seg->vmsize = util_u64le(cmds + pos + 32);
            seg->fileoff = util_u64le(cmds + pos + 40);
            seg->filesize = util_u64le(cmds + pos + 48);
            seg->maxprot = util_u32le(cmds + pos + 56);
            seg->initprot = util_u32le(cmds + pos + 60);
            seg->nsects = nsects;

            /*
             * 段的 fileoff 相对切片起点；这里只和 slice_size 比较，
             * 真正 pread 时由 image 层加上 m->slice_offset。
             */
            if (!util_u64_add(seg->fileoff, seg->filesize, &end)
                || end > slice_size) {
                detail = "segment file range is outside the slice";
                goto parse_fail;
            }
            if (!util_u64_add(seg->vmaddr, seg->vmsize, &end)) {
                detail = "segment virtual range overflows";
                goto parse_fail;
            }
            if (seg->filesize > seg->vmsize) {
                detail = "segment filesize exceeds vmsize";
                goto parse_fail;
            }
            m->nsegments++;
        }
        pos += cmdsize;
    }

    if (m->nsegments == 0) {
        detail = "no LC_SEGMENT_64 commands";
        goto parse_fail;
    }

    for (i = 0; i < m->nsegments; i++) {
        if (strcmp(m->segments[i].name, "__TEXT") == 0) {
            text = &m->segments[i];
            break;
        }
    }
    if (text == NULL) {
        detail = "missing __TEXT segment";
        goto parse_fail;
    }
    m->base = text->vmaddr;

    page = util_page_size();
    if (page == 0 || (m->base % (uint64_t)page) != 0) {
        detail = "__TEXT.vmaddr is not page aligned";
        goto parse_fail;
    }

    for (i = 0; i < m->nsegments; i++) {
        const wsegment *seg = &m->segments[i];

        if (strcmp(seg->name, WMACHO_PAGEZERO_NAME) == 0) {
            continue;
        }
        if (seg->vmaddr < m->base) {
            detail = "non-PAGEZERO segment vmaddr is below __TEXT";
            goto parse_fail;
        }
        if ((seg->vmaddr % (uint64_t)page) != 0) {
            detail = "segment vmaddr is not page aligned";
            goto parse_fail;
        }
    }

    for (i = 0; i < m->nsegments; i++) {
        const wsegment *a = &m->segments[i];
        uint64_t a_end;

        if (strcmp(a->name, WMACHO_PAGEZERO_NAME) == 0) {
            continue;
        }
        a_end = a->vmaddr + a->vmsize;
        for (j = i + 1; j < m->nsegments; j++) {
            const wsegment *b = &m->segments[j];
            uint64_t b_end;

            if (strcmp(b->name, WMACHO_PAGEZERO_NAME) == 0) {
                continue;
            }
            b_end = b->vmaddr + b->vmsize;
            if (a->vmaddr < b_end && b->vmaddr < a_end) {
                detail = "non-PAGEZERO segments overlap";
                goto parse_fail;
            }
        }
    }

    {
        const char *name = macho_cpu_name(m->cputype);

        m->arch_name = (name != NULL) ? name : "unknown";
    }
    free(cmds);
    return WERR_OK;

parse_fail:
    wlog_error("phase=parse slice_offset=%" PRIu64 " detail=\"%s\"",
               slice_offset, detail != NULL ? detail : "invalid Mach-O");
    free(cmds);
    m->nsegments = 0;
    return WERR_INPUT;
}
