#include "engine/loop.h"

#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "common/log.h"

#define GIOSERVICES_GLOBAL 0x102740238ULL
#define ASIO_RUN_INLINE 0x100809640ULL
#define IOSERVICE_MAX 5

/* Impl 里五个 service 的偏移：Main/Background/Sync/Network/SessionMgr */
static const uintptr_t g_offsets[IOSERVICE_MAX] = { 0x00, 0x28, 0x50, 0x78,
                                                    0xa0 };
static const char *const g_names[IOSERVICE_MAX] = { "main", "background",
                                                    "sync", "network",
                                                    "session" };
static int g_started;

static void sleep_1ms(void)
{
    struct timespec ts;

    ts.tv_sec = 0;
    ts.tv_nsec = 1000 * 1000;
    nanosleep(&ts, NULL);
}

static void *io_run_loop(void *argument)
{
    void *context = argument;
    unsigned long iterations = 0;

    for (;;) {
        int status = 0;

        /*
         * 无条件先把 stopped 字节清 0（等价 asio::io_context::restart()）。
         * 实测调用前 5 个 ctx 的 +0x78 都是 1；只在 run 返回非 0 后清
         * 不够——run 在 stopped 状态下也可能先进内部 mutex 阻塞。
         */
        *(volatile unsigned char *)((char *)context + 0x78) = 0;
        ((void (*)(void *, int *))(uintptr_t)ASIO_RUN_INLINE)(context,
                                                              &status);
        iterations++;
        if (iterations == 1 || status != 0) {
            wlog_info("phase=loop ctx=%p iter=%lu status=%d", context,
                      iterations, status);
        }
        if (status != 0) {
            /*
             * run() 返回非 0 表示 ctx 处于 stopped 状态（实测 5 个
             * service 的 +0x78 都是 1，但 +0xe8 的未完成工作数是 1~2）。
             * asio 的 restart() 就是把这个字节清 0；不清的话 run 永远
             * 秒返回，pending 任务永远没人跑。
             */
            *(volatile unsigned char *)((char *)context + 0x78) = 0;
            sleep_1ms();
        }
    }
    return NULL;
}

static int selected(const char *selection, size_t index)
{
    if (selection == NULL || strcmp(selection, "both") == 0) {
        return index == 0 || index == 4;
    }
    if (strcmp(selection, "all") == 0) {
        return 1;
    }
    if (strcmp(selection, "main") == 0) {
        return index == 0;
    }
    if (strcmp(selection, "session") == 0) {
        return index == 4;
    }
    return index == 0 || index == 4;
}

void wengine_start_io_loops(void)
{
    const char *selection = getenv("WETYPE_IO_LOOPS");
    void *global;
    void *impl;
    size_t i;

    if (g_started) {
        return;
    }
    global = *(void **)(uintptr_t)GIOSERVICES_GLOBAL;
    if (global == NULL) {
        wlog_warn("phase=loop detail=\"IOServices 单例为空，跳过\"");
        return;
    }
    impl = *(void **)((char *)global + 8);
    if (impl == NULL) {
        wlog_warn("phase=loop detail=\"IOServices::Impl 为空，跳过\"");
        return;
    }
    for (i = 0; i < IOSERVICE_MAX; i++) {
        char *service;
        void *context;
        pthread_t thread;
        int rc;

        if (!selected(selection, i)) {
            continue;
        }
        service = (char *)impl + g_offsets[i];
        context = *(void **)(service + 8);
        if (context == NULL) {
            wlog_warn("phase=loop service=%s context=null", g_names[i]);
            continue;
        }
        rc = pthread_create(&thread, NULL, io_run_loop, context);
        if (rc != 0) {
            wlog_warn("phase=loop service=%s rc=%d", g_names[i], rc);
            continue;
        }
        pthread_detach(thread);
        wlog_info("phase=loop service=%s offset=0x%zx ctx=%p started",
                  g_names[i], g_offsets[i], context);
    }
    g_started = 1;
}
