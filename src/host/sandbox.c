#include "host/sandbox.h"

#include "common/log.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <link.h>
#include <limits.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef AUDIT_ARCH_X86_64
#error "S10 的 seccomp 过滤器只实现了 x86_64"
#endif

#define WSANDBOX_PATH_CAP 4096
#define WSANDBOX_MAX_ARGS 160
#define WSANDBOX_MAX_COVERS 24
#define WSANDBOX_MAX_RW 8

struct wsandbox_args {
    char *items[WSANDBOX_MAX_ARGS];
    int count;
    char covers[WSANDBOX_MAX_COVERS][WSANDBOX_PATH_CAP];
    int cover_count;
    char writable[WSANDBOX_MAX_RW][WSANDBOX_PATH_CAP];
    int writable_count;
};

static void args_init(struct wsandbox_args *args)
{
    memset(args, 0, sizeof(*args));
}

static void args_free(struct wsandbox_args *args)
{
    int i;

    for (i = 0; i < args->count; i++) {
        free(args->items[i]);
    }
    args->count = 0;
}

static bool args_push(struct wsandbox_args *args, const char *text)
{
    char *copy;

    if (text == NULL || args->count + 1 >= WSANDBOX_MAX_ARGS) {
        return false;
    }
    copy = strdup(text);
    if (copy == NULL) {
        return false;
    }
    args->items[args->count++] = copy;
    args->items[args->count] = NULL;
    return true;
}

static bool args_pushf(struct wsandbox_args *args, const char *fmt, ...)
{
    char buffer[WSANDBOX_PATH_CAP];
    va_list ap;
    int written;

    va_start(ap, fmt);
    written = vsnprintf(buffer, sizeof(buffer), fmt, ap);
    va_end(ap);
    if (written < 0 || (size_t)written >= sizeof(buffer)) {
        return false;
    }
    return args_push(args, buffer);
}

static bool path_under(const char *path, const char *root)
{
    size_t length;

    if (path == NULL || root == NULL || root[0] != '/') {
        return false;
    }
    if (strcmp(root, "/") == 0) {
        return true;
    }
    length = strlen(root);
    if (strncmp(path, root, length) != 0) {
        return false;
    }
    return path[length] == '\0' || path[length] == '/';
}

static bool args_covered(const struct wsandbox_args *args, const char *path)
{
    int i;

    for (i = 0; i < args->cover_count; i++) {
        if (path_under(path, args->covers[i])) {
            return true;
        }
    }
    return false;
}

static void args_cover(struct wsandbox_args *args, const char *path)
{
    if (args->cover_count >= WSANDBOX_MAX_COVERS) {
        return;
    }
    snprintf(args->covers[args->cover_count],
             sizeof(args->covers[args->cover_count]), "%s", path);
    args->cover_count++;
}

static bool is_absolute(const char *path)
{
    return path != NULL && path[0] == '/';
}

/*
 * 只读挂载。已经在其它只读覆盖范围内的路径跳过；HOME 之类的可写绑定
 * 不计入 covers，所以 app/自身/运行时放在 HOME 下时会再叠一层只读绑定。
 */
static bool add_ro_bind(struct wsandbox_args *args, const char *source)
{
    struct stat st;

    if (!is_absolute(source) || stat(source, &st) != 0
        || args_covered(args, source)) {
        return true;
    }
    if (!args_push(args, "--ro-bind") || !args_push(args, source)
        || !args_push(args, source)) {
        return false;
    }
    args_cover(args, source);
    return true;
}

static bool add_rw_bind(struct wsandbox_args *args, const char *source)
{
    struct stat st;
    int i;

    if (!is_absolute(source) || strcmp(source, "/") == 0
        || stat(source, &st) != 0 || !S_ISDIR(st.st_mode)) {
        return true;
    }
    for (i = 0; i < args->writable_count; i++) {
        if (strcmp(args->writable[i], source) == 0) {
            return true;
        }
    }
    /*
     * 必须放在 --tmpfs /tmp 之后：验收常用 $HOME=/tmp/wetype-xxx/home，
     * 先 bind HOME 再挂 tmpfs /tmp 会把 HOME 绑定整个盖掉。
     */
    if (!args_push(args, "--bind") || !args_push(args, source)
        || !args_push(args, source)) {
        return false;
    }
    if (args->writable_count < WSANDBOX_MAX_RW) {
        snprintf(args->writable[args->writable_count],
                 sizeof(args->writable[args->writable_count]), "%s", source);
        args->writable_count++;
    }
    return true;
}

static bool find_bwrap(char *out, size_t capacity)
{
    static const char *candidates[] = {
        "/usr/bin/bwrap", "/bin/bwrap", "/usr/local/bin/bwrap"
    };
    const char *path;
    size_t i;

    for (i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
        if (access(candidates[i], X_OK) == 0) {
            snprintf(out, capacity, "%s", candidates[i]);
            return true;
        }
    }
    path = getenv("PATH");
    if (path == NULL) {
        return false;
    }
    while (*path != '\0') {
        const char *colon = strchr(path, ':');
        size_t length = colon != NULL ? (size_t)(colon - path) : strlen(path);
        char candidate[WSANDBOX_PATH_CAP];

        if (length > 0 && length < sizeof(candidate)
            && length + sizeof("/bwrap") <= sizeof(candidate)) {
            memcpy(candidate, path, length);
            candidate[length] = '\0';
            strncat(candidate, "/bwrap", sizeof(candidate) - length - 1);
            if (access(candidate, X_OK) == 0) {
                snprintf(out, capacity, "%s", candidate);
                return true;
            }
        }
        if (colon == NULL) {
            break;
        }
        path = colon + 1;
    }
    return false;
}

/*
 * 引擎的 libc++16 运行时在 RUNPATH 指向的目录里（不一定在 /usr）。
 * dl_iterate_phdr 给出的 dlpi_name 就是动态链接器实际打开的名字，
 * 例如 /home/x/.local/opt/llvm16/usr/lib/x86_64-linux-gnu/libc++.so.1，
 * 把每个非系统库所在目录只读挂进沙箱。
 */
static void common_parent(const char *first, const char *second,
                          char *out, size_t capacity)
{
    size_t index = 0;
    size_t mark = 0;

    while (first[index] != '\0' && first[index] == second[index]) {
        if (first[index] == '/') {
            mark = index;
        }
        index++;
    }
    if (first[index] == '\0' && second[index] == '\0') {
        snprintf(out, capacity, "%s", first);
        return;
    }
    if (mark == 0 || mark >= capacity) {
        out[0] = '\0';
        return;
    }
    snprintf(out, capacity, "%.*s", (int)mark, first);
}

static int add_runtime_lib_mounts(struct dl_phdr_info *info, size_t size,
                                  void *opaque)
{
    struct wsandbox_args *args = opaque;
    char directory[WSANDBOX_PATH_CAP];
    char resolved[WSANDBOX_PATH_CAP];
    char resolved_dir[WSANDBOX_PATH_CAP];
    char common[WSANDBOX_PATH_CAP];
    char real[PATH_MAX];
    char *slash;
    const char *name = info->dlpi_name;

    (void)size;
    if (name == NULL || name[0] != '/'
        || path_under(name, "/usr") || path_under(name, "/lib")
        || path_under(name, "/lib64")
        || strlen(name) >= sizeof(directory)) {
        return 0;
    }
    snprintf(directory, sizeof(directory), "%s", name);
    slash = strrchr(directory, '/');
    if (slash == NULL || slash == directory) {
        return 0;
    }
    *slash = '\0';
    if (realpath(name, real) == NULL) {
        add_ro_bind(args, directory);
        return 0;
    }
    snprintf(resolved, sizeof(resolved), "%s", real);
    slash = strrchr(resolved, '/');
    if (slash == NULL || slash == resolved) {
        add_ro_bind(args, directory);
        return 0;
    }
    *slash = '\0';
    snprintf(resolved_dir, sizeof(resolved_dir), "%s", resolved);
    common_parent(directory, resolved_dir, common, sizeof(common));
    if (common[0] != '\0') {
        add_ro_bind(args, common);
    } else {
        add_ro_bind(args, directory);
        add_ro_bind(args, resolved_dir);
    }
    return 0;
}

static void self_dir(const char *self_exe, char *out, size_t capacity)
{
    char buffer[WSANDBOX_PATH_CAP];
    char *slash;

    out[0] = '\0';
    if (!is_absolute(self_exe)
        || strlen(self_exe) >= sizeof(buffer)) {
        return;
    }
    snprintf(buffer, sizeof(buffer), "%s", self_exe);
    slash = strrchr(buffer, '/');
    if (slash == NULL || slash == buffer) {
        return;
    }
    *slash = '\0';
    snprintf(out, capacity, "%s", buffer);
}

/*
 * cBPF：只拦截 socket(AF_INET) / socket(AF_INET6)，返回 EPERM；
 * 其余系统调用（包括 AF_UNIX 的 socket）放行。
 *
 * 指令下标与跳转偏移必须和下面数组一致：
 *   0 ld arch
 *   1 jeq X86_64 -> 2 / 否则 -> 8 (EPERM)
 *   2 ld nr
 *   3 jeq socket -> 4 / 否则 -> 7 (allow)
 *   4 ld args[0]
 *   5 jeq AF_INET  -> 8 / 否则 -> 6
 *   6 jeq AF_INET6 -> 8 / 否则 -> 7
 *   7 allow
 *   8 errno(EPERM)
 */
static int create_filter_fd(void)
{
    struct sock_filter filter[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS,
                 offsetof(struct seccomp_data, arch)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, AUDIT_ARCH_X86_64, 0, 6),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS,
                 offsetof(struct seccomp_data, nr)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_socket, 0, 3),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS,
                 offsetof(struct seccomp_data, args[0])),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, AF_INET, 2, 0),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, AF_INET6, 1, 0),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
        BPF_STMT(BPF_RET | BPF_K,
                 SECCOMP_RET_ERRNO | (EPERM & SECCOMP_RET_DATA))
    };
    size_t offset = 0;
    size_t total = sizeof(filter);
    int fd = -1;

#ifdef MFD_CLOEXEC
    fd = memfd_create("wetype-netfilter", MFD_CLOEXEC);
#endif
    if (fd < 0) {
        char template[] = "/tmp/wetype-netfilter-XXXXXX";

        fd = mkstemp(template);
        if (fd < 0) {
            return -1;
        }
        unlink(template);
        fcntl(fd, F_SETFD, FD_CLOEXEC);
    }
    while (offset < total) {
        ssize_t written = write(fd, (const char *)filter + offset,
                                total - offset);

        if (written < 0) {
            if (errno == EINTR) {
                continue;
            }
            close(fd);
            return -1;
        }
        offset += (size_t)written;
    }
    if (lseek(fd, 0, SEEK_SET) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static bool build_common(struct wsandbox_args *args, const char *bwrap,
                         int filter_fd, const char *self_exe,
                         const char *app, const char *cwd)
{
    char home[WSANDBOX_PATH_CAP];
    char directory[WSANDBOX_PATH_CAP];
    const char *value;

    if (!args_push(args, bwrap)
        || !args_push(args, "--unshare-net")
        || !args_push(args, "--unshare-pid")
        || !args_push(args, "--die-with-parent")
        || !args_push(args, "--new-session")
        || !args_push(args, "--proc") || !args_push(args, "/proc")
        || !args_push(args, "--dev") || !args_push(args, "/dev")
        || !args_push(args, "--tmpfs") || !args_push(args, "/tmp")) {
        return false;
    }
    /*
     * 可写目录放在 --tmpfs /tmp 之后（见 add_rw_bind 注释）。
     */
    value = getenv("HOME");
    if (is_absolute(value)) {
        if (!add_rw_bind(args, value)) {
            return false;
        }
    }
    if (!add_rw_bind(args, getenv("WETYPE_HOME"))
        || !add_rw_bind(args, getenv("XDG_DATA_HOME"))) {
        return false;
    }
    if (!add_ro_bind(args, "/usr")
        || !add_ro_bind(args, "/lib")
        || !add_ro_bind(args, "/lib64")) {
        return false;
    }
    if (!add_ro_bind(args, app)) {
        return false;
    }
    dl_iterate_phdr(add_runtime_lib_mounts, args);
    self_dir(self_exe, directory, sizeof(directory));
    if (directory[0] != '\0' && !add_ro_bind(args, directory)) {
        return false;
    }
    snprintf(home, sizeof(home), "%s", getenv("HOME") != NULL
                                           ? getenv("HOME") : "");
    if (is_absolute(cwd) && strcmp(cwd, "/") != 0
        && strcmp(cwd, home) != 0) {
        if (!add_ro_bind(args, cwd)) {
            return false;
        }
    }
    if (!args_push(args, "--seccomp")
        || !args_pushf(args, "%d", filter_fd)) {
        return false;
    }
    if (!args_push(args, "--chdir") || !args_push(args, cwd)) {
        return false;
    }
    return true;
}

static void child_setup_fds(int listen_fd, int status_fd, int pid_fd)
{
    int listen_copy = fcntl(listen_fd, F_DUPFD, 10);
    int status_copy = status_fd >= 0 ? fcntl(status_fd, F_DUPFD, 10) : -1;
    int pid_copy = pid_fd >= 0 ? fcntl(pid_fd, F_DUPFD, 10) : -1;

    if (listen_copy < 0
        || (status_fd >= 0 && status_copy < 0)
        || (pid_fd >= 0 && pid_copy < 0)) {
        _exit(127);
    }
    if (dup2(listen_copy, 3) < 0
        || (status_fd >= 0 && dup2(status_copy, 4) < 0)
        || (pid_fd >= 0 && dup2(pid_copy, 5) < 0)) {
        _exit(127);
    }
    close(listen_copy);
    if (status_copy >= 0) {
        close(status_copy);
    }
    if (pid_copy >= 0) {
        close(pid_copy);
    }
    fcntl(3, F_SETFD, 0);
    if (status_fd >= 0) {
        fcntl(4, F_SETFD, 0);
    }
    if (pid_fd >= 0) {
        fcntl(5, F_SETFD, 0);
    }
}

static bool add_worker_command(struct wsandbox_args *args,
                               const char *self_exe, const char *app,
                               long restarts, const char *host_netns,
                               bool sandbox, bool verbose)
{
    if (!args_push(args, self_exe)
        || !args_push(args, "host-worker")
        || !args_push(args, "--listen-fd") || !args_push(args, "3")
        || !args_push(args, "--status-fd") || !args_push(args, "4")
        || !args_push(args, "--pid-fd") || !args_push(args, "5")
        || !args_push(args, "--app") || !args_push(args, app)
        || !args_push(args, "--restarts")
        || !args_pushf(args, "%ld", restarts)) {
        return false;
    }
    if (sandbox) {
        if (!args_push(args, "--sandbox-launched")) {
            return false;
        }
        if (host_netns != NULL && host_netns[0] != '\0') {
            if (!args_push(args, "--host-netns")
                || !args_push(args, host_netns)) {
                return false;
            }
        }
    }
    if (verbose && !args_push(args, "--verbose")) {
        return false;
    }
    return true;
}

void wsandbox_probe(const char *self_exe, const char *app, bool verbose,
                    wsandbox_probe_result *out)
{
    struct wsandbox_args args;
    char bwrap[WSANDBOX_PATH_CAP];
    char cwd[WSANDBOX_PATH_CAP];
    int filter_fd;
    pid_t pid;
    int status = 0;

    memset(out, 0, sizeof(*out));
    if (!find_bwrap(bwrap, sizeof(bwrap))) {
        snprintf(out->reason, sizeof(out->reason),
                 "找不到 bwrap 可执行文件");
        return;
    }
    filter_fd = create_filter_fd();
    if (filter_fd < 0) {
        snprintf(out->reason, sizeof(out->reason),
                 "无法生成 seccomp 过滤器: %s", strerror(errno));
        return;
    }
    if (getcwd(cwd, sizeof(cwd)) == NULL) {
        snprintf(cwd, sizeof(cwd), "/");
    }
    args_init(&args);
    if (!build_common(&args, bwrap, filter_fd, self_exe, app, cwd)
        || !args_push(&args, "--")
        || !args_push(&args, self_exe)
        || !args_push(&args, "--help")) {
        snprintf(out->reason, sizeof(out->reason),
                 "无法构建 bwrap 参数");
        args_free(&args);
        close(filter_fd);
        return;
    }
    if (verbose) {
        int index;

        wlog_info("phase=sandbox step=probe bwrap=%s", bwrap);
        for (index = 0; index < args.count; index++) {
            wlog_info("phase=sandbox step=probe argv[%d]=%s", index,
                      args.items[index]);
        }
    }
    pid = fork();
    if (pid < 0) {
        snprintf(out->reason, sizeof(out->reason),
                 "fork 失败: %s", strerror(errno));
        args_free(&args);
        close(filter_fd);
        return;
    }
    if (pid == 0) {
        int null_fd = open("/dev/null", O_RDWR);

        if (null_fd >= 0) {
            dup2(null_fd, STDIN_FILENO);
            dup2(null_fd, STDOUT_FILENO);
            dup2(null_fd, STDERR_FILENO);
            if (null_fd > STDERR_FILENO) {
                close(null_fd);
            }
        }
        /* bwrap 需要能读到过滤器 fd，清除 CLOEXEC。 */
        fcntl(filter_fd, F_SETFD, 0);
        execv(bwrap, args.items);
        _exit(127);
    }
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) {
            status = 0;
            break;
        }
    }
    close(filter_fd);
    args_free(&args);
    if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
        out->available = true;
        return;
    }
    snprintf(out->reason, sizeof(out->reason),
             "bwrap 预检失败（status=%d），按 --no-sandbox 继续", status);
}

pid_t wsandbox_spawn(const char *self_exe, const char *app,
                     int listen_fd, int status_fd, int pid_fd,
                     long restarts, const char *host_netns,
                     bool sandbox, bool verbose)
{
    struct wsandbox_args args;
    char bwrap[WSANDBOX_PATH_CAP];
    char cwd[WSANDBOX_PATH_CAP];
    int filter_fd = -1;
    pid_t pid;

    if (listen_fd < 0) {
        errno = EINVAL;
        return -1;
    }
    if (getcwd(cwd, sizeof(cwd)) == NULL) {
        snprintf(cwd, sizeof(cwd), "/");
    }
    args_init(&args);
    if (sandbox) {
        if (!find_bwrap(bwrap, sizeof(bwrap))) {
            errno = ENOENT;
            args_free(&args);
            return -1;
        }
        filter_fd = create_filter_fd();
        if (filter_fd < 0) {
            args_free(&args);
            return -1;
        }
        {
            int copy = fcntl(filter_fd, F_DUPFD, 10);

            close(filter_fd);
            if (copy < 0) {
                args_free(&args);
                return -1;
            }
            filter_fd = copy;
        }
        /*
         * 本机 bubblewrap 0.11.1 默认继承非 CLOEXEC 的 fd（没有
         * --preserve-fds 选项），子进程在 exec 前把 3/4/5 的 CLOEXEC
         * 清掉即可。
         */
        if (!build_common(&args, bwrap, filter_fd, self_exe, app, cwd)
            || !args_push(&args, "--")
            || !add_worker_command(&args, self_exe, app, restarts,
                                   host_netns, true, verbose)) {
            close(filter_fd);
            args_free(&args);
            errno = EINVAL;
            return -1;
        }
    } else {
        if (!add_worker_command(&args, self_exe, app, restarts,
                                host_netns, false, verbose)) {
            args_free(&args);
            errno = EINVAL;
            return -1;
        }
    }
    pid = fork();
    if (pid < 0) {
        if (filter_fd >= 0) {
            close(filter_fd);
        }
        args_free(&args);
        return -1;
    }
    if (pid == 0) {
        /*
         * 监督进程意外死亡（含 SIGKILL）时不能留下引擎孤儿进程：
         * 直接 exec 模式下这里就是引擎进程；沙箱模式下是 bwrap 壳。
         */
        prctl(PR_SET_PDEATHSIG, SIGKILL);
        child_setup_fds(listen_fd, status_fd, pid_fd);
        if (sandbox) {
            fcntl(filter_fd, F_SETFD, 0);
            execv(bwrap, args.items);
        } else {
            execv(self_exe, args.items);
        }
        _exit(127);
    }
    if (filter_fd >= 0) {
        close(filter_fd);
    }
    args_free(&args);
    return pid;
}
