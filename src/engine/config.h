#ifndef WETYPE_ENGINE_CONFIG_H
#define WETYPE_ENGINE_CONFIG_H

#include <stddef.h>
#include <stdint.h>

/*
 * wxime_initialize(config) 的配置结构体。
 *
 * 布局来自对官方调用点 0x1002b5260..0x1002b5e50 的反汇编：官方在栈上
 * `rbp-0x100 .. rbp-0x00`（0xd0 字节）构造它，最后 `lea -0x100(%rbp),%rdi`
 * 传进来。下表只保留能被反汇编或日志字符串证实的字段名，其余用偏移命名，
 * 不做臆测；完整推导见 docs/05-init.md。
 *
 * 已验证被 initialize 读取的字段：
 *   0x018 engine_path   const char*，官方用 std::filesystem 检查/创建目录
 *   0x029 safe_mode     bool，日志 "safe mode"
 *   0x038 device_pref   int，日志 "device pref"
 *   0x03c test_mode     bool，日志 "test mode"
 *   0x088 object_88     由 initialize 交给 unique_ptr<CallStack> 析构
 *   0x0b8 wevis_cpu     float，日志 "wevis_device_score cpu"
 *   0x0bc wevis_gpu     float，日志 "wevis_device_score gpu"
 */
typedef struct {
    void *context;              /* 0x000 未知；官方默认值随环境变化 */
    uint8_t flag_08;            /* 0x008 */
    uint8_t reserved_009[7];

    uint64_t value_10;          /* 0x010 */
    const char *engine_path;    /* 0x018 引擎资源/数据目录，必须可读 */
    uint64_t value_20;          /* 0x020 */
    uint8_t flag_28;            /* 0x028 */
    uint8_t safe_mode;          /* 0x029 bool，日志 "safe mode" */
    uint8_t reserved_02a[6];
    uint64_t value_30;          /* 0x030 */
    int32_t device_pref;        /* 0x038 int，日志 "device pref" */
    uint8_t test_mode;          /* 0x03c bool，日志 "test mode" */
    uint8_t flag_3d;            /* 0x03d */
    uint8_t reserved_03e[2];

    uint64_t value_40;          /* 0x040 */
    int32_t value_48;           /* 0x048 */
    int32_t mode_4c;            /* 0x04c 官方正常路径置 2，调试环境置 0 */
    int32_t value_50;           /* 0x050 */
    uint8_t reserved_054[4];
    uint64_t value_58;          /* 0x058 */
    int32_t value_60;           /* 0x060 */
    uint8_t reserved_064[4];
    uint64_t value_68;          /* 0x068 */
    int32_t value_70;           /* 0x070 */
    uint8_t reserved_074[4];
    uint64_t value_78;          /* 0x078 */
    int32_t value_80;           /* 0x080 */
    uint8_t reserved_084[4];

    void *object_88;            /* 0x088 unique_ptr<CallStack>，默认 NULL */
    void *object_90;            /* 0x090 */
    uint8_t flag_98;            /* 0x098 */
    uint8_t reserved_099[7];

    uint64_t value_a0;          /* 0x0a0 */
    uint64_t value_a8;          /* 0x0a8 */
    int32_t value_b0;           /* 0x0b0 */
    uint8_t reserved_0b4[4];
    float wevis_cpu;            /* 0x0b8 */
    float wevis_gpu;            /* 0x0bc */
    int32_t value_c0;           /* 0x0c0 官方正常路径置 3 */
    int32_t value_c4;           /* 0x0c4 */
    uint64_t value_c8;          /* 0x0c8 */
} wengine_config;

_Static_assert(sizeof(wengine_config) == 0xd0,
               "wxime_initialize config must be 0xd0 bytes");
_Static_assert(offsetof(wengine_config, engine_path) == 0x018,
               "engine_path must live at 0x18");
_Static_assert(offsetof(wengine_config, safe_mode) == 0x029,
               "safe_mode must live at 0x29");
_Static_assert(offsetof(wengine_config, device_pref) == 0x038,
               "device_pref must live at 0x38");
_Static_assert(offsetof(wengine_config, test_mode) == 0x03c,
               "test_mode must live at 0x3c");
_Static_assert(offsetof(wengine_config, mode_4c) == 0x04c,
               "mode_4c must live at 0x4c");
_Static_assert(offsetof(wengine_config, object_88) == 0x088,
               "object_88 must live at 0x88");
_Static_assert(offsetof(wengine_config, wevis_cpu) == 0x0b8,
               "wevis_cpu must live at 0xb8");
_Static_assert(offsetof(wengine_config, value_c0) == 0x0c0,
               "value_c0 must live at 0xc0");

/*
 * 填一个最小可用默认值：全零 + 官方正常路径上的两个常量 + 有效目录指针。
 * 返回 0。engine_path 指向的字符串生命周期必须覆盖 initialize 调用。
 */
int wengine_config_init(wengine_config *config, const char *engine_path);

#endif /* WETYPE_ENGINE_CONFIG_H */
