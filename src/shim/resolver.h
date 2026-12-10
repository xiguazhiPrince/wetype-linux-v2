#ifndef WETYPE_SHIM_RESOLVER_H
#define WETYPE_SHIM_RESOLVER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <setjmp.h>

#include "macho/macho.h"

/*
 * 一个导入符号的解析状态。
 * symbol 是 Mach-O 里的原始名字（带前导下划线与 Darwin 后缀）；
 * lookup 是规范化后的 dlsym 名字；address 为 NULL 表示未命中。
 */
typedef struct {
    char *symbol;
    char *lookup;
    void *address;
    uint64_t trap_addr;
    size_t trap_index;
    int lib;
    bool lib_known;
    /*
     * 前缀 "_" 决定符号的 Mach-O 原名；kind 记录它是宿主垫片里的
     * 数据符号还是函数符号（dlsym 命中的按函数处理）。
     */
    bool shim_data;
    bool shim_hit;
} wresolved_symbol;

typedef struct {
    wresolved_symbol *entries;
    size_t count;
    size_t capacity;
    size_t *buckets; /* 保存 entry 下标 + 1；0 为空 */
    size_t bucket_count;
} wresolver;

void resolver_init(wresolver *resolver);
void resolver_free(wresolver *resolver);

/*
 * 用未定义符号表建立解析器。每个符号立即做一次 dlsym(RTLD_DEFAULT)。
 * 返回 WERR_OK / WERR_INPUT。
 */
int resolver_build(wresolver *resolver, const char *const *names, size_t count);

const wresolved_symbol *resolver_find(const wresolver *resolver,
                                      const char *symbol);

/* 统计：address != NULL 为已解析，其余为进陷阱。 */
size_t resolver_resolved_count(const wresolver *resolver);
size_t resolver_trapped_count(const wresolver *resolver);

/*
 * 规范化：去掉一个前导 '_'；截断第一个 '$' 及其后内容。
 * 结果写入 out（至少 out_size 字节）。返回 false 表示名字为空或过长。
 */
bool resolver_normalize(const char *symbol, char *out, size_t out_size);

/* ------------------------------------------------------------------ */
/* 陷阱桩（S03）                                                       */
/* ------------------------------------------------------------------ */

#define WTRAP_STUB_SIZE 32

typedef struct {
    const char *symbol;
    int lib;
    uint64_t address;
} wtrap_entry;

typedef struct {
    uint8_t *region;
    size_t region_size;
    size_t capacity;
    size_t count;
    wtrap_entry *entries;
    const wmacho *macho;
    bool wx;       /* true 表示桩区当前已是 R|X（或本来就是 RWX） */
    bool writable; /* false 表示 trap_seal 已把桩区改成 R|X */
} wtrap_table;

/*
 * 分配可执行桩区。优先 PROT_READ|PROT_WRITE|PROT_EXEC；失败则先 RW
 * 映射，全部桩写完后由 trap_seal 改成 PROT_READ|PROT_EXEC。
 * 返回 WERR_OK / WERR_BIND。
 */
int trap_init(wtrap_table *table, size_t capacity);

/* 生成一个 32 字节桩并登记符号；成功后 *out_address 是桩入口。 */
int trap_install(wtrap_table *table, const char *symbol, uint64_t *out_address);

/* 全部桩写完后调用；RWX 路径是空操作。返回 WERR_OK / WERR_BIND。 */
int trap_seal(wtrap_table *table);

/* 绑定阶段补全库序号（同一个符号可能出现在多条流里）。 */
void trap_set_lib(wtrap_table *table, size_t index, int lib);

/* 供 trap_dispatch 打印库路径；macho 的生命周期必须覆盖所有桩调用。 */
void trap_set_macho(wtrap_table *table, const wmacho *macho);

void trap_free(wtrap_table *table);

/* 汇编入口：%r10 = 桩下标，跳到 trap_dispatch。 */
void trap_common(void);
void trap_dispatch(uint64_t index) __attribute__((noreturn));

/*
 * 可恢复模式：批量执行 __mod_init_func 时，陷阱桩不能直接 _exit(7)，
 * 而是记录符号并 siglongjmp 回调用循环。恢复模式只应在单线程的 ctor
 * 执行窗口内开启。
 */
void trap_set_recovery(sigjmp_buf *jump);
void trap_clear_recovery(void);
const char *trap_last_symbol(void);

#endif /* WETYPE_SHIM_RESOLVER_H */
