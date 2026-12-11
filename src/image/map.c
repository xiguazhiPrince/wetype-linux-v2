#include "image/image.h"

#include "common/log.h"
#include "common/util.h"

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

#ifndef MAP_FIXED_NOREPLACE
#error "MAP_FIXED_NOREPLACE is required; build on Linux >= 4.17 with -D_GNU_SOURCE"
#endif

typedef struct {
    uint64_t start;
    uint64_t end;
    char perms[4];
} wmap_entry;

void image_init(wimage *image)
{
    if (image != NULL) {
        memset(image, 0, sizeof(*image));
    }
}

static bool is_pagezero(const wsegment *seg)
{
    return strcmp(seg->name, WMACHO_PAGEZERO_NAME) == 0;
}

const char *image_prot_string(uint32_t initprot, char out[4])
{
    out[0] = (initprot & 1u) ? 'r' : '-';
    out[1] = (initprot & 2u) ? 'w' : '-';
    out[2] = (initprot & 4u) ? 'x' : '-';
    out[3] = '\0';
    return out;
}

static int prot_from_initprot(uint32_t initprot)
{
    int prot = 0;

    if (initprot & 1u) {
        prot |= PROT_READ;
    }
    if (initprot & 2u) {
        prot |= PROT_WRITE;
    }
    if (initprot & 4u) {
        prot |= PROT_EXEC;
    }
    return prot;
}

static int compute_reservation(const wmacho *m, uint64_t *out_base,
                               uint64_t *out_size)
{
    uint64_t base = m->base;
    uint64_t end = m->base;
    uint64_t size;
    size_t page = util_page_size();
    bool any = false;
    size_t i;

    for (i = 0; i < m->nsegments; i++) {
        const wsegment *seg = &m->segments[i];
        uint64_t seg_end;

        if (is_pagezero(seg)) {
            continue;
        }
        any = true;
        if (!util_u64_add(seg->vmaddr, seg->vmsize, &seg_end)) {
            wlog_error("phase=reserve segment=%s detail=\"virtual range overflow\"",
                       seg->name);
            return WERR_INPUT;
        }
        if (seg_end > end) {
            end = seg_end;
        }
    }

    if (!any || end <= base) {
        wlog_error("phase=reserve base=0x%" PRIx64
                   " detail=\"no mappable segments\"", base);
        return WERR_INPUT;
    }
    if (!util_u64_round_up(end - base, (uint64_t)page, &size)) {
        wlog_error("phase=reserve base=0x%" PRIx64 " end=0x%" PRIx64
                   " detail=\"reservation size overflow\"", base, end);
        return WERR_INPUT;
    }
    if (size == 0 || size > (uint64_t)SIZE_MAX) {
        wlog_error("phase=reserve size=%" PRIu64
                   " detail=\"reservation size out of range\"", size);
        return WERR_INPUT;
    }
    *out_base = base;
    *out_size = size;
    return WERR_OK;
}

int image_map(wimage *image, const wmacho *m)
{
    uint64_t base = 0;
    uint64_t size = 0;
    uint64_t end;
    void *want;
    void *got;
    size_t page;
    size_t i;
    int rc;

    if (image == NULL || m == NULL) {
        return WERR_INPUT;
    }
    image_init(image);

    rc = compute_reservation(m, &base, &size);
    if (rc != WERR_OK) {
        return rc;
    }
    if (!util_u64_add(base, size, &end)) {
        wlog_error("phase=reserve base=0x%" PRIx64 " size=0x%" PRIx64
                   " detail=\"reservation end overflow\"", base, size);
        return WERR_INPUT;
    }
    wlog_verbose("phase=reserve base=0x%" PRIx64 " end=0x%" PRIx64
                 " size=0x%" PRIx64, base, end, size);

    want = (void *)(uintptr_t)base;
    got = mmap(want, (size_t)size, PROT_NONE,
               MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
    if (got == MAP_FAILED) {
        int saved = errno;

        wlog_error("phase=reserve syscall=mmap base=0x%" PRIx64
                   " size=0x%" PRIx64 " errno=%d detail=\"%s\"",
                   base, size, saved, strerror(saved));
        return WERR_MAP;
    }
    if (got != want) {
        wlog_error("phase=reserve syscall=mmap expected=0x%" PRIx64
                   " actual=0x%" PRIx64
                   " detail=\"kernel returned a different address\"",
                   base, (uint64_t)(uintptr_t)got);
        munmap(got, (size_t)size);
        return WERR_MAP;
    }
    image->reservation = got;
    image->reservation_size = size;
    page = util_page_size();

    for (i = 0; i < m->nsegments; i++) {
        const wsegment *seg = &m->segments[i];
        uint64_t offset;
        uint64_t write_size;
        uint64_t prot_size;
        uint64_t file_offset;
        uint8_t *dest;
        char prot_string[4];
        int saved;

        if (is_pagezero(seg)) {
            wlog_verbose("phase=map segment=%s status=skipped"
                         " detail=\"PAGEZERO is not mapped\"", seg->name);
            continue;
        }
        if (seg->vmsize == 0) {
            wlog_verbose("phase=map segment=%s status=skipped"
                         " detail=\"zero vmsize\"", seg->name);
            continue;
        }

        offset = seg->vmaddr - base;
        if (offset > size || seg->vmsize > size - offset) {
            wlog_error("phase=map segment=%s vmaddr=0x%" PRIx64
                       " detail=\"segment is outside the reservation\"",
                       seg->name, seg->vmaddr);
            goto map_fail;
        }
        dest = (uint8_t *)image->reservation + (size_t)offset;
        image_prot_string(seg->initprot, prot_string);

        if (seg->filesize > 0) {
            bool file_mapped = false;

            if (seg->filesize > (uint64_t)SIZE_MAX
                || !util_u64_round_up(seg->filesize, (uint64_t)page,
                                      &write_size)
                || write_size > size - offset
                || write_size > (uint64_t)SIZE_MAX) {
                wlog_error("phase=map segment=%s filesize=%" PRIu64
                           " detail=\"file range exceeds reservation\"",
                           seg->name, seg->filesize);
                goto map_fail;
            }
            if (!util_u64_add(m->slice_offset, seg->fileoff, &file_offset)) {
                wlog_error("phase=map segment=%s detail=\"file offset overflow\"",
                           seg->name);
                goto map_fail;
            }
            /*
             * S13：只读段（__TEXT/__LINKEDIT，约 68 MB）能对齐就直接
             * 映射文件，不再 pread 到匿名页——原来每次启动都要拷贝这
             * 70 MB，实测占启动时间四分之一。文件映射把拷贝换成按需
             * 缺页；__LINKEDIT 只在解析 fixup 时经 fd 读取，内存里的
             * 映射根本不会被访问，连页都不会进 RSS。
             *
             * 可写段（__DATA_CONST/__DATA）仍走 pread：它们接下来要被
             * rebase/bind 写，文件映射会为每页付一次 COW 缺页和 4 KiB
             * 拷贝，而它们总共才几 MB。
             *
             * 对齐条件不满足或 mmap 失败时自动退回 pread，行为不变。
             */
            if ((seg->initprot & 2u) == 0
                && file_offset % (uint64_t)page == 0
                && (seg->vmaddr - base) % (uint64_t)page == 0
                && file_offset <= m->file_size
                && write_size <= m->file_size - file_offset) {
                void *mapped = mmap(dest, (size_t)write_size,
                                    prot_from_initprot(seg->initprot),
                                    MAP_PRIVATE | MAP_FIXED, m->fd,
                                    (off_t)file_offset);

                if (mapped == dest) {
                    file_mapped = true;
                    image->file_backed_mask |= (uint64_t)1 << i;
                    /*
                     * filesize 不是整页时，映射尾部会带出文件里的填充
                     * 字节，而 Mach-O 语义要求这段是 0（__LINKEDIT 末尾
                     * 就是这样）。先临时可写、清零，再由下面的统一
                     * mprotect 恢复最终权限。
                     */
                    if (seg->filesize % (uint64_t)page != 0) {
                        uint64_t page_start =
                            (seg->filesize / (uint64_t)page)
                            * (uint64_t)page;

                        if (mprotect(dest + page_start, page,
                                     PROT_READ | PROT_WRITE) != 0) {
                            saved = errno;
                            wlog_error("phase=map segment=%s"
                                       " syscall=mprotect addr=0x%" PRIx64
                                       " errno=%d detail=\"%s\"", seg->name,
                                       seg->vmaddr + page_start, saved,
                                       strerror(saved));
                            goto map_fail;
                        }
                        memset(dest + seg->filesize, 0,
                               (size_t)(write_size - seg->filesize));
                    }
                } else if (mapped != MAP_FAILED) {
                    /* MAP_FIXED 不应返回别的地址；真出现就放弃这块。 */
                    munmap(mapped, (size_t)write_size);
                }
            }
            if (!file_mapped) {
                if (mprotect(dest, (size_t)write_size,
                             PROT_READ | PROT_WRITE) != 0) {
                    saved = errno;
                    wlog_error("phase=map segment=%s syscall=mprotect"
                               " addr=0x%" PRIx64 " len=%" PRIu64
                               " prot=rw- errno=%d detail=\"%s\"",
                               seg->name, seg->vmaddr, write_size,
                               saved, strerror(saved));
                    goto map_fail;
                }
                if (util_pread_full(m->fd, dest, (size_t)seg->filesize,
                                    file_offset) != 0) {
                    saved = errno;
                    wlog_error("phase=map segment=%s syscall=pread"
                               " file_offset=%" PRIu64 " filesize=%" PRIu64
                               " errno=%d detail=\"%s\"",
                               seg->name, file_offset, seg->filesize,
                               saved, strerror(saved));
                    goto map_fail;
                }
            }
            if (seg->vmaddr == base && seg->fileoff == 0
                && seg->filesize >= 4) {
                uint8_t magic_bytes[4];

                memcpy(magic_bytes, dest, sizeof(magic_bytes));
                wlog_verbose("phase=map segment=%s header_magic=0x%08" PRIx32,
                             seg->name, util_u32le(magic_bytes));
            }
            if (seg->filesize < seg->vmsize) {
                wlog_verbose("phase=map segment=%s zero_tail=%" PRIu64,
                             seg->name, seg->vmsize - seg->filesize);
            }
        }

        if (!util_u64_round_up(seg->vmsize, (uint64_t)page, &prot_size)
            || prot_size > size - offset
            || prot_size > (uint64_t)SIZE_MAX) {
            wlog_error("phase=map segment=%s vmsize=%" PRIu64
                       " detail=\"protection range exceeds reservation\"",
                       seg->name, seg->vmsize);
            goto map_fail;
        }
        if (mprotect(dest, (size_t)prot_size,
                     prot_from_initprot(seg->initprot)) != 0) {
            saved = errno;
            wlog_error("phase=map segment=%s syscall=mprotect"
                       " addr=0x%" PRIx64 " len=%" PRIu64
                       " prot=%s errno=%d detail=\"%s\"",
                       seg->name, seg->vmaddr, prot_size, prot_string,
                       saved, strerror(saved));
            goto map_fail;
        }

        wlog_verbose("phase=map segment=%s vmaddr=0x%" PRIx64
                     " vmsize=%" PRIu64 " fileoff=%" PRIu64
                     " filesize=%" PRIu64 " prot=%s status=ok",
                     seg->name, seg->vmaddr, seg->vmsize, seg->fileoff,
                     seg->filesize, prot_string);
    }

    image->mapped = true;
    return WERR_OK;

map_fail:
    (void)image_unmap(image);
    return WERR_MAP;
}

bool image_unmap(wimage *image)
{
    bool ok = true;

    if (image == NULL) {
        return true;
    }
    if (image->reservation != NULL && image->reservation_size > 0) {
        uint64_t base = (uint64_t)(uintptr_t)image->reservation;
        uint64_t size = image->reservation_size;

        if (munmap(image->reservation,
                   (size_t)image->reservation_size) != 0) {
            int saved = errno;

            wlog_error("phase=unmap syscall=munmap base=0x%" PRIx64
                       " size=%" PRIu64 " errno=%d detail=\"%s\"",
                       base, size, saved, strerror(saved));
            ok = false;
        } else {
            wlog_verbose("phase=unmap base=0x%" PRIx64 " size=%" PRIu64
                         " status=ok", base, size);
        }
    }
    image->reservation = NULL;
    image->reservation_size = 0;
    return ok;
}

bool image_advise_dontneed(const wimage *image, const wmacho *m,
                           const char *name)
{
    size_t i;
    size_t page;

    if (image == NULL || m == NULL || name == NULL
        || image->reservation == NULL) {
        return false;
    }
    page = util_page_size();
    for (i = 0; i < m->nsegments; i++) {
        const wsegment *seg = &m->segments[i];
        uint64_t offset;
        uint64_t length;
        uint8_t *dest;

        if (strcmp(seg->name, name) != 0) {
            continue;
        }
        if (i >= 64
            || (image->file_backed_mask & ((uint64_t)1 << i)) == 0) {
            return false;
        }
        if (seg->vmaddr < m->base
            || !util_u64_round_up(seg->vmsize, (uint64_t)page, &length)) {
            return false;
        }
        offset = seg->vmaddr - m->base;
        if (offset > image->reservation_size
            || length > image->reservation_size - offset
            || length > (uint64_t)SIZE_MAX) {
            return false;
        }
        dest = (uint8_t *)image->reservation + (size_t)offset;
        return madvise(dest, (size_t)length, MADV_DONTNEED) == 0;
    }
    return false;
}

static int append_map(wmap_entry **entries, size_t *count, size_t *capacity,
                      uint64_t start, uint64_t end, const char *perms)
{
    wmap_entry *entry;

    if (*count == *capacity) {
        size_t next = (*capacity == 0) ? 64 : (*capacity * 2);
        wmap_entry *grown;

        if (next < *capacity
            || next > SIZE_MAX / sizeof(wmap_entry)) {
            errno = EOVERFLOW;
            return -1;
        }
        grown = realloc(*entries, next * sizeof(wmap_entry));
        if (grown == NULL) {
            return -1;
        }
        *entries = grown;
        *capacity = next;
    }

    entry = &(*entries)[*count];
    entry->start = start;
    entry->end = end;
    entry->perms[0] = perms[0];
    entry->perms[1] = perms[1];
    entry->perms[2] = perms[2];
    entry->perms[3] = '\0';
    (*count)++;
    return 0;
}

static int load_process_maps(wmap_entry **out_entries, size_t *out_count)
{
    FILE *fp;
    char *line = NULL;
    size_t line_capacity = 0;
    wmap_entry *entries = NULL;
    size_t count = 0;
    size_t capacity = 0;
    int result = 0;

    *out_entries = NULL;
    *out_count = 0;

    fp = fopen("/proc/self/maps", "r");
    if (fp == NULL) {
        int saved = errno;

        wlog_error("phase=verify file=\"/proc/self/maps\" errno=%d"
                   " detail=\"%s\"", saved, strerror(saved));
        return -1;
    }

    while (getline(&line, &line_capacity, fp) >= 0) {
        uint64_t start = 0;
        uint64_t end = 0;
        char perms[8] = {0};

        if (sscanf(line, "%" SCNx64 "-%" SCNx64 " %7s",
                   &start, &end, perms) != 3) {
            continue;
        }
        if (end <= start || strlen(perms) < 3) {
            continue;
        }
        if (append_map(&entries, &count, &capacity, start, end, perms) != 0) {
            int saved = errno;

            wlog_error("phase=verify errno=%d"
                       " detail=\"cannot grow maps table: %s\"",
                       saved, strerror(saved));
            result = -1;
            break;
        }
    }

    if (result == 0 && ferror(fp)) {
        int saved = errno != 0 ? errno : EIO;

        wlog_error("phase=verify file=\"/proc/self/maps\" errno=%d"
                   " detail=\"%s\"", saved, strerror(saved));
        result = -1;
    }

    free(line);
    fclose(fp);

    if (result == 0 && count == 0) {
        wlog_error("phase=verify file=\"/proc/self/maps\""
                   " detail=\"no mappings parsed\"");
        result = -1;
    }
    if (result != 0) {
        free(entries);
        return -1;
    }

    *out_entries = entries;
    *out_count = count;
    return 0;
}

int image_verify(wimage *image, const wmacho *m)
{
    wmap_entry *maps = NULL;
    size_t map_count = 0;
    uint64_t page;
    size_t i;

    if (image == NULL || m == NULL || image->reservation == NULL
        || !image->mapped) {
        wlog_error("phase=verify detail=\"image is not mapped\"");
        return WERR_MAP;
    }
    if (load_process_maps(&maps, &map_count) != 0) {
        return WERR_MAP;
    }
    page = (uint64_t)util_page_size();

    for (i = 0; i < m->nsegments; i++) {
        const wsegment *seg = &m->segments[i];
        char expected[4];
        uint64_t seg_end;
        uint64_t last_page;
        uint64_t address;
        uint64_t pages = 0;

        if (is_pagezero(seg)) {
            continue;
        }
        image_prot_string(seg->initprot, expected);
        if (seg->vmsize == 0) {
            wlog_verbose("phase=verify segment=%s pages=0 prot=%s"
                         " status=ok", seg->name, expected);
            continue;
        }
        if (!util_u64_add(seg->vmaddr, seg->vmsize, &seg_end)) {
            wlog_error("phase=verify segment=%s detail=\"virtual range overflow\"",
                       seg->name);
            free(maps);
            return WERR_MAP;
        }
        last_page = ((seg_end - 1) / page) * page;
        address = seg->vmaddr;

        for (;;) {
            const wmap_entry *hit = NULL;
            size_t j;

            for (j = 0; j < map_count; j++) {
                if (address >= maps[j].start && address < maps[j].end) {
                    hit = &maps[j];
                    break;
                }
            }
            if (hit == NULL) {
                wlog_error("phase=verify segment=%s address=0x%" PRIx64
                           " expected=%s actual=\"none\""
                           " detail=\"page is not mapped\"",
                           seg->name, address, expected);
                free(maps);
                return WERR_MAP;
            }
            if (strncmp(hit->perms, expected, 3) != 0) {
                wlog_error("phase=verify segment=%s address=0x%" PRIx64
                           " expected=%s actual=\"%s\""
                           " detail=\"permission mismatch\"",
                           seg->name, address, expected, hit->perms);
                free(maps);
                return WERR_MAP;
            }
            pages++;
            if (address == last_page) {
                break;
            }
            {
                uint64_t next;

                if (!util_u64_add(address, page, &next)
                    || next > last_page) {
                    wlog_error("phase=verify segment=%s"
                               " detail=\"page walk overflow\"", seg->name);
                    free(maps);
                    return WERR_MAP;
                }
                address = next;
            }
        }

        wlog_verbose("phase=verify segment=%s vmaddr=0x%" PRIx64
                     " vmsize=%" PRIu64 " pages=%" PRIu64
                     " prot=%s status=ok",
                     seg->name, seg->vmaddr, seg->vmsize, pages, expected);
    }

    free(maps);
    image->maps_verified = true;
    return WERR_OK;
}
