#ifndef WETYPE_ENGINE_REQUIRED_H
#define WETYPE_ENGINE_REQUIRED_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint64_t address;
    const char *name;
} wengine_required_ctor;

extern const wengine_required_ctor g_core_ctors[];
extern const size_t g_core_ctor_count;

/* 容错执行核心 TU 的静态构造器：单个失败只记日志，不中断。 */
void wengine_run_core_initializers(void);

#endif
