#ifndef WETYPE_COMMON_LOG_H
#define WETYPE_COMMON_LOG_H

#include <stdbool.h>

#if defined(__GNUC__) || defined(__clang__)
#define WLOG_PRINTF_LIKE(fmt_index, arg_index) \
    __attribute__((format(printf, fmt_index, arg_index)))
#else
#define WLOG_PRINTF_LIKE(fmt_index, arg_index)
#endif

/*
 * 统一日志格式：`LEVEL key=value key=value ...`，输出到 stderr。
 * 调用方负责把每条消息写成 key=value 序列；系统调用失败必须带上
 * errno 数值和 strerror() 文本。
 */
void wlog_set_verbose(bool enabled);
bool wlog_verbose_enabled(void);

void wlog_error(const char *fmt, ...) WLOG_PRINTF_LIKE(1, 2);
void wlog_warn(const char *fmt, ...) WLOG_PRINTF_LIKE(1, 2);
void wlog_info(const char *fmt, ...) WLOG_PRINTF_LIKE(1, 2);
void wlog_verbose(const char *fmt, ...) WLOG_PRINTF_LIKE(1, 2);

#endif /* WETYPE_COMMON_LOG_H */
