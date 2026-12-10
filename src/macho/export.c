#include "macho/macho.h"

#include "common/log.h"
#include "common/util.h"

#include <errno.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

/*
 * dyld export trie 查找。
 *
 * 官方引擎里有一批符号只出现在 trie 里、不在 LC_SYMTAB 中（例如
 * `_wxime_initialize` 与 `_wxime_create_session`）；S04 的
 * macho_find_export() 只看 nlist，因此对它们返回“不是外部定义符号”。
 * 本文件按 dyld 语义遍历 trie，补上这条路径。
 *
 * 节点格式（dyld3 之前一直稳定）：
 *   uleb terminal_size
 *   terminal_size 字节的终止信息（当本节点就是某个导出名时非 0）:
 *       uleb flags
 *       flags & REEXPORT(0x08) ? (uleb ordinal, cstring import_name)
 *                              : (uleb vmoff [, flags & STUB_AND_RESOLVER(0x10) ? uleb resolver_vmoff ])
 *   u8 child_count
 *   child_count * (cstring edge, uleb child_node_offset)
 */

#define WEXPORT_FLAGS_KIND_MASK 0x0fu
#define WEXPORT_FLAGS_REEXPORT 0x08u
#define WEXPORT_FLAGS_STUB_AND_RESOLVER 0x10u

typedef struct {
    const uint8_t *bytes;
    size_t size;
    const char *wanted;
    char wanted_bare[WMACHO_SYMBOL_NAME_CAP];
    uint64_t base;
    uint64_t value;
    bool found;
    int error;
} wexport_walk;

static bool read_uleb(const uint8_t *bytes, size_t size, size_t *pos,
                      uint64_t *out)
{
    uint64_t value = 0;
    unsigned int shift = 0;

    while (*pos < size) {
        uint8_t byte = bytes[(*pos)++];

        if (shift >= 64 || (shift == 63 && (byte & 0x7eu) != 0)) {
            return false;
        }
        value |= (uint64_t)(byte & 0x7fu) << shift;
        if ((byte & 0x80u) == 0) {
            *out = value;
            return true;
        }
        shift += 7;
    }
    return false;
}

static bool read_cstring(const uint8_t *bytes, size_t size, size_t *pos,
                         const char **out)
{
    const uint8_t *nul;
    size_t remaining;

    if (*pos >= size) {
        return false;
    }
    remaining = size - *pos;
    nul = memchr(bytes + *pos, '\0', remaining);
    if (nul == NULL) {
        return false;
    }
    *out = (const char *)(bytes + *pos);
    *pos = (size_t)(nul - bytes) + 1;
    return true;
}

static void walk_node(wexport_walk *walk, size_t node_offset,
                      char *prefix, size_t prefix_length, unsigned int depth)
{
    size_t pos;
    uint64_t terminal_size = 0;
    uint64_t flags = 0;
    uint64_t value = 0;
    size_t after_terminal;
    uint8_t child_count;
    unsigned int i;

    if (walk->found || walk->error != 0) {
        return;
    }
    if (depth > 64 || node_offset >= walk->size) {
        walk->error = WERR_INPUT;
        return;
    }
    if (prefix_length >= WMACHO_SYMBOL_NAME_CAP - 1) {
        walk->error = WERR_INPUT;
        return;
    }

    pos = node_offset;
    if (!read_uleb(walk->bytes, walk->size, &pos, &terminal_size)
        || terminal_size > walk->size - pos) {
        walk->error = WERR_INPUT;
        return;
    }
    after_terminal = (size_t)terminal_size + pos;

    if (terminal_size != 0) {
        size_t terminal_pos = pos;

        if (!read_uleb(walk->bytes, walk->size, &terminal_pos, &flags)) {
            walk->error = WERR_INPUT;
            return;
        }
        /*
         * REEXPORT 的 address 字段是导入序号 + 导入名，不是本映像地址；
         * 本映像里没有这种导出，直接跳过。
         */
        if ((flags & WEXPORT_FLAGS_REEXPORT) == 0) {
            if (!read_uleb(walk->bytes, walk->size, &terminal_pos, &value)) {
                walk->error = WERR_INPUT;
                return;
            }
            if (prefix_length == strlen(walk->wanted)
                && memcmp(prefix, walk->wanted, prefix_length) == 0) {
                walk->value = walk->base + value;
                walk->found = true;
                return;
            }
            if (prefix_length == strlen(walk->wanted_bare)
                && memcmp(prefix, walk->wanted_bare, prefix_length) == 0) {
                walk->value = walk->base + value;
                walk->found = true;
                return;
            }
        }
    }

    pos = after_terminal;
    if (pos >= walk->size) {
        walk->error = WERR_INPUT;
        return;
    }
    child_count = walk->bytes[pos++];
    for (i = 0; i < child_count; i++) {
        const char *edge = NULL;
        uint64_t child_offset = 0;
        size_t edge_length;

        if (!read_cstring(walk->bytes, walk->size, &pos, &edge)
            || !read_uleb(walk->bytes, walk->size, &pos, &child_offset)) {
            walk->error = WERR_INPUT;
            return;
        }
        edge_length = strlen(edge);
        if (prefix_length + edge_length >= WMACHO_SYMBOL_NAME_CAP - 1) {
            walk->error = WERR_INPUT;
            return;
        }
        memcpy(prefix + prefix_length, edge, edge_length);
        prefix[prefix_length + edge_length] = '\0';
        walk_node(walk, (size_t)child_offset, prefix,
                  prefix_length + edge_length, depth + 1);
        if (walk->found || walk->error != 0) {
            return;
        }
    }
}

int macho_find_export_trie(const wmacho *m, const char *name,
                           uint64_t *out_value)
{
    uint8_t *trie;
    uint64_t offset;
    wexport_walk walk;
    char prefix[WMACHO_SYMBOL_NAME_CAP];
    size_t length;

    if (m == NULL || name == NULL || out_value == NULL
        || name[0] == '\0') {
        return WERR_INPUT;
    }
    if (!m->dyld_info.present || m->dyld_info.export_size == 0
        || m->dyld_info.export_off == 0) {
        return WERR_INPUT;
    }
    if (!util_u64_add(m->slice_offset, m->dyld_info.export_off, &offset)) {
        return WERR_INPUT;
    }
    trie = util_read_alloc(m->fd, offset, m->dyld_info.export_size);
    if (trie == NULL) {
        int saved = errno;

        wlog_verbose("phase=export_trie errno=%d detail=\"%s\"", saved,
                     strerror(saved));
        return WERR_INPUT;
    }

    memset(&walk, 0, sizeof(walk));
    walk.bytes = trie;
    walk.size = m->dyld_info.export_size;
    walk.wanted = name;
    walk.base = m->base;
    length = strlen(name);
    if (length > 0 && name[0] == '_' && length - 1 < sizeof(walk.wanted_bare)) {
        memcpy(walk.wanted_bare, name + 1, length); /* 含结尾 NUL */
    } else if (length + 1 < sizeof(walk.wanted_bare)) {
        walk.wanted_bare[0] = '_';
        memcpy(walk.wanted_bare + 1, name, length + 1);
    }

    prefix[0] = '\0';
    walk_node(&walk, 0, prefix, 0, 0);
    free(trie);

    if (walk.error != 0) {
        wlog_verbose("phase=export_trie symbol=\"%s\""
                     " detail=\"trie is malformed\"", name);
        return WERR_INPUT;
    }
    if (!walk.found) {
        return WERR_INPUT;
    }
    *out_value = walk.value;
    wlog_verbose("phase=export_trie symbol=\"%s\" value=0x%" PRIx64,
                 name, walk.value);
    return WERR_OK;
}