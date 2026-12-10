#include "shim/resolver.h"

#include "common/log.h"
#include "macho/macho.h"
#include "shim/data.h"

#include <dlfcn.h>
#include <errno.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

static uint64_t symbol_hash(const char *name)
{
    uint64_t hash = 1469598103934665603ULL;

    while (*name != '\0') {
        hash ^= (unsigned char)*name++;
        hash *= 1099511628211ULL;
    }
    return hash;
}

static bool is_power_of_two(size_t value)
{
    return value != 0 && (value & (value - 1)) == 0;
}

void resolver_init(wresolver *resolver)
{
    if (resolver != NULL) {
        memset(resolver, 0, sizeof(*resolver));
    }
}

void resolver_free(wresolver *resolver)
{
    size_t i;

    if (resolver == NULL) {
        return;
    }
    for (i = 0; i < resolver->count; i++) {
        free(resolver->entries[i].symbol);
        free(resolver->entries[i].lookup);
    }
    free(resolver->entries);
    free(resolver->buckets);
    memset(resolver, 0, sizeof(*resolver));
}

bool resolver_normalize(const char *symbol, char *out, size_t out_size)
{
    size_t length = 0;

    if (symbol == NULL || out == NULL || out_size == 0) {
        return false;
    }
    if (symbol[0] == '_') {
        symbol++;
    }
    while (*symbol != '\0' && *symbol != '$') {
        if (length + 1 >= out_size) {
            return false;
        }
        out[length++] = *symbol++;
    }
    out[length] = '\0';
    return length != 0;
}

static int resolver_rehash(wresolver *resolver, size_t bucket_count)
{
    size_t *buckets;
    size_t i;

    if (!is_power_of_two(bucket_count)) {
        return -1;
    }
    buckets = calloc(bucket_count, sizeof(size_t));
    if (buckets == NULL) {
        return -1;
    }
    for (i = 0; i < resolver->count; i++) {
        size_t slot = (size_t)(symbol_hash(resolver->entries[i].symbol)
                               & (uint64_t)(bucket_count - 1));

        while (buckets[slot] != 0) {
            slot = (slot + 1) & (bucket_count - 1);
        }
        buckets[slot] = i + 1;
    }
    free(resolver->buckets);
    resolver->buckets = buckets;
    resolver->bucket_count = bucket_count;
    return 0;
}

static int resolver_index(const wresolver *resolver, const char *symbol)
{
    size_t slot;

    if (resolver->bucket_count == 0) {
        return -1;
    }
    slot = (size_t)(symbol_hash(symbol)
                    & (uint64_t)(resolver->bucket_count - 1));
    for (;;) {
        size_t index = resolver->buckets[slot];

        if (index == 0) {
            return -1;
        }
        if (strcmp(resolver->entries[index - 1].symbol, symbol) == 0) {
            return (int)(index - 1);
        }
        slot = (slot + 1) & (resolver->bucket_count - 1);
    }
}

static int resolver_insert(wresolver *resolver, size_t index)
{
    size_t slot;

    if ((resolver->count + 1) * 10 >= resolver->bucket_count * 7) {
        size_t next = resolver->bucket_count * 2;

        if (next < resolver->bucket_count) {
            errno = EOVERFLOW;
            return -1;
        }
        if (resolver_rehash(resolver, next) != 0) {
            return -1;
        }
    }
    if (resolver_index(resolver, resolver->entries[index].symbol)
        == (int)index) {
        return 0;
    }
    slot = (size_t)(symbol_hash(resolver->entries[index].symbol)
                    & (uint64_t)(resolver->bucket_count - 1));
    while (resolver->buckets[slot] != 0) {
        slot = (slot + 1) & (resolver->bucket_count - 1);
    }
    resolver->buckets[slot] = index + 1;
    return 0;
}

static char *strip_darwin_prefix(const char *symbol)
{
    const char *start = symbol;
    const char *dollar;
    size_t length;
    char *out;

    if (start[0] == '_') {
        start++;
    }
    dollar = strchr(start, '$');
    length = (dollar != NULL) ? (size_t)(dollar - start) : strlen(start);
    out = malloc(length + 1);
    if (out == NULL) {
        return NULL;
    }
    memcpy(out, start, length);
    out[length] = '\0';
    return out;
}

int resolver_build(wresolver *resolver, const char *const *names, size_t count)
{
    size_t bucket_count = 64;
    size_t i;

    if (resolver == NULL || (count != 0 && names == NULL)) {
        return WERR_INPUT;
    }
    resolver_init(resolver);
    while (bucket_count < count * 2) {
        bucket_count *= 2;
    }
    resolver->entries = calloc(count == 0 ? 1 : count,
                               sizeof(wresolved_symbol));
    resolver->buckets = calloc(bucket_count, sizeof(size_t));
    if (resolver->entries == NULL || resolver->buckets == NULL) {
        wlog_error("phase=resolver detail=\"cannot allocate symbol table\"");
        resolver_free(resolver);
        return WERR_INPUT;
    }
    resolver->capacity = count;
    resolver->bucket_count = bucket_count;

    for (i = 0; i < count; i++) {
        wresolved_symbol *entry = &resolver->entries[i];
        wshim_kind kind = WSHIM_KIND_FUNCTION;
        const char *source = "unresolved";

        entry->symbol = strdup(names[i]);
        entry->lookup = strip_darwin_prefix(names[i]);
        if (entry->symbol == NULL || entry->lookup == NULL) {
            wlog_error("phase=resolver index=%zu detail=\"cannot allocate name\"",
                       i);
            resolver_free(resolver);
            return WERR_INPUT;
        }
        /*
         * 先查宿主垫片：数据符号必须解析成变量地址，绝不能落到 dlsym 的
         * 函数入口或陷阱桩，否则官方代码解引用时拿到的是代码字节。
         */
        if (shim_lookup(entry->symbol, &entry->address, &kind)) {
            entry->shim_hit = true;
            entry->shim_data = (kind == WSHIM_KIND_DATA);
            source = (kind == WSHIM_KIND_DATA) ? "shim-data"
                                               : "shim-function";
        } else if (entry->lookup[0] != '\0') {
            entry->address = dlsym(RTLD_DEFAULT, entry->lookup);
            if (entry->address != NULL) {
                source = "dlsym";
            }
        }
        entry->lib = 0;
        entry->lib_known = false;
        entry->trap_addr = 0;
        entry->trap_index = 0;
        resolver->count = i + 1;
        if (resolver_insert(resolver, i) != 0) {
            wlog_error("phase=resolver index=%zu detail=\"cannot index name\"",
                       i);
            resolver_free(resolver);
            return WERR_INPUT;
        }
        wlog_verbose("phase=resolver symbol=\"%s\" lookup=\"%s\""
                     " source=%s kind=%s address=0x%" PRIxPTR,
                     entry->symbol, entry->lookup, source,
                     entry->shim_data ? "data" : "function",
                     (uintptr_t)entry->address);
    }
    wlog_verbose("phase=resolver unique=%zu resolved=%zu trapped=%zu",
                 resolver->count, resolver_resolved_count(resolver),
                 resolver_trapped_count(resolver));
    return WERR_OK;
}

const wresolved_symbol *resolver_find(const wresolver *resolver,
                                      const char *symbol)
{
    int index;

    if (resolver == NULL || symbol == NULL) {
        return NULL;
    }
    index = resolver_index(resolver, symbol);
    if (index < 0) {
        return NULL;
    }
    return &resolver->entries[index];
}

size_t resolver_resolved_count(const wresolver *resolver)
{
    size_t i;
    size_t count = 0;

    if (resolver == NULL) {
        return 0;
    }
    for (i = 0; i < resolver->count; i++) {
        if (resolver->entries[i].address != NULL) {
            count++;
        }
    }
    return count;
}

size_t resolver_trapped_count(const wresolver *resolver)
{
    size_t i;
    size_t count = 0;

    if (resolver == NULL) {
        return 0;
    }
    for (i = 0; i < resolver->count; i++) {
        if (resolver->entries[i].address == NULL) {
            count++;
        }
    }
    return count;
}
