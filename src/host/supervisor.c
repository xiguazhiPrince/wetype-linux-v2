#include "host/host.h"
#include "host/protocol.h"
#include "host/sandbox.h"

#include "common/log.h"
#include "common/timing.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define WHOST_READY_TIMEOUT_MS 60000
#define WHOST_RESTART_BASE_MS 200
#define WHOST_RESTART_MAX_BACKOFF_MS 5000
#define WHOST_RESTART_WINDOW_MS 60000
#define WHOST_RESTART_MAX_IN_WINDOW 5
#define WHOST_DEGRADED_RETRY_MS 30000
#define WHOST_HEALTHY_RESET_MS 10000

static volatile sig_atomic_t g_stop;

static void supervisor_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

static long long monotonic_ms(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void sleep_ms(long ms)
{
    struct timespec request;
    struct timespec remaining;

    if (ms <= 0) {
        return;
    }
    request.tv_sec = ms / 1000;
    request.tv_nsec = (ms % 1000) * 1000000L;
    while (nanosleep(&request, &remaining) != 0 && errno == EINTR) {
        if (g_stop) {
            return;
        }
        request = remaining;
    }
}

static int ensure_directory(const char *path)
{
    char buffer[4096];
    char *slash;

    if (path == NULL || path[0] == '\0' || strlen(path) >= sizeof(buffer)) {
        return -1;
    }
    snprintf(buffer, sizeof(buffer), "%s", path);
    for (slash = buffer + 1; *slash != '\0'; slash++) {
        if (*slash == '/') {
            *slash = '\0';
            if (mkdir(buffer, 0775) != 0 && errno != EEXIST) {
                return -1;
            }
            *slash = '/';
        }
    }
    if (mkdir(buffer, 0775) != 0 && errno != EEXIST) {
        return -1;
    }
    return 0;
}

void whost_default_socket_path(char *out, size_t capacity)
{
    const char *runtime = getenv("XDG_RUNTIME_DIR");
    const char *home = getenv("HOME");

    if (runtime != NULL && runtime[0] == '/') {
        snprintf(out, capacity, "%s/wetype-linux/host.sock", runtime);
    } else if (home != NULL && home[0] == '/') {
        snprintf(out, capacity, "%s/.local/share/wetype-linux/run/host.sock",
                 home);
    } else {
        snprintf(out, capacity, "/tmp/wetype-linux-host.sock");
    }
}

/* ------------------------------------------------------------------ */
/* 引擎子进程的宿主 pid 发现                                           */
/*                                                                     */
/* 引擎在 bwrap 的 PID 命名空间里，getpid() 得到的是命名空间内部 pid， */
/* 外部 kill 不到。监督进程从 /proc 里按 ppid 链找到 host-worker 的      */
/* 宿主命名空间 pid，再经 fd 5 告诉子进程；health.pid 报的是这个真实     */
/* 可被外部杀死的 pid。                                                 */
/* ------------------------------------------------------------------ */

static pid_t read_ppid(pid_t pid)
{
    char path[64];
    char buffer[1024];
    char *close_paren;
    char *cursor;
    int fd;
    ssize_t bytes;

    snprintf(path, sizeof(path), "/proc/%ld/stat", (long)pid);
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return -1;
    }
    bytes = read(fd, buffer, sizeof(buffer) - 1);
    close(fd);
    if (bytes <= 0) {
        return -1;
    }
    buffer[bytes] = '\0';
    close_paren = strrchr(buffer, ')');
    if (close_paren == NULL) {
        return -1;
    }
    cursor = close_paren + 1;
    while (*cursor == ' ') {
        cursor++;
    }
    if (*cursor != '\0') {
        cursor++;    /* state */
    }
    while (*cursor == ' ') {
        cursor++;
    }
    return (pid_t)strtol(cursor, NULL, 10);
}

static bool read_argv1(pid_t pid, char *arg1, size_t cap1)
{
    char path[64];
    char buffer[8192];
    const char *second;
    size_t first_length;
    size_t second_length;
    ssize_t bytes;
    int fd;

    snprintf(path, sizeof(path), "/proc/%ld/cmdline", (long)pid);
    fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        return false;
    }
    bytes = read(fd, buffer, sizeof(buffer) - 1);
    close(fd);
    if (bytes <= 0) {
        return false;
    }
    buffer[bytes] = '\0';
    first_length = strnlen(buffer, (size_t)bytes);
    if (first_length == 0 || first_length + 1 >= (size_t)bytes) {
        return false;
    }
    second = buffer + first_length + 1;
    second_length = strnlen(second, (size_t)bytes - first_length - 1);
    if (second_length == 0 || second_length >= cap1) {
        return false;
    }
    memcpy(arg1, second, second_length);
    arg1[second_length] = '\0';
    return true;
}

static bool is_descendant(pid_t pid, pid_t root)
{
    int depth;

    for (depth = 0; depth < 32; depth++) {
        if (pid == root) {
            return true;
        }
        if (pid <= 1) {
            return false;
        }
        pid = read_ppid(pid);
        if (pid <= 0) {
            return false;
        }
    }
    return false;
}

static pid_t discover_worker_pid(pid_t child)
{
    DIR *proc = opendir("/proc");
    struct dirent *entry;
    pid_t found = -1;

    if (proc == NULL) {
        return -1;
    }
    while ((entry = readdir(proc)) != NULL) {
        char arg1[256];
        pid_t pid;

        if (!isdigit((unsigned char)entry->d_name[0])) {
            continue;
        }
        pid = (pid_t)strtol(entry->d_name, NULL, 10);
        if (pid <= 0) {
            continue;
        }
        if (!read_argv1(pid, arg1, sizeof(arg1))) {
            continue;
        }
        if (strcmp(arg1, "host-worker") != 0) {
            continue;
        }
        if (is_descendant(pid, child)) {
            found = pid;
            break;
        }
    }
    closedir(proc);
    return found;
}

/* ------------------------------------------------------------------ */
/* 启动与重启                                                          */
/* ------------------------------------------------------------------ */

static pid_t spawn_worker(const char *self_exe, const char *app,
                          int listen_fd, long restarts,
                          const char *host_netns, bool sandbox, bool verbose,
                          int *status_fd, int *pid_fd)
{
    int status_pipe[2];
    int pid_pipe[2];
    pid_t child;

    *status_fd = -1;
    *pid_fd = -1;
    if (pipe2(status_pipe, O_CLOEXEC) != 0) {
        return -1;
    }
    if (pipe2(pid_pipe, O_CLOEXEC) != 0) {
        close(status_pipe[0]);
        close(status_pipe[1]);
        return -1;
    }
    /* 子进程拿 status 写端、pid 读端；监督进程拿 status 读端、pid 写端。 */
    child = wsandbox_spawn(self_exe, app, listen_fd, status_pipe[1],
                           pid_pipe[0], restarts, host_netns, sandbox,
                           verbose);
    close(status_pipe[1]);
    close(pid_pipe[0]);
    if (child < 0) {
        close(status_pipe[0]);
        close(pid_pipe[1]);
        return -1;
    }
    *status_fd = status_pipe[0];
    *pid_fd = pid_pipe[1];
    return child;
}

enum wait_kind {
    WAIT_READY = 1,
    WAIT_EXITED = 2,
    WAIT_STOPPED = 3,
    WAIT_TIMEOUT = 4
};

/*
 * 等子进程就绪或死亡。status_fd / pid_fd 由本函数负责关闭。
 * 就绪协议：子进程在 status_fd 上写一行 "ready <engine-version>"。
 */
static enum wait_kind wait_for_ready(pid_t child, int status_fd, int pid_fd,
                                     long timeout_ms, char *version,
                                     size_t version_cap, int *child_status)
{
    long long deadline = monotonic_ms() + timeout_ms;
    int64_t discover_us = 0;
    char buffer[2048];
    size_t used = 0;
    bool pid_sent = false;
    bool status_eof = false;
    enum wait_kind result = WAIT_TIMEOUT;

    for (;;) {
        struct pollfd poll_fd;
        int status = 0;
        int poll_rc;
        ssize_t bytes;
        pid_t reaped;

        reaped = waitpid(child, &status, WNOHANG);
        if (reaped == child) {
            *child_status = status;
            result = WAIT_EXITED;
            break;
        }
        if (g_stop) {
            result = WAIT_STOPPED;
            break;
        }
        if (monotonic_ms() >= deadline) {
            kill(child, SIGKILL);
            waitpid(child, &status, 0);
            *child_status = status;
            result = WAIT_TIMEOUT;
            break;
        }
        if (!pid_sent && pid_fd >= 0) {
            int64_t discover_start = wtiming_now_us();
            pid_t host_pid = discover_worker_pid(child);

            discover_us += wtiming_now_us() - discover_start;

            if (host_pid > 0) {
                char line[32];
                int length = snprintf(line, sizeof(line), "%ld\n",
                                      (long)host_pid);

                if (length > 0) {
                    ssize_t written = write(pid_fd, line, (size_t)length);

                    (void)written;
                    wlog_info("phase=supervisor step=pid detail=\"worker "
                              "host pid=%ld\"", (long)host_pid);
                }
                close(pid_fd);
                pid_fd = -1;
                pid_sent = true;
            }
        }
        if (status_eof) {
            sleep_ms(10);
            continue;
        }
        poll_fd.fd = status_fd;
        poll_fd.events = POLLIN;
        poll_fd.revents = 0;
        poll_rc = poll(&poll_fd, 1, 20);
        if (poll_rc <= 0) {
            continue;
        }
        if (!(poll_fd.revents & (POLLIN | POLLHUP | POLLERR))) {
            continue;
        }
        bytes = read(status_fd, buffer + used, sizeof(buffer) - used - 1);
        if (bytes < 0) {
            if (errno == EINTR) {
                continue;
            }
            status_eof = true;
            continue;
        }
        if (bytes == 0) {
            status_eof = true;
            continue;
        }
        used += (size_t)bytes;
        buffer[used] = '\0';
        {
            char *newline = strchr(buffer, '\n');

            while (newline != NULL) {
                size_t line_length = (size_t)(newline - buffer);

                *newline = '\0';
                if (strncmp(buffer, "ready ", 6) == 0) {
                    size_t copy = strlen(buffer + 6);

                    if (copy >= version_cap) {
                        copy = version_cap - 1;
                    }
                    memcpy(version, buffer + 6, copy);
                    version[copy] = '\0';
                    result = WAIT_READY;
                    goto done;
                }
                memmove(buffer, newline + 1,
                        used - line_length - 1);
                used -= line_length + 1;
                buffer[used] = '\0';
                newline = strchr(buffer, '\n');
            }
        }
    }
done:
    if (result == WAIT_READY && pid_fd >= 0) {
        pid_t host_pid = discover_worker_pid(child);

        if (host_pid > 0) {
            char line[32];
            int length = snprintf(line, sizeof(line), "%ld\n",
                                  (long)host_pid);

            if (length > 0) {
                ssize_t written = write(pid_fd, line, (size_t)length);

                (void)written;
            }
        }
    }
    if (pid_fd >= 0) {
        close(pid_fd);
    }
    if (status_fd >= 0) {
        close(status_fd);
    }
    if (wtiming_enabled() && discover_us > 0) {
        fprintf(stderr, "TIMING scope=supervisor step=wait_discover_pid"
                        " us=%lld\n", (long long)discover_us);
        fflush(stderr);
    }
    return result;
}

static void terminate_child(pid_t child)
{
    int status;
    int i;

    if (child <= 0) {
        return;
    }
    kill(child, SIGTERM);
    for (i = 0; i < 60; i++) {
        if (waitpid(child, &status, WNOHANG) == child) {
            return;
        }
        sleep_ms(50);
    }
    kill(child, SIGKILL);
    waitpid(child, &status, 0);
}

/* ------------------------------------------------------------------ */
/* degraded：没有引擎时由监督进程自己应答                               */
/* ------------------------------------------------------------------ */

static void reply_engine_unavailable(int fd)
{
    static const char response[] =
        "{\"ok\":false,\"error\":\"engine-unavailable\"}\n";
    struct timeval timeout;

    timeout.tv_sec = 1;
    timeout.tv_usec = 0;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    {
        char discard[4096];

        (void)recv(fd, discard, sizeof(discard), 0);
    }
    (void)send(fd, response, sizeof(response) - 1, MSG_NOSIGNAL);
}

/*
 * degraded 状态下等 30 秒并应答协议请求；返回 0 表示该再试一次，
 * 返回 -1 表示收到退出信号。
 */
static int serve_degraded(int listen_fd, long wait_ms)
{
    long long deadline = monotonic_ms() + wait_ms;

    while (!g_stop && monotonic_ms() < deadline) {
        struct pollfd poll_fd;
        long remaining = (long)(deadline - monotonic_ms());
        int timeout = remaining > 500 ? 500 : (int)remaining;
        int poll_rc;

        if (timeout <= 0) {
            break;
        }
        poll_fd.fd = listen_fd;
        poll_fd.events = POLLIN;
        poll_fd.revents = 0;
        poll_rc = poll(&poll_fd, 1, timeout);
        if (poll_rc <= 0) {
            continue;
        }
        if (poll_fd.revents & POLLIN) {
            int fd = accept(listen_fd, NULL, NULL);

            if (fd >= 0) {
                reply_engine_unavailable(fd);
                close(fd);
            }
        }
    }
    return g_stop ? -1 : 0;
}

/* ------------------------------------------------------------------ */
/* 监督主循环                                                          */
/* ------------------------------------------------------------------ */

typedef struct {
    long long crashes[WHOST_RESTART_MAX_IN_WINDOW];
    int crash_count;
    int crash_next;
} crash_window;

static void crash_window_add(crash_window *window, long long now)
{
    window->crashes[window->crash_next] = now;
    window->crash_next =
        (window->crash_next + 1) % WHOST_RESTART_MAX_IN_WINDOW;
    if (window->crash_count < WHOST_RESTART_MAX_IN_WINDOW) {
        window->crash_count++;
    }
}

static int crash_window_count(const crash_window *window, long long now)
{
    int i;
    int count = 0;

    for (i = 0; i < window->crash_count; i++) {
        if (now - window->crashes[i] <= WHOST_RESTART_WINDOW_MS) {
            count++;
        }
    }
    return count;
}

static void announce_ready(const char *socket_path, const char *version,
                           bool sandbox)
{
    char escaped_path[8192];
    char escaped_version[512];

    whost_json_escape(socket_path, escaped_path, sizeof(escaped_path));
    whost_json_escape(version, escaped_version, sizeof(escaped_version));
    printf("{\"ready\":true,\"socket\":\"%s\",\"engine\":\"%s\","
           "\"sandbox\":%s}\n",
           escaped_path, escaped_version, sandbox ? "true" : "false");
    fflush(stdout);
}

static int read_self_exe(char *out, size_t capacity)
{
    ssize_t bytes = readlink("/proc/self/exe", out, capacity - 1);

    if (bytes <= 0) {
        return -1;
    }
    out[bytes] = '\0';
    return 0;
}

int whost_supervise(const char *app, const char *socket_path, bool sandbox,
                    bool json, bool verbose)
{
    char self_exe[4096];
    char host_netns[128];
    char path[4096];
    char dir[4096];
    struct sockaddr_un address;
    wsandbox_probe_result probe;
    bool use_sandbox = false;
    bool announced = false;
    int listen_fd = -1;
    long restarts = 0;
    long backoff = WHOST_RESTART_BASE_MS;
    long long healthy_since = 0;
    crash_window window;
    struct sigaction action;
    int rc = WERR_OK;
    int clean = 0;
    int64_t t_all;
    int64_t t_step;

    (void)json;
    t_all = wtiming_now_us();
    t_step = t_all;
    memset(host_netns, 0, sizeof(host_netns));
    memset(&window, 0, sizeof(window));
    if (app == NULL || app[0] == '\0') {
        wlog_error("phase=supervisor detail=\"缺少 --app\"");
        return WERR_USAGE;
    }
    if (read_self_exe(self_exe, sizeof(self_exe)) != 0) {
        wlog_error("phase=supervisor step=self_exe errno=%d", errno);
        return WERR_INPUT;
    }
    {
        ssize_t bytes = readlink("/proc/self/ns/net", host_netns,
                                 sizeof(host_netns) - 1);

        if (bytes > 0) {
            host_netns[bytes] = '\0';
        } else {
            host_netns[0] = '\0';
        }
    }
    if (sandbox) {
        memset(&probe, 0, sizeof(probe));
        wsandbox_probe(self_exe, app, verbose, &probe);
        use_sandbox = probe.available;
        wtiming_log("supervisor", "sandbox_probe", t_step);
        t_step = wtiming_now_us();
        if (!use_sandbox) {
            wlog_warn("phase=sandbox state=unavailable fallback=no-sandbox"
                      " detail=\"%s\"", probe.reason);
        } else if (verbose) {
            wlog_info("phase=sandbox state=available mode=bwrap"
                      " netns=%s", host_netns);
        }
    }

    if (socket_path != NULL && socket_path[0] != '\0') {
        snprintf(path, sizeof(path), "%s", socket_path);
    } else {
        whost_default_socket_path(path, sizeof(path));
    }
    snprintf(dir, sizeof(dir), "%s", path);
    {
        char *slash = strrchr(dir, '/');

        if (slash != NULL) {
            *slash = '\0';
            if (ensure_directory(dir) != 0) {
                wlog_error("phase=supervisor detail=\"无法创建 socket 目录 %s\"",
                           dir);
                return WERR_INPUT;
            }
        }
    }
    unlink(path);
    listen_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (listen_fd < 0) {
        wlog_error("phase=supervisor step=socket errno=%d", errno);
        return WERR_INPUT;
    }
    memset(&address, 0, sizeof(address));
    address.sun_family = AF_UNIX;
    {
        int length = snprintf(address.sun_path, sizeof(address.sun_path),
                              "%s", path);

        if (length < 0 || (size_t)length >= sizeof(address.sun_path)) {
            wlog_error("phase=supervisor detail=\"socket 路径过长: %s\"",
                       path);
            close(listen_fd);
            unlink(path);
            return WERR_INPUT;
        }
    }
    if (bind(listen_fd, (struct sockaddr *)&address, sizeof(address)) != 0
        || listen(listen_fd, 8) != 0) {
        wlog_error("phase=supervisor step=bind errno=%d path=%s", errno, path);
        close(listen_fd);
        unlink(path);
        return WERR_INPUT;
    }
    wtiming_log("supervisor", "socket_setup", t_step);
    t_step = wtiming_now_us();

    memset(&action, 0, sizeof(action));
    action.sa_handler = supervisor_signal;
    sigemptyset(&action.sa_mask);
    sigaction(SIGTERM, &action, NULL);
    sigaction(SIGINT, &action, NULL);
    signal(SIGPIPE, SIG_IGN);

    while (!g_stop) {
        int status_fd = -1;
        int pid_fd = -1;
        int child_status = 0;
        char version[128] = "unknown";
        enum wait_kind waited;
        pid_t child;

        child = spawn_worker(self_exe, app, listen_fd, restarts,
                             use_sandbox ? host_netns : NULL, use_sandbox,
                             verbose, &status_fd, &pid_fd);
        wtiming_log("supervisor", "spawn", t_step);
        t_step = wtiming_now_us();
        if (child < 0) {
            wlog_error("phase=supervisor step=spawn errno=%d", errno);
            crash_window_add(&window, monotonic_ms());
            if (crash_window_count(&window, monotonic_ms())
                >= WHOST_RESTART_MAX_IN_WINDOW) {
                wlog_warn("phase=supervisor state=degraded restarts=%ld",
                          restarts);
                if (serve_degraded(listen_fd, WHOST_DEGRADED_RETRY_MS) < 0) {
                    break;
                }
                backoff = WHOST_RESTART_BASE_MS;
                continue;
            }
            sleep_ms(backoff);
            backoff = backoff * 2 > WHOST_RESTART_MAX_BACKOFF_MS
                          ? WHOST_RESTART_MAX_BACKOFF_MS
                          : backoff * 2;
            continue;
        }
        healthy_since = 0;
        waited = wait_for_ready(child, status_fd, pid_fd,
                                WHOST_READY_TIMEOUT_MS, version,
                                sizeof(version), &child_status);
        wtiming_log("supervisor", "wait_ready", t_step);
        t_step = wtiming_now_us();
        if (waited == WAIT_STOPPED) {
            terminate_child(child);
            break;
        }
        if (waited == WAIT_READY) {
            if (!announced) {
                announce_ready(path, version, use_sandbox);
                wtiming_log("supervisor", "announce_ready", t_step);
                wtiming_log("supervisor", "start_total", t_all);
                wlog_info("phase=supervisor ready socket=%s engine=%s"
                          " sandbox=%s", path, version,
                          use_sandbox ? "true" : "false");
                announced = true;
            }
            healthy_since = monotonic_ms();
            while (!g_stop) {
                if (waitpid(child, &child_status, WNOHANG) == child) {
                    break;
                }
                sleep_ms(20);
            }
            if (g_stop) {
                terminate_child(child);
                break;
            }
            if (WIFEXITED(child_status)
                && WEXITSTATUS(child_status) == 0) {
                clean = 1;
                break;
            }
            wlog_warn("phase=supervisor state=engine-exited status=%d"
                      " restarts=%ld", child_status, restarts);
            if (healthy_since > 0
                && monotonic_ms() - healthy_since >= WHOST_HEALTHY_RESET_MS) {
                backoff = WHOST_RESTART_BASE_MS;
            }
            restarts++;
            crash_window_add(&window, monotonic_ms());
        } else {
            if (WIFEXITED(child_status)
                && WEXITSTATUS(child_status) == 0) {
                clean = 1;
                break;
            }
            wlog_warn("phase=supervisor state=engine-start-failed"
                      " status=%d", child_status);
            restarts++;
            crash_window_add(&window, monotonic_ms());
        }
        if (crash_window_count(&window, monotonic_ms())
            >= WHOST_RESTART_MAX_IN_WINDOW) {
            wlog_warn("phase=supervisor state=degraded restarts=%ld",
                      restarts);
            if (serve_degraded(listen_fd, WHOST_DEGRADED_RETRY_MS) < 0) {
                break;
            }
            backoff = WHOST_RESTART_BASE_MS;
            continue;
        }
        sleep_ms(backoff);
        backoff = backoff * 2 > WHOST_RESTART_MAX_BACKOFF_MS
                      ? WHOST_RESTART_MAX_BACKOFF_MS
                      : backoff * 2;
    }

    g_stop = 1;
    close(listen_fd);
    unlink(path);
    if (clean) {
        wlog_info("phase=supervisor stopped clean=true");
    } else {
        wlog_info("phase=supervisor stopped clean=false rc=%d", rc);
    }
    return rc;
}
