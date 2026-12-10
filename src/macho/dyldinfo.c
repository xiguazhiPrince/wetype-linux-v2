#include "macho/macho.h"

#include "common/log.h"
#include "common/util.h"

#include <errno.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

#define REBASE_OPCODE_MASK 0xf0u
#define BIND_OPCODE_MASK 0xf0u
#define BIND_IMMEDIATE_MASK 0x0fu

#define REBASE_TYPE_POINTER 1
#define BIND_TYPE_POINTER 1

#define BIND_SYMBOL_FLAGS_MASK 0x0fu

/* 防止损坏的指令流让循环规模失控。真实映像约 20 万条 rebase、3 万条 bind。 */
#define MAX_FIXUPS 4000000u

static bool read_uleb(const uint8_t **cursor, const uint8_t *end,
                      uint64_t *out)
{
    const uint8_t *p = *cursor;
    uint64_t value = 0;
    unsigned shift = 0;

    for (;;) {
        uint8_t byte;

        if (p >= end || shift > 63) {
            return false;
        }
        byte = *p++;
        if (shift == 63 && (byte & 0x7eu) != 0) {
            return false;
        }
        value |= (uint64_t)(byte & 0x7fu) << shift;
        if ((byte & 0x80u) == 0) {
            *out = value;
            *cursor = p;
            return true;
        }
        shift += 7;
    }
}

static bool read_sleb(const uint8_t **cursor, const uint8_t *end,
                      int64_t *out)
{
    const uint8_t *p = *cursor;
    uint64_t value = 0;
    unsigned shift = 0;
    uint8_t byte = 0;

    for (;;) {
        if (p >= end || shift > 63) {
            return false;
        }
        byte = *p++;
        value |= (uint64_t)(byte & 0x7fu) << shift;
        shift += 7;
        if ((byte & 0x80u) == 0) {
            break;
        }
    }
    if (shift < 64 && (byte & 0x40u) != 0) {
        value |= (~(uint64_t)0) << shift;
    }
    *out = (int64_t)value;
    *cursor = p;
    return true;
}

static int load_blob(const wmacho *m, uint32_t offset, uint32_t size,
                     uint8_t **out)
{
    uint64_t file_offset;
    uint64_t end;

    *out = NULL;
    if (size == 0) {
        return WERR_OK;
    }
    if (!util_u64_add(offset, size, &end) || end > m->slice_size) {
        wlog_error("phase=dyldinfo offset=%" PRIu32 " size=%" PRIu32
                   " slice_size=%" PRIu64
                   " detail=\"指令流超出切片范围\"",
                   offset, size, m->slice_size);
        return WERR_INPUT;
    }
    if (!util_u64_add(m->slice_offset, offset, &file_offset)) {
        wlog_error("phase=dyldinfo detail=\"指令流文件偏移溢出\"");
        return WERR_INPUT;
    }
    *out = util_read_alloc(m->fd, file_offset, size);
    if (*out == NULL) {
        int saved = errno;

        wlog_error("phase=dyldinfo offset=%" PRIu32 " size=%" PRIu32
                   " errno=%d detail=\"%s\"", offset, size, saved,
                   strerror(saved));
        return WERR_INPUT;
    }
    return WERR_OK;
}

static int walk_rebase_blob(const wmacho *m, const uint8_t *data, size_t size,
                            wmacho_rebase_cb cb, void *ctx)
{
    const uint8_t *p = data;
    const uint8_t *end = data + size;
    uint32_t seg_index = 0;
    uint64_t seg_offset = 0;
    uint64_t total = 0;
    int type = REBASE_TYPE_POINTER;

    while (p < end) {
        uint8_t byte = *p++;
        uint8_t opcode = byte & REBASE_OPCODE_MASK;
        uint8_t immediate = byte & 0x0fu;
        uint64_t count = 0;
        uint64_t skip = 0;
        uint64_t delta = 0;
        uint64_t i;
        int rc;

        switch (opcode) {
        case 0x00: /* REBASE_OPCODE_DONE */
            return WERR_OK;
        case 0x10: /* SET_TYPE_IMM */
            type = immediate;
            if (type != REBASE_TYPE_POINTER) {
                wlog_error("phase=rebase type=%d"
                           " detail=\"只支持 REBASE_TYPE_POINTER\"", type);
                return WERR_BIND;
            }
            break;
        case 0x20: /* SET_SEGMENT_AND_OFFSET_ULEB */
            if (!read_uleb(&p, end, &seg_offset)) {
                goto malformed;
            }
            seg_index = immediate;
            break;
        case 0x30: /* ADD_ADDR_ULEB */
            if (!read_uleb(&p, end, &delta)) {
                goto malformed;
            }
            seg_offset += delta;
            break;
        case 0x40: /* ADD_ADDR_IMM_SCALED */
            seg_offset += (uint64_t)immediate * 8u;
            break;
        case 0x50: /* DO_REBASE_IMM_TIMES */
            count = immediate;
            break;
        case 0x60: /* DO_REBASE_ULEB_TIMES */
            if (!read_uleb(&p, end, &count)) {
                goto malformed;
            }
            break;
        case 0x70: /* DO_REBASE_ADD_ADDR_ULEB */
            if (!read_uleb(&p, end, &delta)) {
                goto malformed;
            }
            count = 1;
            skip = delta;
            break;
        case 0x80: /* DO_REBASE_ULEB_TIMES_SKIPPING_ULEB */
            if (!read_uleb(&p, end, &count)
                || !read_uleb(&p, end, &skip)) {
                goto malformed;
            }
            break;
        default:
            goto malformed;
        }

        if (count > MAX_FIXUPS || total > MAX_FIXUPS - count) {
            wlog_error("phase=rebase count=%" PRIu64
                       " detail=\"rebase 数量超出上限\"", count);
            return WERR_BIND;
        }
        if (opcode == 0x50 || opcode == 0x60) {
            skip = 0;
        }
        if (opcode == 0x50 || opcode == 0x60 || opcode == 0x70
            || opcode == 0x80) {
            for (i = 0; i < count; i++) {
                rc = cb(ctx, seg_index, seg_offset);
                if (rc != 0) {
                    return rc;
                }
                seg_offset += 8u + skip;
            }
            total += count;
        }
    }

    return WERR_OK;

malformed:
    wlog_error("phase=rebase offset=%zu detail=\"rebase 指令流损坏\"",
               (size_t)(p - data));
    (void)m;
    return WERR_BIND;
}

int macho_walk_rebase(const wmacho *m, wmacho_rebase_cb cb, void *ctx)
{
    uint8_t *blob = NULL;
    int rc;

    if (m == NULL || cb == NULL) {
        return WERR_INPUT;
    }
    if (!m->dyld_info.present) {
        wlog_error("phase=rebase detail=\"映像没有 LC_DYLD_INFO\"");
        return WERR_INPUT;
    }
    rc = load_blob(m, m->dyld_info.rebase_off, m->dyld_info.rebase_size,
                   &blob);
    if (rc != WERR_OK) {
        return rc;
    }
    if (blob == NULL) {
        return WERR_OK;
    }
    rc = walk_rebase_blob(m, blob, m->dyld_info.rebase_size, cb, ctx);
    free(blob);
    return rc;
}

static int walk_bind_blob(const wmacho *m, int stream, const uint8_t *data,
                          size_t size, wmacho_bind_cb cb, void *ctx)
{
    const uint8_t *p = data;
    const uint8_t *end = data + size;
    uint32_t seg_index = 0;
    uint64_t seg_offset = 0;
    int dylib_ordinal = (stream == WMACHO_BIND_WEAK) ? -3 : 0;
    const char *symbol = NULL;
    uint32_t symbol_flags = 0;
    int bind_type = BIND_TYPE_POINTER;
    int64_t addend = 0;
    uint64_t total = 0;
    bool lazy = (stream == WMACHO_BIND_LAZY);

    while (p < end) {
        uint8_t byte = *p++;
        uint8_t opcode = byte & BIND_OPCODE_MASK;
        uint8_t immediate = byte & BIND_IMMEDIATE_MASK;
        uint64_t count = 0;
        uint64_t skip = 0;
        uint64_t delta = 0;
        uint64_t i;
        bool advance = false;
        int rc;

        switch (opcode) {
        case 0x00: /* BIND_OPCODE_DONE */
            if (!lazy) {
                return WERR_OK;
            }
            break;
        case 0x10: /* SET_DYLIB_ORDINAL_IMM */
            dylib_ordinal = immediate;
            break;
        case 0x20: { /* SET_DYLIB_ORDINAL_ULEB */
            uint64_t value;

            if (!read_uleb(&p, end, &value) || value > 0x7fffffffULL) {
                goto malformed;
            }
            dylib_ordinal = (int)value;
            break;
        }
        case 0x30: /* SET_DYLIB_SPECIAL_IMM */
            dylib_ordinal = (immediate == 0)
                ? 0 : (int)(int8_t)(immediate | 0xf0u);
            break;
        case 0x40: { /* SET_SYMBOL_TRAILING_FLAGS_IMM */
            const uint8_t *nul = memchr(p, '\0', (size_t)(end - p));

            if (nul == NULL) {
                goto malformed;
            }
            symbol = (const char *)p;
            symbol_flags = immediate & BIND_SYMBOL_FLAGS_MASK;
            p = nul + 1;
            break;
        }
        case 0x50: /* SET_TYPE_IMM */
            bind_type = immediate;
            if (bind_type != BIND_TYPE_POINTER) {
                wlog_error("phase=bind type=%d"
                           " detail=\"只支持 BIND_TYPE_POINTER\"",
                           bind_type);
                return WERR_BIND;
            }
            break;
        case 0x60: /* SET_ADDEND_SLEB */
            if (!read_sleb(&p, end, &addend)) {
                goto malformed;
            }
            break;
        case 0x70: /* SET_SEGMENT_AND_OFFSET_ULEB */
            if (!read_uleb(&p, end, &seg_offset)) {
                goto malformed;
            }
            seg_index = immediate;
            break;
        case 0x80: /* ADD_ADDR_ULEB */
            if (!read_uleb(&p, end, &delta)) {
                goto malformed;
            }
            seg_offset += delta;
            break;
        case 0x90: /* DO_BIND */
            count = 1;
            skip = 0;
            /*
             * dyld 的每一个 DO_BIND 变体都会在绑定后前进一个指针宽度：
             * DO_BIND 走 8 字节，DO_BIND_ADD_ADDR_* 走 8+delta，
             * DO_BIND_ULEB_TIMES_SKIPPING_ULEB 每项走 8+skip。
             * 这里漏掉步进会让连续 DO_BIND 全部落到同一个槽位，
             * 其余槽位保持 0（S04 里表现为 GOT 解引用空指针）。
             */
            advance = true;
            break;
        case 0xa0: /* DO_BIND_ADD_ADDR_ULEB */
            if (!read_uleb(&p, end, &delta)) {
                goto malformed;
            }
            count = 1;
            skip = delta;
            advance = true;
            break;
        case 0xb0: /* DO_BIND_ADD_ADDR_IMM_SCALED */
            count = 1;
            skip = (uint64_t)immediate * 8u;
            advance = true;
            break;
        case 0xc0: /* DO_BIND_ULEB_TIMES_SKIPPING_ULEB */
            if (!read_uleb(&p, end, &count)
                || !read_uleb(&p, end, &skip)) {
                goto malformed;
            }
            advance = true;
            break;
        default:
            goto malformed;
        }

        if (opcode == 0x90 || opcode == 0xa0 || opcode == 0xb0
            || opcode == 0xc0) {
            if (symbol == NULL) {
                wlog_error("phase=bind stream=%d"
                           " detail=\"DO_BIND 之前没有设置符号名\"", stream);
                return WERR_BIND;
            }
            if (count > MAX_FIXUPS || total > MAX_FIXUPS - count) {
                wlog_error("phase=bind stream=%d count=%" PRIu64
                           " detail=\"bind 数量超出上限\"", stream, count);
                return WERR_BIND;
            }
            for (i = 0; i < count; i++) {
                rc = cb(ctx, stream, seg_index, seg_offset,
                        dylib_ordinal, symbol, symbol_flags, bind_type,
                        addend);
                if (rc != 0) {
                    return rc;
                }
                if (advance) {
                    seg_offset += 8u + skip;
                }
            }
            total += count;
        }
    }

    return WERR_OK;

malformed:
    wlog_error("phase=bind stream=%d offset=%zu detail=\"bind 指令流损坏\"",
               stream, (size_t)(p - data));
    (void)m;
    return WERR_BIND;
}

int macho_walk_bind(const wmacho *m, int stream, wmacho_bind_cb cb, void *ctx)
{
    uint8_t *blob = NULL;
    uint32_t offset;
    uint32_t size;
    int rc;

    if (m == NULL || cb == NULL
        || stream < WMACHO_BIND_BIND || stream > WMACHO_BIND_LAZY) {
        return WERR_INPUT;
    }
    if (!m->dyld_info.present) {
        wlog_error("phase=bind detail=\"映像没有 LC_DYLD_INFO\"");
        return WERR_INPUT;
    }
    switch (stream) {
    case WMACHO_BIND_BIND:
        offset = m->dyld_info.bind_off;
        size = m->dyld_info.bind_size;
        break;
    case WMACHO_BIND_WEAK:
        offset = m->dyld_info.weak_bind_off;
        size = m->dyld_info.weak_bind_size;
        break;
    default:
        offset = m->dyld_info.lazy_bind_off;
        size = m->dyld_info.lazy_bind_size;
        break;
    }
    rc = load_blob(m, offset, size, &blob);
    if (rc != WERR_OK) {
        return rc;
    }
    if (blob == NULL) {
        return WERR_OK;
    }
    rc = walk_bind_blob(m, stream, blob, size, cb, ctx);
    free(blob);
    return rc;
}
