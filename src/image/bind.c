#include "image/image.h"

#include "common/log.h"
#include "common/util.h"
#include "shim/data.h"

#include <errno.h>
#include <dlfcn.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

#define TARGET_RESOLVED 0
#define TARGET_TRAP 1
#define TARGET_ZERO 2

typedef struct {
    const wimage *image;
    const wmacho *m;
    wresolver *resolver;
    wtrap_table *traps;
    wbind_stats *stats;
    uint64_t image_base;
    uint64_t image_end;
    int walk_error;
    wdefined_index weak_index;
    bool weak_index_ready;
    bool weak_index_failed;
    bool keep_records;
} bind_ctx;

static bool is_pagezero(const wsegment *seg)
{
    return strcmp(seg->name, WMACHO_PAGEZERO_NAME) == 0;
}

static uint64_t *kind_counter(wbind_stats *stats, int stream)
{
    switch (stream) {
    case WMACHO_BIND_BIND:
        return &stats->binds;
    case WMACHO_BIND_WEAK:
        return &stats->weak_binds;
    default:
        return &stats->lazy_binds;
    }
}

static int append_record(wbind_stats *stats, uint64_t address,
                         const char *symbol, int lib, int kind,
                         int target_kind, uint64_t target)
{
    wbind_record *record;
    char *copy;

    if (stats->count == stats->capacity) {
        size_t next = (stats->capacity == 0) ? 16384 : stats->capacity * 2;
        wbind_record *grown;

        if (next < stats->capacity
            || next > SIZE_MAX / sizeof(wbind_record)) {
            errno = EOVERFLOW;
            return -1;
        }
        grown = realloc(stats->records, next * sizeof(wbind_record));
        if (grown == NULL) {
            return -1;
        }
        stats->records = grown;
        stats->capacity = next;
    }
    copy = strdup(symbol);
    if (copy == NULL) {
        return -1;
    }
    record = &stats->records[stats->count++];
    record->addr = address;
    record->symbol = copy;
    record->lib = lib;
    record->kind = (uint8_t)kind;
    record->target_kind = (uint8_t)target_kind;
    record->target = target;
    return 0;
}

/*
 * weak_bind 的 WEAK_LOOKUP 流里，很多符号根本不在 LC_SYMTAB 的未定义表
 * （例如 libc++ 的 typeinfo 名字、静态库里被 weak_definition 合并的 RTTI）。
 * dyld 对它们的语义是“搜索所有已加载映像”：先主程序自己，再其他映像；
 * 都找不到才写 0。按这个顺序回落。
 */
static bool resolve_weak_fallback(bind_ctx *ctx, const char *symbol,
                                  int64_t addend, uint64_t *out)
{
    uint64_t in_image = 0;
    void *host = NULL;
    char lookup[WMACHO_SYMBOL_NAME_CAP];

    if (!ctx->weak_index_ready && !ctx->weak_index_failed) {
        if (macho_defined_index_build(ctx->m, &ctx->weak_index) == WERR_OK) {
            ctx->weak_index_ready = true;
        } else {
            ctx->weak_index_failed = true;
        }
    }
    if (ctx->weak_index_ready
        && macho_defined_index_find(&ctx->weak_index, symbol, &in_image)) {
        *out = in_image + (uint64_t)addend;
        return true;
    }
    if (shim_weak_lookup(symbol, &host)) {
        *out = (uint64_t)(uintptr_t)host + (uint64_t)addend;
        return true;
    }
    if (resolver_normalize(symbol, lookup, sizeof(lookup))
        && lookup[0] != '\0') {
        host = dlsym(RTLD_DEFAULT, lookup);
        if (host != NULL) {
            *out = (uint64_t)(uintptr_t)host + (uint64_t)addend;
            return true;
        }
    }
    return false;
}

static int bind_visit(void *opaque, int stream, uint32_t seg_index,
                      uint64_t seg_offset, int dylib_ordinal,
                      const char *symbol, uint32_t flags, int bind_type,
                      int64_t addend)
{
    bind_ctx *ctx = opaque;
    wbind_stats *stats = ctx->stats;
    const wresolved_symbol *entry;
    const wsegment *seg = NULL;
    uint64_t address = 0;
    uint64_t target = 0;
    int target_kind = TARGET_ZERO;
    bool in_segment = false;
    bool writable = false;
    bool in_reservation = false;
    int rc;

    (void)flags;
    (void)bind_type;

    (*kind_counter(stats, stream))++;

    if (seg_index < ctx->m->nsegments) {
        seg = &ctx->m->segments[seg_index];
        if (!is_pagezero(seg) && seg_offset <= seg->vmsize
            && seg->vmsize - seg_offset >= 8) {
            in_segment = true;
            writable = (seg->initprot & 2u) != 0;
        }
    }
    address = (seg != NULL) ? seg->vmaddr + seg_offset : 0;
    if (seg != NULL && !is_pagezero(seg) && address >= ctx->image_base
        && address - ctx->image_base <= ctx->image->reservation_size
        && ctx->image->reservation_size - (address - ctx->image_base) >= 8) {
        in_reservation = true;
    }

    if (!in_segment || !writable) {
        if (in_reservation) {
            /*
             * ld64 对少数死符号会留下负偏移/只读段的墓碑槽位（本映像 8 个）。
             * 它们仍在映射区里，但不可写；跳过而不是伪造一次越界写。
             */
            stats->skipped_slots++;
            wlog_verbose("phase=bind stream=%d segment=%s offset=0x%" PRIx64
                         " symbol=\"%s\" status=skipped"
                         " detail=\"tombstone or read-only slot\"",
                         stream,
                         (seg != NULL) ? seg->name : "?",
                         seg_offset, symbol);
        } else {
            stats->write_outside_image++;
            wlog_error("phase=bind stream=%d segment=%s offset=0x%" PRIx64
                       " symbol=\"%s\" detail=\"写入地址不在已映射段内\"",
                       stream,
                       (seg != NULL) ? seg->name : "?",
                       seg_offset, symbol);
        }
        return 0;
    }

    entry = resolver_find(ctx->resolver, symbol);
    if (entry != NULL && !entry->lib_known && dylib_ordinal > 0) {
        wresolved_symbol *mutable_entry = (wresolved_symbol *)entry;

        mutable_entry->lib = dylib_ordinal;
        mutable_entry->lib_known = true;
        if (entry->trap_addr != 0) {
            trap_set_lib(ctx->traps, entry->trap_index, dylib_ordinal);
        }
    }

    if (stream == WMACHO_BIND_WEAK) {
        if (entry != NULL && entry->address != NULL) {
            target = (uint64_t)(uintptr_t)entry->address
                + (uint64_t)addend;
            target_kind = TARGET_RESOLVED;
            stats->resolved_slots++;
        } else if (entry != NULL && entry->trap_addr != 0) {
            /*
             * weak 未命中时 dyld 会写 0（弱符号允许缺失）。但本映像里
             * __Znwm/__Znam/__ZdaPv 这类符号同时出现在 bind 与 weak_bind
             * 流里：先绑好的陷阱桩会被后跑的 weak 覆盖成 0，调用时直接
             * 跳到地址 0，既没有符号名也没有诊断。保留陷阱桩可以让下一次
             * 调用精确报出缺失符号。
             */
            target = entry->trap_addr;
            target_kind = TARGET_TRAP;
            stats->trap_slots++;
            wlog_warn("phase=bind stream=weak symbol=\"%s\""
                      " status=unresolved"
                      " detail=\"保留陷阱桩而不是写 0\"", symbol);
        } else if (resolve_weak_fallback(ctx, symbol, addend, &target)) {
            /*
             * 不在未定义符号表里的 weak_bind（dyld 的 WEAK_LOOKUP 流）。
             * dyld 会搜索所有已加载映像，包括主程序自己；这里按同样顺序
             * 尝试：本映像 weak 定义 → 宿主 typeinfo 名字合成 → dlsym。
             */
            target_kind = TARGET_RESOLVED;
            stats->resolved_slots++;
            wlog_verbose("phase=bind stream=weak symbol=\"%s\""
                         " status=resolved target=0x%" PRIx64
                         " source=weak-fallback", symbol, target);
        } else {
            target = 0;
            target_kind = TARGET_ZERO;
            stats->zero_slots++;
        }
    } else {
        if (entry != NULL && entry->address != NULL) {
            target = (uint64_t)(uintptr_t)entry->address
                + (uint64_t)addend;
            target_kind = TARGET_RESOLVED;
            stats->resolved_slots++;
        } else if (entry != NULL && entry->trap_addr != 0) {
            target = entry->trap_addr;
            target_kind = TARGET_TRAP;
            stats->trap_slots++;
        } else {
            wlog_error("phase=bind symbol=\"%s\""
                       " detail=\"符号不在未定义符号表中，无法生成陷阱\"",
                       symbol);
            return WERR_BIND;
        }
    }

    memcpy((uint8_t *)ctx->image->reservation
           + (size_t)(address - ctx->image_base),
           &target, sizeof(target));

    rc = ctx->keep_records
             ? append_record(stats, address, symbol, dylib_ordinal,
                             stream == WMACHO_BIND_WEAK ? 1
                             : (stream == WMACHO_BIND_LAZY ? 2 : 0),
                             target_kind, target)
             : 0;
    if (rc != 0) {
        wlog_error("phase=bind errno=%d detail=\"%s\"",
                   errno, strerror(errno));
        return WERR_BIND;
    }
    return 0;
}

int image_bind_all(const wimage *image, const wmacho *m,
                   wresolver *resolver, wtrap_table *traps,
                   bool keep_records, wbind_stats *out)
{
    bind_ctx ctx;
    int stream;
    int rc;

    if (out == NULL) {
        return WERR_INPUT;
    }
    memset(out, 0, sizeof(*out));
    if (image == NULL || m == NULL || resolver == NULL || traps == NULL
        || image->reservation == NULL || !image->mapped) {
        wlog_error("phase=bind detail=\"image/resolver/trap table is invalid\"");
        return WERR_INPUT;
    }
    memset(&ctx, 0, sizeof(ctx));
    ctx.image = image;
    ctx.m = m;
    ctx.resolver = resolver;
    ctx.traps = traps;
    ctx.stats = out;
    ctx.keep_records = keep_records;
    ctx.image_base = (uint64_t)(uintptr_t)image->reservation;
    if (!util_u64_add(ctx.image_base, image->reservation_size,
                      &ctx.image_end)) {
        wlog_error("phase=bind detail=\"image range overflow\"");
        return WERR_INPUT;
    }

    for (stream = WMACHO_BIND_BIND; stream <= WMACHO_BIND_LAZY; stream++) {
        rc = macho_walk_bind(m, stream, bind_visit, &ctx);
        if (rc != WERR_OK) {
            macho_defined_index_free(&ctx.weak_index);
            image_bind_stats_free(out);
            return rc;
        }
    }
    macho_defined_index_free(&ctx.weak_index);
    if (out->write_outside_image != 0) {
        wlog_error("phase=bind write_outside_image=%" PRIu64
                   " detail=\"存在越界绑定写入\"",
                   out->write_outside_image);
        return WERR_BIND;
    }
    wlog_verbose("phase=bind binds=%" PRIu64 " weak=%" PRIu64
                 " lazy=%" PRIu64 " resolved_slots=%" PRIu64
                 " trap_slots=%" PRIu64 " zero_slots=%" PRIu64
                 " skipped=%" PRIu64,
                 out->binds, out->weak_binds, out->lazy_binds,
                 out->resolved_slots, out->trap_slots, out->zero_slots,
                 out->skipped_slots);
    return WERR_OK;
}

void image_bind_stats_free(wbind_stats *stats)
{
    size_t i;

    if (stats == NULL) {
        return;
    }
    for (i = 0; i < stats->count; i++) {
        free((char *)stats->records[i].symbol);
    }
    free(stats->records);
    memset(stats, 0, sizeof(*stats));
}
