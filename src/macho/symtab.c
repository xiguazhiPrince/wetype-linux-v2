#include "macho/macho.h"

#include "common/log.h"
#include "common/util.h"

#include <errno.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

#define NLIST_64_SIZE 16u
#define N_STAB 0xe0u
#define N_TYPE 0x0eu
#define N_EXT 0x01u
#define N_UNDF 0x00u
#define N_SECT 0x0eu

/* nlist_64 字段偏移：n_un.n_strx(0) n_type(4) n_sect(5) n_desc(6) n_value(8)。 */
#define NLIST_64_TYPE_OFFSET 4u
#define NLIST_64_SECT_OFFSET 5u
#define NLIST_64_VALUE_OFFSET 8u

/* 一张已读入内存的 LC_SYMTAB 视图。 */
typedef struct {
    uint8_t *symbols;
    uint8_t *strings;
    uint32_t nsyms;
    uint32_t strsize;
} wsymtab_view;

typedef struct {
    char **slots; /* 字符串所有权在这里；空槽为 NULL */
    size_t capacity;
    size_t count;
} wname_set;

static uint64_t name_hash(const char *name)
{
    uint64_t hash = 1469598103934665603ULL;

    while (*name != '\0') {
        hash ^= (unsigned char)*name++;
        hash *= 1099511628211ULL;
    }
    return hash;
}

static bool name_set_init(wname_set *set, size_t capacity)
{
    size_t slots = 64;

    while (slots < capacity * 2 && slots < (SIZE_MAX / 2)) {
        slots *= 2;
    }
    set->slots = calloc(slots, sizeof(char *));
    if (set->slots == NULL) {
        return false;
    }
    set->capacity = slots;
    set->count = 0;
    return true;
}

static void name_set_free(wname_set *set)
{
    size_t i;

    if (set == NULL) {
        return;
    }
    for (i = 0; i < set->capacity; i++) {
        free(set->slots[i]);
    }
    free(set->slots);
    memset(set, 0, sizeof(*set));
}

static int name_set_grow(wname_set *set)
{
    size_t next = set->capacity * 2;
    char **slots;
    size_t i;

    if (next < set->capacity || next > SIZE_MAX / sizeof(char *)) {
        errno = EOVERFLOW;
        return -1;
    }
    slots = calloc(next, sizeof(char *));
    if (slots == NULL) {
        return -1;
    }
    for (i = 0; i < set->capacity; i++) {
        char *name = set->slots[i];
        size_t index;

        if (name == NULL) {
            continue;
        }
        index = (size_t)(name_hash(name) & (uint64_t)(next - 1));
        while (slots[index] != NULL) {
            index = (index + 1) & (next - 1);
        }
        slots[index] = name;
    }
    free(set->slots);
    set->slots = slots;
    set->capacity = next;
    return 0;
}

/* 返回 1 表示插入，0 表示重复，-1 表示内存不足。 */
static int name_set_insert(wname_set *set, char *name)
{
    size_t index;

    if (set->count * 10 >= set->capacity * 7) {
        if (name_set_grow(set) != 0) {
            return -1;
        }
    }
    index = (size_t)(name_hash(name) & (uint64_t)(set->capacity - 1));
    for (;;) {
        char *slot = set->slots[index];

        if (slot == NULL) {
            set->slots[index] = name;
            set->count++;
            return 1;
        }
        if (strcmp(slot, name) == 0) {
            return 0;
        }
        index = (index + 1) & (set->capacity - 1);
    }
}

static void name_set_drain(wname_set *set, wundefined_list *out)
{
    size_t i;
    size_t next = 0;

    out->names = malloc((set->count == 0 ? 1 : set->count) * sizeof(char *));
    if (out->names == NULL) {
        out->count = 0;
        return;
    }
    for (i = 0; i < set->capacity; i++) {
        if (set->slots[i] != NULL) {
            out->names[next++] = set->slots[i];
            set->slots[i] = NULL;
        }
    }
    out->count = next;
    free(set->slots);
    set->slots = NULL;
    set->capacity = 0;
    set->count = 0;
}

void macho_undefined_free(wundefined_list *list)
{
    size_t i;

    if (list == NULL) {
        return;
    }
    for (i = 0; i < list->count; i++) {
        free(list->names[i]);
    }
    free(list->names);
    list->names = NULL;
    list->count = 0;
}

static bool symbol_is_undefined(const uint8_t *entry)
{
    uint8_t type = entry[4];

    if ((type & N_STAB) != 0 && (type & N_TYPE) != N_UNDF) {
        return false;
    }
    return (type & N_TYPE) == N_UNDF && (type & N_EXT) != 0;
}

static void symtab_view_close(wsymtab_view *view)
{
    if (view == NULL) {
        return;
    }
    free(view->symbols);
    free(view->strings);
    memset(view, 0, sizeof(*view));
}

static int symtab_view_open(const wmacho *m, wsymtab_view *view)
{
    uint64_t symbols_size;
    uint64_t symbols_offset;
    uint64_t strings_offset;

    memset(view, 0, sizeof(*view));
    if (m == NULL || m->fd < 0 || !m->symtab.present) {
        wlog_error("phase=symbols detail=\"image has no LC_SYMTAB\"");
        return WERR_INPUT;
    }
    if (m->symtab.nsyms == 0 || m->symtab.strsize == 0) {
        wlog_error("phase=symbols nsyms=%" PRIu32 " strsize=%" PRIu32
                   " detail=\"empty symbol or string table\"",
                   m->symtab.nsyms, m->symtab.strsize);
        return WERR_INPUT;
    }
    if (!util_u64_mul(m->symtab.nsyms, NLIST_64_SIZE, &symbols_size)
        || !util_u64_add(m->slice_offset, m->symtab.symoff,
                         &symbols_offset)
        || !util_u64_add(m->slice_offset, m->symtab.stroff,
                         &strings_offset)) {
        wlog_error("phase=symbols detail=\"symbol table offset overflow\"");
        return WERR_INPUT;
    }

    view->symbols = util_read_alloc(m->fd, symbols_offset, symbols_size);
    view->strings = util_read_alloc(m->fd, strings_offset, m->symtab.strsize);
    if (view->symbols == NULL || view->strings == NULL) {
        int saved = errno;

        wlog_error("phase=symbols errno=%d detail=\"%s\"",
                   saved, strerror(saved));
        symtab_view_close(view);
        return WERR_INPUT;
    }
    view->nsyms = m->symtab.nsyms;
    view->strsize = m->symtab.strsize;
    return WERR_OK;
}

int macho_read_undefined(const wmacho *m, wundefined_list *out)
{
    wsymtab_view view;
    uint32_t i;
    wname_set set;
    int result = WERR_INPUT;

    if (out == NULL) {
        return WERR_INPUT;
    }
    memset(out, 0, sizeof(*out));
    memset(&set, 0, sizeof(set));
    memset(&view, 0, sizeof(view));

    if (symtab_view_open(m, &view) != WERR_OK) {
        return WERR_INPUT;
    }
    if (!name_set_init(&set, 8192)) {
        int saved = errno;

        wlog_error("phase=symbols errno=%d detail=\"%s\"",
                   saved, strerror(saved));
        goto done;
    }

    for (i = 0; i < view.nsyms; i++) {
        const uint8_t *entry = view.symbols + (size_t)i * NLIST_64_SIZE;
        uint32_t name_offset;
        const char *name;
        const char *nul;
        size_t length;
        char *copy;

        if (!symbol_is_undefined(entry)) {
            continue;
        }
        name_offset = util_u32le(entry);
        if (name_offset >= view.strsize) {
            wlog_error("phase=symbols index=%" PRIu32
                       " name_offset=%" PRIu32
                       " detail=\"symbol name is outside the string table\"",
                       i, name_offset);
            goto done;
        }
        name = (const char *)(view.strings + name_offset);
        nul = memchr(name, '\0', view.strsize - name_offset);
        if (nul == NULL) {
            wlog_error("phase=symbols index=%" PRIu32
                       " detail=\"symbol name is not NUL terminated\"", i);
            goto done;
        }
        length = (size_t)(nul - name);
        if (length == 0) {
            continue;
        }
        copy = malloc(length + 1);
        if (copy == NULL) {
            wlog_error("phase=symbols index=%" PRIu32
                       " detail=\"cannot allocate symbol name\"", i);
            goto done;
        }
        memcpy(copy, name, length + 1);

        {
            int inserted = name_set_insert(&set, copy);

            if (inserted < 0) {
                free(copy);
                wlog_error("phase=symbols index=%" PRIu32
                           " detail=\"cannot grow symbol set\"", i);
                goto done;
            }
            if (inserted == 0) {
                free(copy);
            }
        }
    }

    name_set_drain(&set, out);
    if (out->names == NULL) {
        wlog_error("phase=symbols detail=\"cannot allocate symbol list\"");
        goto done;
    }
    wlog_verbose("phase=symbols nsyms=%" PRIu32 " unique_undefined=%zu",
                 view.nsyms, out->count);
    result = WERR_OK;

done:
    name_set_free(&set);
    symtab_view_close(&view);
    if (result != WERR_OK) {
        macho_undefined_free(out);
    }
    return result;
}

/* ------------------------------------------------------------------ */
/* 外部定义符号查询（S04）                                             */
/* ------------------------------------------------------------------ */

static bool symbol_is_defined_external(const uint8_t *entry)
{
    uint8_t type = entry[NLIST_64_TYPE_OFFSET];

    if ((type & N_STAB) != 0) {
        return false;
    }
    return (type & N_TYPE) == N_SECT && (type & N_EXT) != 0;
}

static const char *segment_name_for_address(const wmacho *m, uint64_t address)
{
    size_t i;

    for (i = 0; i < m->nsegments; i++) {
        const wsegment *seg = &m->segments[i];
        uint64_t end;

        if (strcmp(seg->name, WMACHO_PAGEZERO_NAME) == 0 || seg->vmsize == 0) {
            continue;
        }
        if (!util_u64_add(seg->vmaddr, seg->vmsize, &end)) {
            continue;
        }
        if (address >= seg->vmaddr && address < end) {
            return seg->name;
        }
    }
    return NULL;
}

int macho_find_export(const wmacho *m, const char *name, wmacho_symbol *out)
{
    wsymtab_view view;
    char alternate[WMACHO_SYMBOL_NAME_CAP];
    const char *candidates[2];
    size_t candidate_count = 1;
    size_t name_length;
    uint32_t i;
    int result = WERR_INPUT;

    if (m == NULL || name == NULL || out == NULL || name[0] == '\0') {
        wlog_error("phase=call detail=\"empty symbol name\"");
        return WERR_INPUT;
    }
    memset(out, 0, sizeof(*out));

    /*
     * CLI 允许带或不带前导下划线：先按原样找，再按另一种写法找。
     * Mach-O 里导出的 C 符号统一带一个前导 '_'。
     */
    candidates[0] = name;
    name_length = strlen(name);
    if (name[0] == '_' && name_length > 1
        && name_length - 1 < sizeof(alternate)) {
        memcpy(alternate, name + 1, name_length);
        candidates[candidate_count++] = alternate;
    } else if (name[0] != '_' && name_length + 1 < sizeof(alternate)) {
        alternate[0] = '_';
        memcpy(alternate + 1, name, name_length + 1);
        candidates[candidate_count++] = alternate;
    }

    if (symtab_view_open(m, &view) != WERR_OK) {
        return WERR_INPUT;
    }

    for (i = 0; i < view.nsyms; i++) {
        const uint8_t *entry = view.symbols + (size_t)i * NLIST_64_SIZE;
        uint32_t name_offset;
        const char *symbol_name;
        const char *nul;
        size_t length;
        size_t c;
        uint64_t value;
        const char *segment;

        if (!symbol_is_defined_external(entry)) {
            continue;
        }
        name_offset = util_u32le(entry);
        if (name_offset >= view.strsize) {
            wlog_error("phase=symbols index=%" PRIu32
                       " name_offset=%" PRIu32
                       " detail=\"symbol name is outside the string table\"",
                       i, name_offset);
            goto done;
        }
        symbol_name = (const char *)(view.strings + name_offset);
        nul = memchr(symbol_name, '\0', view.strsize - name_offset);
        if (nul == NULL) {
            wlog_error("phase=symbols index=%" PRIu32
                       " detail=\"symbol name is not NUL terminated\"", i);
            goto done;
        }
        length = (size_t)(nul - symbol_name);
        for (c = 0; c < candidate_count; c++) {
            if (strlen(candidates[c]) == length
                && memcmp(candidates[c], symbol_name, length) == 0) {
                break;
            }
        }
        if (c == candidate_count) {
            continue;
        }

        value = util_u64le(entry + NLIST_64_VALUE_OFFSET);
        segment = segment_name_for_address(m, value);
        if (segment == NULL || strcmp(segment, "__TEXT") != 0) {
            wlog_error("phase=symbols symbol=\"%s\" value=0x%" PRIx64
                       " segment=\"%s\""
                       " detail=\"符号地址不在 __TEXT 段内\"",
                       symbol_name, value,
                       segment != NULL ? segment : "none");
            goto done;
        }
        if (length >= sizeof(out->name)) {
            wlog_error("phase=symbols symbol=\"%s\""
                       " detail=\"符号名过长\"", symbol_name);
            goto done;
        }
        memcpy(out->name, symbol_name, length + 1);
        out->value = value;
        out->type = entry[NLIST_64_TYPE_OFFSET];
        out->section = entry[NLIST_64_SECT_OFFSET];
        out->segment = segment;
        wlog_verbose("phase=symbols symbol=\"%s\" value=0x%" PRIx64
                     " segment=%s section=%u",
                     out->name, out->value, out->segment, out->section);
        result = WERR_OK;
        goto done;
    }

    wlog_error("phase=symbols symbol=\"%s\""
               " detail=\"不是 __TEXT 段里的外部定义符号\"", name);

done:
    symtab_view_close(&view);
    if (result != WERR_OK) {
        memset(out, 0, sizeof(*out));
    }
    return result;
}

int macho_find_defined_symbol(const wmacho *m, const char *name,
                              uint64_t *out_value)
{
    wsymtab_view view;
    char alternate[WMACHO_SYMBOL_NAME_CAP];
    const char *candidates[2];
    size_t candidate_count = 1;
    size_t name_length;
    uint32_t i;
    int result = WERR_INPUT;

    if (m == NULL || name == NULL || out_value == NULL || name[0] == '\0') {
        return WERR_INPUT;
    }
    memset(&view, 0, sizeof(view));
    if (symtab_view_open(m, &view) != WERR_OK) {
        return WERR_INPUT;
    }

    candidates[0] = name;
    name_length = strlen(name);
    if (name[0] == '_' && name_length > 1
        && name_length - 1 < sizeof(alternate)) {
        memcpy(alternate, name + 1, name_length);
        candidates[candidate_count++] = alternate;
    } else if (name[0] != '_' && name_length + 1 < sizeof(alternate)) {
        alternate[0] = '_';
        memcpy(alternate + 1, name, name_length + 1);
        candidates[candidate_count++] = alternate;
    }

    for (i = 0; i < view.nsyms; i++) {
        const uint8_t *entry = view.symbols + (size_t)i * NLIST_64_SIZE;
        uint8_t type = entry[NLIST_64_TYPE_OFFSET];
        uint32_t name_offset = util_u32le(entry);
        const char *symbol_name;
        const char *nul;
        size_t length;
        size_t c;
        uint64_t value;

        if ((type & N_STAB) != 0 || (type & N_TYPE) != N_SECT) {
            continue;
        }
        if (name_offset >= view.strsize) {
            continue;
        }
        symbol_name = (const char *)(view.strings + name_offset);
        nul = memchr(symbol_name, '\0', view.strsize - name_offset);
        if (nul == NULL) {
            continue;
        }
        length = (size_t)(nul - symbol_name);
        for (c = 0; c < candidate_count; c++) {
            if (strlen(candidates[c]) == length
                && memcmp(candidates[c], symbol_name, length) == 0) {
                break;
            }
        }
        if (c == candidate_count) {
            continue;
        }
        value = util_u64le(entry + NLIST_64_VALUE_OFFSET);
        if (value == 0) {
            continue;
        }
        *out_value = value;
        result = WERR_OK;
        break;
    }
    symtab_view_close(&view);
    return result;
}

/* ------------------------------------------------------------------ */
/* 定义符号哈希索引（weak_bind 回落用）                                */
/* ------------------------------------------------------------------ */

static uint64_t index_name_hash(const char *name)
{
    uint64_t hash = 1469598103934665603ULL;

    while (*name != '\0') {
        hash ^= (unsigned char)*name++;
        hash *= 1099511628211ULL;
    }
    return hash;
}

void macho_defined_index_free(wdefined_index *index)
{
    if (index == NULL) {
        return;
    }
    free(index->names);
    free(index->values);
    free(index->buckets);
    free(index->strings);
    memset(index, 0, sizeof(*index));
}

int macho_defined_index_build(const wmacho *m, wdefined_index *out)
{
    wsymtab_view view;
    size_t count = 0;
    size_t bucket_count = 64;
    size_t i;

    if (m == NULL || out == NULL) {
        return WERR_INPUT;
    }
    memset(out, 0, sizeof(*out));
    memset(&view, 0, sizeof(view));
    if (symtab_view_open(m, &view) != WERR_OK) {
        return WERR_INPUT;
    }

    for (i = 0; i < view.nsyms; i++) {
        const uint8_t *entry = view.symbols + i * NLIST_64_SIZE;
        uint8_t type = entry[NLIST_64_TYPE_OFFSET];

        if ((type & N_STAB) == 0 && (type & N_TYPE) == N_SECT
            && util_u64le(entry + NLIST_64_VALUE_OFFSET) != 0) {
            count++;
        }
    }
    out->names = calloc(count == 0 ? 1 : count, sizeof(char *));
    out->values = calloc(count == 0 ? 1 : count, sizeof(uint64_t));
    while (bucket_count < count * 2) {
        bucket_count *= 2;
    }
    out->buckets = calloc(bucket_count, sizeof(size_t));
    if (out->names == NULL || out->values == NULL || out->buckets == NULL) {
        macho_defined_index_free(out);
        symtab_view_close(&view);
        return WERR_INPUT;
    }
    out->bucket_count = bucket_count;
    /* 字符串表随后还要用；把所有权从 view 移走。 */
    out->strings = (char *)view.strings;
    view.strings = NULL;

    for (i = 0; i < view.nsyms; i++) {
        const uint8_t *entry = view.symbols + i * NLIST_64_SIZE;
        uint8_t type = entry[NLIST_64_TYPE_OFFSET];
        uint32_t name_offset = util_u32le(entry);
        uint64_t value;
        const char *name;
        size_t slot;

        if ((type & N_STAB) != 0 || (type & N_TYPE) != N_SECT) {
            continue;
        }
        value = util_u64le(entry + NLIST_64_VALUE_OFFSET);
        if (value == 0 || name_offset >= view.strsize) {
            continue;
        }
        name = out->strings + name_offset;
        if (memchr(name, '\0', view.strsize - name_offset) == NULL) {
            continue;
        }
        slot = (size_t)(index_name_hash(name) & (bucket_count - 1));
        while (out->buckets[slot] != 0) {
            size_t index = out->buckets[slot] - 1;

            /* 同名多定义（weak 合并）保留第一个。 */
            if (strcmp(out->names[index], name) == 0) {
                break;
            }
            slot = (slot + 1) & (bucket_count - 1);
        }
        if (out->buckets[slot] != 0) {
            continue;
        }
        out->names[out->count] = (char *)name;
        out->values[out->count] = value;
        out->buckets[slot] = out->count + 1;
        out->count++;
    }
    symtab_view_close(&view);
    return WERR_OK;
}

bool macho_defined_index_find(const wdefined_index *index, const char *name,
                              uint64_t *out_value)
{
    size_t slot;

    if (index == NULL || name == NULL || index->bucket_count == 0
        || index->count == 0) {
        return false;
    }
    slot = (size_t)(index_name_hash(name) & (index->bucket_count - 1));
    for (;;) {
        size_t stored = index->buckets[slot];

        if (stored == 0) {
            return false;
        }
        if (strcmp(index->names[stored - 1], name) == 0) {
            if (out_value != NULL) {
                *out_value = index->values[stored - 1];
            }
            return true;
        }
        slot = (slot + 1) & (index->bucket_count - 1);
    }
}
