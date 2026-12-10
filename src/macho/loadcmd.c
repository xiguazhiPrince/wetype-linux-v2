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
#define LC_SYMTAB 0x02u
#define LC_LOAD_DYLIB 0x0cu
#define LC_LOAD_WEAK_DYLIB 0x80000018u
#define LC_REEXPORT_DYLIB 0x8000001fu
#define LC_LOAD_UPWARD_DYLIB 0x80000023u
#define LC_DYLD_INFO 0x22u
#define LC_DYLD_INFO_ONLY 0x80000022u
#define SEGMENT_COMMAND_64_SIZE 72u
#define SECTION_64_SIZE 80u
#define SYMTAB_COMMAND_SIZE 24u
#define DYLD_INFO_COMMAND_SIZE 48u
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

static bool range_in_slice(uint64_t offset, uint64_t size, uint64_t slice_size)
{
    uint64_t end;

    return util_u64_add(offset, size, &end) && end <= slice_size;
}

static bool is_dylib_command(uint32_t cmd)
{
    return cmd == LC_LOAD_DYLIB || cmd == LC_LOAD_WEAK_DYLIB
        || cmd == LC_REEXPORT_DYLIB || cmd == LC_LOAD_UPWARD_DYLIB;
}

static const char *parse_dylib_path(wmacho *m, const uint8_t *cmds,
                                    size_t pos, uint32_t cmdsize)
{
    uint32_t nameoff;
    const char *start;
    const char *nul;
    size_t length;
    char *dest;

    if (cmdsize < 24) {
        return "dylib load command is too short";
    }
    nameoff = util_u32le(cmds + pos + 8);
    if (nameoff < 24 || nameoff >= cmdsize) {
        return "dylib path offset is outside the load command";
    }
    start = (const char *)(cmds + pos + nameoff);
    nul = memchr(start, '\0', (size_t)(cmdsize - nameoff));
    if (nul == NULL) {
        return "dylib path is not NUL terminated";
    }
    length = (size_t)(nul - start);
    if (length >= WMACHO_DYLIB_NAME_CAP) {
        return "dylib path is too long";
    }
    if (m->ndylibs >= WMACHO_MAX_DYLIBS) {
        return "too many dylib load commands";
    }
    dest = m->dylibs[m->ndylibs];
    memcpy(dest, start, length);
    dest[length] = '\0';
    m->ndylibs++;
    return NULL;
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
    memset(&m->dyld_info, 0, sizeof(m->dyld_info));
    memset(&m->symtab, 0, sizeof(m->symtab));
    m->ndylibs = 0;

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
            {
                size_t s;

                for (s = 0; s < nsects; s++) {
                    const uint8_t *sect = cmds + pos + SEGMENT_COMMAND_64_SIZE
                        + s * SECTION_64_SIZE;
                    wsection *out;

                    if (m->nsections >= WMACHO_MAX_SECTIONS) {
                        wlog_verbose("phase=parse detail=\"section table"
                                     " truncated at %u\"",
                                     (unsigned)WMACHO_MAX_SECTIONS);
                        break;
                    }
                    out = &m->sections[m->nsections++];
                    memset(out, 0, sizeof(*out));
                    memcpy(out->name, sect, 16);
                    memcpy(out->segment, sect + 16, 16);
                    out->addr = util_u64le(sect + 32);
                    out->size = util_u64le(sect + 40);
                    out->offset = util_u32le(sect + 48);
                    out->flags = util_u32le(sect + 64);
                }
            }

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
        } else if (cmd == LC_DYLD_INFO || cmd == LC_DYLD_INFO_ONLY) {
            const uint8_t *body = cmds + pos;

            if (cmdsize < DYLD_INFO_COMMAND_SIZE) {
                detail = "LC_DYLD_INFO command is too short";
                goto parse_fail;
            }
            if (m->dyld_info.present) {
                detail = "duplicate LC_DYLD_INFO command";
                goto parse_fail;
            }
            m->dyld_info.present = true;
            m->dyld_info.rebase_off = util_u32le(body + 8);
            m->dyld_info.rebase_size = util_u32le(body + 12);
            m->dyld_info.bind_off = util_u32le(body + 16);
            m->dyld_info.bind_size = util_u32le(body + 20);
            m->dyld_info.weak_bind_off = util_u32le(body + 24);
            m->dyld_info.weak_bind_size = util_u32le(body + 28);
            m->dyld_info.lazy_bind_off = util_u32le(body + 32);
            m->dyld_info.lazy_bind_size = util_u32le(body + 36);
            m->dyld_info.export_off = util_u32le(body + 40);
            m->dyld_info.export_size = util_u32le(body + 44);
            if (!range_in_slice(m->dyld_info.rebase_off,
                                m->dyld_info.rebase_size, slice_size)
                || !range_in_slice(m->dyld_info.bind_off,
                                   m->dyld_info.bind_size, slice_size)
                || !range_in_slice(m->dyld_info.weak_bind_off,
                                   m->dyld_info.weak_bind_size, slice_size)
                || !range_in_slice(m->dyld_info.lazy_bind_off,
                                   m->dyld_info.lazy_bind_size, slice_size)
                || !range_in_slice(m->dyld_info.export_off,
                                   m->dyld_info.export_size, slice_size)) {
                detail = "dyld info range is outside the slice";
                goto parse_fail;
            }
        } else if (cmd == LC_SYMTAB) {
            const uint8_t *body = cmds + pos;
            uint64_t symbols_size;
            uint64_t symbol_end;

            if (cmdsize < SYMTAB_COMMAND_SIZE) {
                detail = "LC_SYMTAB command is too short";
                goto parse_fail;
            }
            if (m->symtab.present) {
                detail = "duplicate LC_SYMTAB command";
                goto parse_fail;
            }
            m->symtab.present = true;
            m->symtab.symoff = util_u32le(body + 8);
            m->symtab.nsyms = util_u32le(body + 12);
            m->symtab.stroff = util_u32le(body + 16);
            m->symtab.strsize = util_u32le(body + 20);
            if (!util_u64_mul(m->symtab.nsyms, 16, &symbols_size)
                || !util_u64_add(m->symtab.symoff, symbols_size,
                                 &symbol_end)
                || symbol_end > slice_size
                || !range_in_slice(m->symtab.stroff, m->symtab.strsize,
                                   slice_size)) {
                detail = "symbol table range is outside the slice";
                goto parse_fail;
            }
        } else if (is_dylib_command(cmd)) {
            const char *dylib_error = parse_dylib_path(m, cmds, pos, cmdsize);

            if (dylib_error != NULL) {
                detail = dylib_error;
                goto parse_fail;
            }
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

int macho_find_section(const wmacho *m, const char *segment,
                       const char *section, uint64_t *out_addr,
                       uint64_t *out_size, uint32_t *out_offset)
{
    size_t i;

    if (m == NULL || segment == NULL || section == NULL) {
        return WERR_INPUT;
    }
    for (i = 0; i < m->nsections; i++) {
        const wsection *candidate = &m->sections[i];

        if (strcmp(candidate->name, section) == 0
            && strcmp(candidate->segment, segment) == 0) {
            if (out_addr != NULL) {
                *out_addr = candidate->addr;
            }
            if (out_size != NULL) {
                *out_size = candidate->size;
            }
            if (out_offset != NULL) {
                *out_offset = candidate->offset;
            }
            return WERR_OK;
        }
    }
    return WERR_INPUT;
}
