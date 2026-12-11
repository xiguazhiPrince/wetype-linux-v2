#include "common/timing.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static int g_state = -1;    /* -1 未检查，0 关闭，1 打开 */

bool wtiming_enabled(void)
{
    if (g_state < 0) {
        const char *value = getenv("WETYPE_TIMING");

        g_state = (value != NULL && value[0] != '\0'
                   && strcmp(value, "0") != 0)
                      ? 1
                      : 0;
    }
    return g_state == 1;
}

int64_t wtiming_now_us(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

void wtiming_log(const char *scope, const char *step, int64_t start_us)
{
    int64_t now;

    if (!wtiming_enabled()) {
        return;
    }
    now = wtiming_now_us();
    if (start_us <= 0 || now <= 0 || now < start_us) {
        return;
    }
    fprintf(stderr, "TIMING scope=%s step=%s us=%lld\n", scope, step,
            (long long)(now - start_us));
    fflush(stderr);
}