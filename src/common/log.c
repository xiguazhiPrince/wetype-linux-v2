#include "common/log.h"

#include <stdarg.h>
#include <stdio.h>

static bool verbose_enabled = false;

void wlog_set_verbose(bool enabled)
{
    verbose_enabled = enabled;
}

bool wlog_verbose_enabled(void)
{
    return verbose_enabled;
}

static void emit(const char *level, const char *fmt, va_list args)
{
    flockfile(stderr);
    fputs(level, stderr);
    fputc(' ', stderr);
    vfprintf(stderr, fmt, args);
    fputc('\n', stderr);
    fflush(stderr);
    funlockfile(stderr);
}

void wlog_error(const char *fmt, ...)
{
    va_list args;

    va_start(args, fmt);
    emit("ERROR", fmt, args);
    va_end(args);
}

void wlog_info(const char *fmt, ...)
{
    va_list args;

    va_start(args, fmt);
    emit("INFO", fmt, args);
    va_end(args);
}

void wlog_warn(const char *fmt, ...)
{
    va_list args;

    va_start(args, fmt);
    emit("WARN", fmt, args);
    va_end(args);
}

void wlog_verbose(const char *fmt, ...)
{
    va_list args;

    if (!verbose_enabled) {
        return;
    }

    va_start(args, fmt);
    emit("VERBOSE", fmt, args);
    va_end(args);
}
