#ifndef WETYPE_MACHO_MACHO_H
#define WETYPE_MACHO_MACHO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define WMACHO_MAX_SEGMENTS 32
#define WMACHO_SEGNAME_CAP 17
#define WMACHO_PAGEZERO_NAME "__PAGEZERO"
#define WMACHO_DEFAULT_ARCH "x86_64"

/* 与 CLI 退出码一致。 */
typedef enum {
    WERR_OK = 0,
    WERR_USAGE = 2,
    WERR_INPUT = 3,
    WERR_ARCH = 4,
    WERR_MAP = 5
} werr;

typedef struct {
    char name[WMACHO_SEGNAME_CAP];
    uint64_t vmaddr;
    uint64_t vmsize;
    uint64_t fileoff;
    uint64_t filesize;
    uint32_t initprot;
    uint32_t maxprot;
    uint32_t nsects;
} wsegment;

typedef struct {
    int fd;
    char path[4096];
    uint64_t file_size;
    uint64_t slice_offset; /* 切片在文件中的绝对偏移 */
    uint64_t slice_size;
    uint32_t cputype;
    uint32_t cpusubtype;
    uint32_t filetype;
    uint32_t nfat_arch;
    bool is_fat;
    wsegment segments[WMACHO_MAX_SEGMENTS];
    size_t nsegments;
    uint64_t base; /* __TEXT.vmaddr */
    const char *arch_name;
} wmacho;

bool macho_arch_cputype(const char *arch, uint32_t *cputype);
const char *macho_cpu_name(uint32_t cputype);

/*
 * 打开 .app 目录下的主程序或任意 Mach-O 文件，选择 arch 切片，
 * 解析 mach_header_64 与全部 LC_SEGMENT_64。返回 werr。
 * 失败时 fd 已关闭，但 out 仍可安全传给 macho_close()。
 */
int macho_open(const char *path, const char *arch, wmacho *out);
void macho_close(wmacho *out);

/*
 * 解析切片范围内的 thin 64 位小端 Mach-O，填充段表与 base。
 * 由 fat.c 调用；不负责架构匹配。
 */
int macho_parse_thin_slice(wmacho *m, uint64_t slice_offset, uint64_t slice_size);

#endif /* WETYPE_MACHO_MACHO_H */
