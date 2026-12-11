#ifndef WETYPE_COMMON_TIMING_H
#define WETYPE_COMMON_TIMING_H

#include <stdbool.h>
#include <stdint.h>

/*
 * S13：分段计时。WETYPE_TIMING=1 时把每一段的真实耗时写到 stderr：
 *
 *   TIMING scope=worker step=engine_initialize us=117234
 *
 * 默认关闭。特意不复用 --verbose：性能诊断经常要量“不带任何诊断参数”
 * 的默认路径，verbose 关闭时也必须能打开计时。关闭时每个计时点只有
 * 一次 clock_gettime（几纳秒级），不做任何格式化。
 */
bool wtiming_enabled(void);

/* CLOCK_MONOTONIC，微秒。失败返回 0（此时计时输出没有意义）。 */
int64_t wtiming_now_us(void);

/* 输出 start_us 到现在的耗时；wtiming_enabled() 为假时直接返回。 */
void wtiming_log(const char *scope, const char *step, int64_t start_us);

#endif /* WETYPE_COMMON_TIMING_H */