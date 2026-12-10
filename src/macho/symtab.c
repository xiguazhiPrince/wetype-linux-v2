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

int macho_read_undefined(const wmacho *m, wundefined_list *out)
{
    uint8_t *symbols = NULL;
    uint8_t *strings = NULL;
    uint64_t symbols_size;
    uint64_t symbols_offset;
    uint64_t strings_offset;
    uint32_t i;
    wname_set set;
    int result = WERR_INPUT;

    if (out == NULL) {
        return WERR_INPUT;
    }
    memset(out, 0, sizeof(*out));
    memset(&set, 0, sizeof(set));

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

    symbols = util_read_alloc(m->fd, symbols_offset, symbols_size);
    strings = util_read_alloc(m->fd, strings_offset, m->symtab.strsize);
    if (symbols == NULL || strings == NULL) {
        int saved = errno;

        wlog_error("phase=symbols errno=%d detail=\"%s\"",
                   saved, strerror(saved));
        goto done;
    }
    if (!name_set_init(&set, 8192)) {
        int saved = errno;

        wlog_error("phase=symbols errno=%d detail=\"%s\"",
                   saved, strerror(saved));
        goto done;
    }

    for (i = 0; i < m->symtab.nsyms; i++) {
        const uint8_t *entry = symbols + (size_t)i * NLIST_64_SIZE;
        uint32_t name_offset;
        const char *name;
        const char *nul;
        size_t length;
        char *copy;

        if (!symbol_is_undefined(entry)) {
            continue;
        }
        name_offset = util_u32le(entry);
        if (name_offset >= m->symtab.strsize) {
            wlog_error("phase=symbols index=%" PRIu32
                       " name_offset=%" PRIu32
                       " detail=\"symbol name is outside the string table\"",
                       i, name_offset);
            goto done;
        }
        name = (const char *)(strings + name_offset);
        nul = memchr(name, '\0', m->symtab.strsize - name_offset);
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
                 m->symtab.nsyms, out->count);
    result = WERR_OK;

done:
    name_set_free(&set);
    free(symbols);
    free(strings);
    if (result != WERR_OK) {
        macho_undefined_free(out);
    }
    return result;
}
