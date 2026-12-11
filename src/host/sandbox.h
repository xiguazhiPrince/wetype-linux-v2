#ifndef WETYPE_HOST_SANDBOX_H
#define WETYPE_HOST_SANDBOX_H

#include <stdbool.h>
#include <sys/types.h>

/* bwrap + seccomp 沙箱探测结果。 */
typedef struct {
    bool available;
    char reason[256];    /* 不可用时的 WARN 原因（可直接写日志） */
} wsandbox_probe_result;

/*
 * 探测沙箱是否可用：bwrap 可执行文件存在、挂载集合可用、--unshare-net
 * 成功、cBPF seccomp 过滤器能被 bwrap 加载。
 * 预检本身会在一套与正式启动完全相同的挂载/命名空间参数下执行
 * `<self> --help`，不初始化引擎。
 */
void wsandbox_probe(const char *self_exe, const char *app, bool verbose,
                    wsandbox_probe_result *out);

/*
 * 启动引擎子进程。
 *
 * sandbox=true 时通过 bwrap 启动（--unshare-net/--unshare-pid/--seccomp），
 * 否则直接 exec 自身。
 *
 * listen_fd 在子进程里是 fd 3，status_fd 是 fd 4，pid_fd 是 fd 5。
 * status_fd/pid_fd 传 -1 表示不建立对应通道。
 * 返回监督进程视角的子进程 pid；失败返回 -1 并保留 errno。
 */
pid_t wsandbox_spawn(const char *self_exe, const char *app,
                     int listen_fd, int status_fd, int pid_fd,
                     long restarts, const char *host_netns,
                     bool sandbox, bool verbose);

#endif
