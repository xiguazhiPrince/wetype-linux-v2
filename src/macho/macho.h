#ifndef WETYPE_MACHO_MACHO_H
#define WETYPE_MACHO_MACHO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define WMACHO_MAX_SEGMENTS 32
#define WMACHO_SEGNAME_CAP 17
#define WMACHO_PAGEZERO_NAME "__PAGEZERO"
#define WMACHO_DEFAULT_ARCH "x86_64"
#define WMACHO_MAX_DYLIBS 128
#define WMACHO_DYLIB_NAME_CAP 512
#define WMACHO_MAX_SECTIONS 128

/* 与 CLI 退出码一致。 */
typedef enum {
    WERR_OK = 0,
    WERR_USAGE = 2,
    WERR_INPUT = 3,
    WERR_ARCH = 4,
    WERR_MAP = 5,
    WERR_BIND = 6,
    WERR_TRAP = 7,
    WERR_CALL = 8,   /* 调用官方机器码期间触发了信号 */
    WERR_RESULT = 9  /* 返回值不可用 */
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

/* LC_SEGMENT_64 里的 section_64（只保留本阶段需要的字段）。 */
typedef struct {
    char name[WMACHO_SEGNAME_CAP];
    char segment[WMACHO_SEGNAME_CAP];
    uint64_t addr;
    uint64_t size;
    uint32_t offset; /* 相对切片起点 */
    uint32_t flags;
} wsection;

/* LC_DYLD_INFO / LC_DYLD_INFO_ONLY，偏移均相对切片起点。 */
typedef struct {
    bool present;
    uint32_t rebase_off;
    uint32_t rebase_size;
    uint32_t bind_off;
    uint32_t bind_size;
    uint32_t weak_bind_off;
    uint32_t weak_bind_size;
    uint32_t lazy_bind_off;
    uint32_t lazy_bind_size;
    uint32_t export_off;
    uint32_t export_size;
} wdyld_info;

/* LC_SYMTAB，偏移均相对切片起点。 */
typedef struct {
    bool present;
    uint32_t symoff;
    uint32_t nsyms;
    uint32_t stroff;
    uint32_t strsize;
} wsymtab_info;

/* 未定义（N_UNDF | N_EXT）符号名，已去重；由 macho_undefined_free 释放。 */
typedef struct {
    char **names;
    size_t count;
} wundefined_list;

#define WMACHO_SYMBOL_NAME_CAP 512

/* 外部定义符号（N_SECT | N_EXT）查询结果。 */
typedef struct {
    char name[WMACHO_SYMBOL_NAME_CAP]; /* 字符串表里的原始名字，含前导 '_' */
    uint64_t value;    /* n_value，绝对 vmaddr；slide=0 时可直接作为函数地址 */
    uint8_t type;      /* n_type */
    uint8_t section;   /* n_sect（1 起） */
    const char *segment; /* 所在段名，指向 wmacho->segments[i].name */
} wmacho_symbol;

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
    wsection sections[WMACHO_MAX_SECTIONS];
    size_t nsections;
    wdyld_info dyld_info;
    wsymtab_info symtab;
    /*
     * 按加载命令顺序保存 dylib 路径，下标 0 对应序号 1。
     * bind 指令里的库序号直接映射到这张表。
     */
    char dylibs[WMACHO_MAX_DYLIBS][WMACHO_DYLIB_NAME_CAP];
    size_t ndylibs;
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

/*
 * 读取 LC_SYMTAB 中的未定义外部符号，按符号名去重。
 * 返回 WERR_OK / WERR_INPUT。
 */
int macho_read_undefined(const wmacho *m, wundefined_list *out);
void macho_undefined_free(wundefined_list *list);

/*
 * 在 LC_SYMTAB 中查找外部定义符号，名字允许带或不带前导 '_'。
 * 只接受 N_SECT 且 N_EXT 的符号，且 n_value 必须落在 __TEXT 段内。
 * 返回 WERR_OK / WERR_INPUT（未找到、地址越出 __TEXT 或符号表损坏）。
 */
int macho_find_export(const wmacho *m, const char *name, wmacho_symbol *out);

/*
 * 在 LC_SYMTAB 里找本映像的任一定义符号（N_SECT，外部或本地都接受），
 * 返回 n_value。给 weak_bind 的“弱定义回落到自身”语义用：dyld 的
 * BIND_SPECIAL_DYLIB_WEAK_LOOKUP 会搜索所有已加载映像（含主程序自己），
 * 因此本映像里已有的 weak_definition 应当绑到它自己的地址，而不是写 0。
 */
int macho_find_defined_symbol(const wmacho *m, const char *name,
                              uint64_t *out_value);

/*
 * 本映像定义符号（N_SECT，外部 + 本地）的名字索引。weak_bind 的回落
 * 需要按名字查很多次，逐个调 macho_find_defined_symbol 会把符号表重读
 * 上千遍；这里一次读入、建哈希，查找 O(1)。
 */
typedef struct {
    char **names;      /* 指向 strings 内部 */
    uint64_t *values;
    size_t count;
    size_t *buckets;   /* 下标 + 1；0 为空 */
    size_t bucket_count;
    char *strings;     /* 持有符号字符串表 */
} wdefined_index;

int macho_defined_index_build(const wmacho *m, wdefined_index *out);
bool macho_defined_index_find(const wdefined_index *index, const char *name,
                              uint64_t *out_value);
void macho_defined_index_free(wdefined_index *index);

/*
 * 在 LC_DYLD_INFO 的 export trie 里查找导出符号，返回它的绝对地址
 * （__TEXT.vmaddr + trie 里的 vmoff；本映像 slide=0）。
 *
 * 名字可以带或不带前导 '_'：trie 里存的是 C 名（不带下划线）。
 * 返回 WERR_OK / WERR_INPUT（trie 不存在、损坏或没有该符号）。
 */
int macho_find_export_trie(const wmacho *m, const char *name,
                           uint64_t *out_value);

/*
 * 按 (段名, 节名) 查 section 的 vmaddr 与 size（例如
 * "__DATA_CONST"/"__mod_init_func"）。返回 WERR_OK / WERR_INPUT。
 */
int macho_find_section(const wmacho *m, const char *segment,
                       const char *section, uint64_t *out_addr,
                       uint64_t *out_size, uint32_t *out_offset);

/* dyld info 指令流种类。 */
enum {
    WMACHO_BIND_BIND = 0,
    WMACHO_BIND_WEAK = 1,
    WMACHO_BIND_LAZY = 2
};

/*
 * rebase 指令流回调。seg_index 是加载命令里的段下标（含 __PAGEZERO），
 * seg_offset 是相对段起点的偏移。返回 0 继续，非 0 中止并作为 walk 结果。
 */
typedef int (*wmacho_rebase_cb)(void *ctx, uint32_t seg_index,
                                uint64_t seg_offset);

/*
 * bind 指令流回调。dylib_ordinal：正数表示 dylib 序号，0 表示自身，
 * -1/-2/-3 为 BIND_SPECIAL_DYLIB_*。weak_bind 流未显式设置序号时用 -3。
 * symbol 指向指令流内部，仅在回调期间有效。
 */
typedef int (*wmacho_bind_cb)(void *ctx, int stream, uint32_t seg_index,
                              uint64_t seg_offset, int dylib_ordinal,
                              const char *symbol, uint32_t flags,
                              int bind_type, int64_t addend);

/*
 * 走完 rebase 或某一条 bind 指令流。lazy_bind 由多个 DONE 分隔，
 * 内部循环到流末尾；其余流遇到 DONE 结束。
 * 返回 WERR_OK / WERR_BIND / WERR_INPUT。
 */
int macho_walk_rebase(const wmacho *m, wmacho_rebase_cb cb, void *ctx);
int macho_walk_bind(const wmacho *m, int stream, wmacho_bind_cb cb, void *ctx);

#endif /* WETYPE_MACHO_MACHO_H */
