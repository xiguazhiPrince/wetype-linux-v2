#ifndef WETYPE_IMAGE_IMAGE_H
#define WETYPE_IMAGE_IMAGE_H

#include <stdbool.h>
#include <stdint.h>

#include "macho/macho.h"
#include "shim/resolver.h"

typedef struct {
    void *reservation;       /* mmap 预留区起点，未映射时为 NULL */
    uint64_t reservation_size;
    bool mapped;             /* 所有非 PAGEZERO 段已按 initprot 设置 */
    bool maps_verified;      /* /proc/self/maps 逐段校验通过 */
    /*
     * S13：第 i 位为 1 表示 segments[i] 的文件内容来自 MAP_PRIVATE
     * 文件映射（而不是 pread 到匿名页）。只有文件映射的段才能安全地
     * madvise(MADV_DONTNEED) 丢页——匿名页丢掉会读到 0。
     */
    uint64_t file_backed_mask;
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

/*
 * S13：对名为 name 的段做 madvise(MADV_DONTNEED)，把文件映射的页从
 * 进程 RSS 里丢掉；后续访问会重新从文件缺页读入，语义不变。
 * 该段不是文件映射时不做任何事（返回 false）。
 */
bool image_advise_dontneed(const wimage *image, const wmacho *m,
                           const char *name);

/* 释放预留区。返回 true 表示没有待释放区间或 munmap 成功。 */
bool image_unmap(wimage *image);

/* 把 VM_PROT_* 位转成 "r-x"/"rw-"/"r--" 形式，out 至少 4 字节。 */
const char *image_prot_string(uint32_t initprot, char out[4]);

/* S03：rebase 统计。 */
typedef struct {
    uint64_t rebases;              /* 走过的 rebase 槽位总数 */
    uint64_t zero_pointers;        /* 原值为 0，跳过 */
    uint64_t tagged_pointers;      /* 最高位带标记（掩掉后仍在映像内） */
    uint64_t targets_outside_image;/* 高 63 位地址落在保留区之外 */
    uint64_t slots_outside_segment;/* 槽位本身越出所属段 */
} wrebase_stats;

/*
 * 应用 rebase：slide=0，只校验不修改。回调把每个槽位读出的指针
 * 与 [base, base+reservation_size) 比较；最高位是 ld64 的标记位，
 * 校验时先掩掉。
 * 返回 WERR_OK / WERR_BIND。
 */
int image_rebase(const wimage *image, const wmacho *m,
                 wrebase_stats *out);

/* 绑定明细，供 --dump-binds 使用。 */
typedef struct {
    uint64_t addr;
    const char *symbol;
    int lib;
    uint8_t kind;        /* 0=bind, 1=weak, 2=lazy */
    uint8_t target_kind; /* 0=resolved, 1=trap, 2=zero */
    uint64_t target;
} wbind_record;

typedef struct {
    wbind_record *records;
    size_t count;
    size_t capacity;
    uint64_t binds;
    uint64_t weak_binds;
    uint64_t lazy_binds;
    uint64_t write_outside_image;
    uint64_t skipped_slots;   /* 段内但不可写/负偏移的墓碑槽位 */
    uint64_t resolved_slots;
    uint64_t trap_slots;
    uint64_t zero_slots;
} wbind_stats;

/*
 * 按 bind → weak_bind → lazy_bind 的顺序急切绑定全部槽位。
 * 每个槽位写入前校验目标段与范围；越界计入 write_outside_image。
 *
 * keep_records：是否保留每个槽位的明细（符号名 strdup）。只有
 * `wetype bind --dump-binds` 需要；常驻宿主/type 路径关掉它，省约
 * 2~3 MB 内存和 8~10 ms 启动时间（S13 实测）。
 * 返回 WERR_OK / WERR_BIND。
 */
int image_bind_all(const wimage *image, const wmacho *m,
                   wresolver *resolver, wtrap_table *traps,
                   bool keep_records, wbind_stats *out);
void image_bind_stats_free(wbind_stats *stats);

#endif /* WETYPE_IMAGE_IMAGE_H */
