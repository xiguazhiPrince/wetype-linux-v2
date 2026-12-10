#ifndef WETYPE_IMAGE_IMAGE_H
#define WETYPE_IMAGE_IMAGE_H

#include <stdbool.h>
#include <stdint.h>

#include "macho/macho.h"

typedef struct {
    void *reservation;       /* mmap 预留区起点，未映射时为 NULL */
    uint64_t reservation_size;
    bool mapped;             /* 所有非 PAGEZERO 段已按 initprot 设置 */
    bool maps_verified;      /* /proc/self/maps 逐段校验通过 */
} wimage;

void image_init(wimage *image);

/*
 * 预留 [base, max(segment end)) 并逐段 pread + mprotect。
 * 返回 WERR_OK / WERR_INPUT / WERR_MAP。
 */
int image_map(wimage *image, const wmacho *m);

/*
 * 读取 /proc/self/maps，逐页校验每个非 PAGEZERO 段的地址范围与权限。
 * 返回 WERR_OK / WERR_MAP。
 */
int image_verify(wimage *image, const wmacho *m);

/* 释放预留区。返回 true 表示没有待释放区间或 munmap 成功。 */
bool image_unmap(wimage *image);

/* 把 VM_PROT_* 位转成 "r-x"/"rw-"/"r--" 形式，out 至少 4 字节。 */
const char *image_prot_string(uint32_t initprot, char out[4]);

#endif /* WETYPE_IMAGE_IMAGE_H */
