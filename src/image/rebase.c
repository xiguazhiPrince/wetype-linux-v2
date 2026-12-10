#include "image/image.h"

#include "common/log.h"
#include "common/util.h"

#include <inttypes.h>
#include <string.h>

#define IMAGE_POINTER_TAG (1ULL << 63)

typedef struct {
    const wimage *image;
    const wmacho *m;
    uint64_t image_base;
    uint64_t image_end;
    wrebase_stats *stats;
} rebase_ctx;

static bool is_pagezero(const wsegment *seg)
{
    return strcmp(seg->name, WMACHO_PAGEZERO_NAME) == 0;
}

static int rebase_visit(void *opaque, uint32_t seg_index, uint64_t seg_offset)
{
    rebase_ctx *ctx = opaque;
    const wsegment *seg;
    uint64_t address;
    uint64_t value;
    uint64_t target;
    const uint8_t *slot;

    if (seg_index >= ctx->m->nsegments) {
        ctx->stats->slots_outside_segment++;
        wlog_error("phase=rebase seg=%" PRIu32 " offset=0x%" PRIx64
                   " detail=\"segment index is outside the image\"",
                   seg_index, seg_offset);
        return 0;
    }
    seg = &ctx->m->segments[seg_index];
    if (is_pagezero(seg) || seg_offset > seg->vmsize
        || seg->vmsize - seg_offset < 8) {
        ctx->stats->slots_outside_segment++;
        wlog_error("phase=rebase segment=%s offset=0x%" PRIx64
                   " vmsize=0x%" PRIx64
                   " detail=\"rebase slot is outside the segment\"",
                   seg->name, seg_offset, seg->vmsize);
        return 0;
    }
    address = seg->vmaddr + seg_offset;
    if (address < ctx->image_base
        || address - ctx->image_base > ctx->image->reservation_size
        || ctx->image->reservation_size - (address - ctx->image_base) < 8) {
        ctx->stats->slots_outside_segment++;
        wlog_error("phase=rebase segment=%s offset=0x%" PRIx64
                   " address=0x%" PRIx64
                   " detail=\"rebase slot is outside the reservation\"",
                   seg->name, seg_offset, address);
        return 0;
    }

    slot = (const uint8_t *)ctx->image->reservation
        + (size_t)(address - ctx->image_base);
    memcpy(&value, slot, sizeof(value));
    ctx->stats->rebases++;
    if (value == 0) {
        ctx->stats->zero_pointers++;
        return 0;
    }

    target = value;
    if ((target & IMAGE_POINTER_TAG) != 0) {
        ctx->stats->tagged_pointers++;
        target &= ~IMAGE_POINTER_TAG;
    }
    if (target < ctx->image_base || target >= ctx->image_end) {
        ctx->stats->targets_outside_image++;
        wlog_error("phase=rebase segment=%s offset=0x%" PRIx64
                   " address=0x%" PRIx64 " target=0x%" PRIx64
                   " detail=\"rebase target is outside the image\"",
                   seg->name, seg_offset, address, value);
    }
    return 0;
}

int image_rebase(const wimage *image, const wmacho *m, wrebase_stats *out)
{
    rebase_ctx ctx;
    int rc;

    if (out == NULL) {
        return WERR_INPUT;
    }
    memset(out, 0, sizeof(*out));
    if (image == NULL || m == NULL || image->reservation == NULL
        || !image->mapped) {
        wlog_error("phase=rebase detail=\"image is not mapped\"");
        return WERR_INPUT;
    }
    memset(&ctx, 0, sizeof(ctx));
    ctx.image = image;
    ctx.m = m;
    ctx.image_base = (uint64_t)(uintptr_t)image->reservation;
    if (!util_u64_add(ctx.image_base, image->reservation_size,
                      &ctx.image_end)) {
        wlog_error("phase=rebase detail=\"image range overflow\"");
        return WERR_INPUT;
    }
    ctx.stats = out;

    rc = macho_walk_rebase(m, rebase_visit, &ctx);
    if (rc != WERR_OK) {
        return rc;
    }
    if (out->slots_outside_segment != 0 || out->targets_outside_image != 0) {
        wlog_error("phase=rebase slots_outside_segment=%" PRIu64
                   " targets_outside_image=%" PRIu64
                   " detail=\"rebase 校验失败\"",
                   out->slots_outside_segment, out->targets_outside_image);
        return WERR_BIND;
    }
    wlog_verbose("phase=rebase rebases=%" PRIu64 " zero=%" PRIu64
                 " tagged=%" PRIu64, out->rebases, out->zero_pointers,
                 out->tagged_pointers);
    return WERR_OK;
}