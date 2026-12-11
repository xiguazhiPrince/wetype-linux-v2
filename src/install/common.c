#include "install/internal.h"

#include "common/log.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

void wi_set_error(char *err, size_t err_cap, const char *fmt, ...)
{
    va_list va;

    if (err == NULL || err_cap == 0) {
        return;
    }
    va_start(va, fmt);
    vsnprintf(err, err_cap, fmt, va);
    va_end(va);
}

/* ------------------------------------------------------------------ */
/* 路径                                                                */
/* ------------------------------------------------------------------ */

bool wi_home(char *out, size_t cap)
{
    const char *home = getenv("HOME");

    if (out == NULL || cap == 0 || home == NULL || home[0] != '/') {
        return false;
    }
    return snprintf(out, cap, "%s", home) > 0;
}

bool wi_config_home(char *out, size_t cap)
{
    const char *xdg = getenv("XDG_CONFIG_HOME");
    char home[WINSTALL_PATH_CAP];

    if (out == NULL || cap == 0) {
        return false;
    }
    if (xdg != NULL && xdg[0] == '/') {
        return snprintf(out, cap, "%s", xdg) > 0;
    }
    if (!wi_home(home, sizeof(home))) {
        return false;
    }
    return snprintf(out, cap, "%s/.config", home) > 0;
}

bool wi_paths_resolve(winstall_paths *paths, char *err, size_t err_cap)
{
    if (paths == NULL) {
        wi_set_error(err, err_cap, "内部错误：paths 为空");
        return false;
    }
    memset(paths, 0, sizeof(*paths));
    if (!wi_home(paths->home, sizeof(paths->home))) {
        wi_set_error(err, err_cap, "HOME 未设置或不是绝对路径");
        return false;
    }
    if (!wi_config_home(paths->config_home, sizeof(paths->config_home))) {
        wi_set_error(err, err_cap,
                     "无法确定 XDG_CONFIG_HOME（HOME=%s）", paths->home);
        return false;
    }
    {
        const char *data = getenv("XDG_DATA_HOME");

        if (data != NULL && data[0] == '/') {
            if (snprintf(paths->data_home, sizeof(paths->data_home), "%s",
                         data) <= 0) {
                wi_set_error(err, err_cap, "XDG_DATA_HOME 路径过长");
                return false;
            }
        } else if (!wi_join_path(paths->data_home, sizeof(paths->data_home),
                                 paths->home, ".local/share")) {
            wi_set_error(err, err_cap, "用户数据目录路径过长");
            return false;
        }
    }
    if (!wi_join_path(paths->lib_dir, sizeof(paths->lib_dir), paths->home,
                      ".local/lib/fcitx5")
        || !wi_join_path(paths->addon_dir, sizeof(paths->addon_dir),
                         paths->home, ".local/share/fcitx5/addon")
        || !wi_join_path(paths->plugin_so, sizeof(paths->plugin_so),
                         paths->lib_dir, "wetype.so")
        || !wi_join_path(paths->plugin_conf, sizeof(paths->plugin_conf),
                         paths->addon_dir, "wetype.conf")
        || !wi_join_path(paths->ibus_component_dir,
                         sizeof(paths->ibus_component_dir), paths->data_home,
                         "ibus/component")
        || !wi_join_path(paths->ibus_component,
                         sizeof(paths->ibus_component),
                         paths->ibus_component_dir, "wetype.xml")
        || !wi_join_path(paths->env_dir, sizeof(paths->env_dir),
                         paths->config_home, "environment.d")
        || !wi_join_path(paths->env_file, sizeof(paths->env_file),
                         paths->env_dir, "wetype-fcitx5.conf")
        || !wi_join_path(paths->ibus_env_file,
                         sizeof(paths->ibus_env_file), paths->env_dir,
                         "wetype-ibus.conf")
        || !wi_join_path(paths->unit_dir, sizeof(paths->unit_dir),
                         paths->config_home, "systemd/user")
        || !wi_join_path(paths->unit_file, sizeof(paths->unit_file),
                         paths->unit_dir, "wetype-host.service")
        || !wi_join_path(paths->unit_wants, sizeof(paths->unit_wants),
                         paths->unit_dir,
                         "default.target.wants/wetype-host.service")) {
        wi_set_error(err, err_cap, "用户目录路径过长");
        return false;
    }
    return true;
}

bool wi_join_path(char *out, size_t cap, const char *dir, const char *name)
{
    int written;

    if (out == NULL || cap == 0 || dir == NULL || name == NULL) {
        return false;
    }
    written = snprintf(out, cap, "%s/%s", dir, name);
    return written > 0 && (size_t)written < cap;
}

bool wi_is_dir(const char *path)
{
    struct stat st;

    return path != NULL && stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

bool wi_is_regular(const char *path)
{
    struct stat st;

    return path != NULL && stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

bool wi_is_executable(const char *path)
{
    struct stat st;

    return path != NULL && stat(path, &st) == 0 && S_ISREG(st.st_mode)
           && (st.st_mode & (S_IXUSR | S_IXGRP | S_IXOTH)) != 0;
}

bool wi_path_exists(const char *path)
{
    struct stat st;

    return path != NULL && lstat(path, &st) == 0;
}

/* ------------------------------------------------------------------ */
/* 文件                                                                */
/* ------------------------------------------------------------------ */

bool wi_mkdirs(const char *path, char *err, size_t err_cap)
{
    char buffer[WINSTALL_PATH_CAP];
    char *slash;

    if (path == NULL || path[0] == '\0') {
        wi_set_error(err, err_cap, "目录路径为空");
        return false;
    }
    if (strlen(path) >= sizeof(buffer)) {
        wi_set_error(err, err_cap, "目录路径过长: %s", path);
        return false;
    }
    snprintf(buffer, sizeof(buffer), "%s", path);
    for (slash = buffer + 1; *slash != '\0'; slash++) {
        if (*slash != '/') {
            continue;
        }
        *slash = '\0';
        if (mkdir(buffer, 0775) != 0 && errno != EEXIST) {
            int saved = errno;

            wi_set_error(err, err_cap, "创建目录失败: %s: %s", buffer,
                         strerror(saved));
            return false;
        }
        *slash = '/';
    }
    if (mkdir(buffer, 0775) != 0 && errno != EEXIST) {
        int saved = errno;

        wi_set_error(err, err_cap, "创建目录失败: %s: %s", buffer,
                     strerror(saved));
        return false;
    }
    if (!wi_is_dir(path)) {
        wi_set_error(err, err_cap, "路径不是目录: %s", path);
        return false;
    }
    return true;
}

bool wi_read_file(const char *path, char **data, size_t *size_out)
{
    FILE *file;
    long size;
    char *buffer;
    size_t read_size;

    if (path == NULL || data == NULL || size_out == NULL) {
        return false;
    }
    file = fopen(path, "rb");
    if (file == NULL) {
        return false;
    }
    if (fseek(file, 0, SEEK_END) != 0) {
        fclose(file);
        return false;
    }
    size = ftell(file);
    if (size < 0 || fseek(file, 0, SEEK_SET) != 0) {
        fclose(file);
        return false;
    }
    buffer = malloc((size_t)size + 1);
    if (buffer == NULL) {
        fclose(file);
        return false;
    }
    read_size = fread(buffer, 1, (size_t)size, file);
    if (ferror(file)) {
        free(buffer);
        fclose(file);
        return false;
    }
    fclose(file);
    buffer[read_size] = '\0';
    *data = buffer;
    *size_out = read_size;
    return true;
}

static void dirname_in_place(char *path)
{
    char *slash = strrchr(path, '/');

    if (slash == NULL) {
        path[0] = '.';
        path[1] = '\0';
    } else if (slash == path) {
        path[1] = '\0';
    } else {
        *slash = '\0';
    }
}

bool wi_write_atomic(const char *path, const void *data, size_t length,
                     mode_t mode, char *err, size_t err_cap)
{
    char directory[WINSTALL_PATH_CAP];
    char temp[WINSTALL_PATH_CAP];
    const char *bytes = (const char *)data;
    size_t written = 0;
    int fd;

    if (path == NULL || (data == NULL && length > 0)) {
        wi_set_error(err, err_cap, "内部错误：写入参数为空");
        return false;
    }
    if (strlen(path) >= sizeof(directory)) {
        wi_set_error(err, err_cap, "写入路径过长: %s", path);
        return false;
    }
    snprintf(directory, sizeof(directory), "%s", path);
    dirname_in_place(directory);
    if (snprintf(temp, sizeof(temp), "%s.tmp.%ld", path, (long)getpid())
        <= 0
        || strlen(temp) >= sizeof(temp)) {
        wi_set_error(err, err_cap, "临时文件路径过长: %s", path);
        return false;
    }
    fd = open(temp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) {
        int saved = errno;

        wi_set_error(err, err_cap, "打开临时文件失败: %s: %s", temp,
                     strerror(saved));
        return false;
    }
    while (written < length) {
        ssize_t chunk = write(fd, bytes + written, length - written);

        if (chunk < 0) {
            int saved = errno;

            if (saved == EINTR) {
                continue;
            }
            close(fd);
            unlink(temp);
            wi_set_error(err, err_cap, "写入失败: %s: %s", temp,
                         strerror(saved));
            return false;
        }
        written += (size_t)chunk;
    }
    if (fchmod(fd, mode) != 0) {
        int saved = errno;

        close(fd);
        unlink(temp);
        wi_set_error(err, err_cap, "设置权限失败: %s: %s", temp,
                     strerror(saved));
        return false;
    }
    if (close(fd) != 0) {
        int saved = errno;

        unlink(temp);
        wi_set_error(err, err_cap, "关闭文件失败: %s: %s", temp,
                     strerror(saved));
        return false;
    }
    if (rename(temp, path) != 0) {
        int saved = errno;

        unlink(temp);
        wi_set_error(err, err_cap, "替换文件失败: %s: %s", path,
                     strerror(saved));
        return false;
    }
    return true;
}

bool wi_copy_file(const char *src, const char *dst, mode_t mode, char *err,
                  size_t err_cap)
{
    char resolved_src[PATH_MAX];
    char resolved_dst[PATH_MAX];
    char directory[WINSTALL_PATH_CAP];
    char temp[WINSTALL_PATH_CAP];
    unsigned char *buffer = NULL;
    int in = -1;
    int out = -1;
    bool ok = false;

    if (src == NULL || dst == NULL) {
        wi_set_error(err, err_cap, "内部错误：复制路径为空");
        return false;
    }
    if (realpath(src, resolved_src) != NULL && realpath(dst, resolved_dst)
        != NULL && strcmp(resolved_src, resolved_dst) == 0) {
        if (chmod(dst, mode) != 0) {
            int saved = errno;

            wi_set_error(err, err_cap, "设置权限失败: %s: %s", dst,
                         strerror(saved));
            return false;
        }
        return true;
    }
    if (strlen(dst) >= sizeof(directory)) {
        wi_set_error(err, err_cap, "目标路径过长: %s", dst);
        return false;
    }
    snprintf(directory, sizeof(directory), "%s", dst);
    dirname_in_place(directory);
    if (snprintf(temp, sizeof(temp), "%s.tmp.%ld", dst, (long)getpid()) <= 0
        || strlen(temp) >= sizeof(temp)) {
        wi_set_error(err, err_cap, "临时文件路径过长: %s", dst);
        return false;
    }
    buffer = malloc(1u << 18);
    if (buffer == NULL) {
        wi_set_error(err, err_cap, "内存不足");
        return false;
    }
    in = open(src, O_RDONLY | O_CLOEXEC);
    if (in < 0) {
        int saved = errno;

        wi_set_error(err, err_cap, "打开源文件失败: %s: %s", src,
                     strerror(saved));
        goto done;
    }
    out = open(temp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (out < 0) {
        int saved = errno;

        wi_set_error(err, err_cap, "创建临时文件失败: %s: %s", temp,
                     strerror(saved));
        goto done;
    }
    for (;;) {
        ssize_t read_size = read(in, buffer, 1u << 18);
        ssize_t written = 0;

        if (read_size < 0) {
            int saved = errno;

            if (saved == EINTR) {
                continue;
            }
            wi_set_error(err, err_cap, "读取失败: %s: %s", src,
                         strerror(saved));
            goto done;
        }
        if (read_size == 0) {
            break;
        }
        while (written < read_size) {
            ssize_t chunk = write(out, buffer + written,
                                  (size_t)(read_size - written));

            if (chunk < 0) {
                int saved = errno;

                if (saved == EINTR) {
                    continue;
                }
                wi_set_error(err, err_cap, "写入失败: %s: %s", temp,
                             strerror(saved));
                goto done;
            }
            written += chunk;
        }
    }
    if (fchmod(out, mode) != 0) {
        int saved = errno;

        wi_set_error(err, err_cap, "设置权限失败: %s: %s", temp,
                     strerror(saved));
        goto done;
    }
    if (close(out) != 0) {
        int saved = errno;

        out = -1;
        wi_set_error(err, err_cap, "关闭文件失败: %s: %s", temp,
                     strerror(saved));
        goto done;
    }
    out = -1;
    if (rename(temp, dst) != 0) {
        int saved = errno;

        wi_set_error(err, err_cap, "替换文件失败: %s: %s", dst,
                     strerror(saved));
        goto done;
    }
    ok = true;

done:
    if (in >= 0) {
        close(in);
    }
    if (out >= 0) {
        close(out);
        unlink(temp);
    }
    if (!ok) {
        unlink(temp);
    }
    free(buffer);
    return ok;
}

bool wi_copy_tree(const char *src, const char *dst, char *err, size_t err_cap)
{
    DIR *directory;
    struct dirent *entry;

    if (!wi_is_dir(src)) {
        wi_set_error(err, err_cap, "源目录不存在: %s", src);
        return false;
    }
    if (!wi_mkdirs(dst, err, err_cap)) {
        return false;
    }
    directory = opendir(src);
    if (directory == NULL) {
        int saved = errno;

        wi_set_error(err, err_cap, "打开目录失败: %s: %s", src,
                     strerror(saved));
        return false;
    }
    while ((entry = readdir(directory)) != NULL) {
        char child_src[WINSTALL_PATH_CAP];
        char child_dst[WINSTALL_PATH_CAP];
        struct stat st;

        if (strcmp(entry->d_name, ".") == 0
            || strcmp(entry->d_name, "..") == 0) {
            continue;
        }
        if (!wi_join_path(child_src, sizeof(child_src), src, entry->d_name)
            || !wi_join_path(child_dst, sizeof(child_dst), dst,
                             entry->d_name)) {
            closedir(directory);
            wi_set_error(err, err_cap, "路径过长: %s/%s", src,
                         entry->d_name);
            return false;
        }
        if (lstat(child_src, &st) != 0) {
            int saved = errno;

            closedir(directory);
            wi_set_error(err, err_cap, "读取文件信息失败: %s: %s", child_src,
                         strerror(saved));
            return false;
        }
        if (S_ISDIR(st.st_mode)) {
            if (!wi_copy_tree(child_src, child_dst, err, err_cap)) {
                closedir(directory);
                return false;
            }
        } else if (S_ISREG(st.st_mode)) {
            if (!wi_copy_file(child_src, child_dst, 0644, err, err_cap)) {
                closedir(directory);
                return false;
            }
        } else {
            closedir(directory);
            wi_set_error(err, err_cap,
                         "不支持的条目类型（符号链接/设备）: %s", child_src);
            return false;
        }
    }
    closedir(directory);
    return true;
}

bool wi_remove_file(const char *path, bool *removed, char *err,
                    size_t err_cap)
{
    struct stat st;

    if (removed != NULL) {
        *removed = false;
    }
    if (path == NULL || path[0] == '\0') {
        return true;
    }
    if (lstat(path, &st) != 0) {
        if (errno == ENOENT) {
            return true;
        }
        wi_set_error(err, err_cap, "读取失败: %s: %s", path, strerror(errno));
        return false;
    }
    if (S_ISDIR(st.st_mode)) {
        wi_set_error(err, err_cap, "目标是目录，不能按文件删除: %s", path);
        return false;
    }
    if (unlink(path) != 0) {
        int saved = errno;

        wi_set_error(err, err_cap, "删除失败: %s: %s", path,
                     strerror(saved));
        return false;
    }
    if (removed != NULL) {
        *removed = true;
    }
    return true;
}

bool wi_remove_tree(const char *path, bool *removed, char *err,
                    size_t err_cap)
{
    struct stat st;
    DIR *directory;
    struct dirent *entry;

    if (removed != NULL) {
        *removed = false;
    }
    if (path == NULL || path[0] == '\0') {
        return true;
    }
    if (lstat(path, &st) != 0) {
        if (errno == ENOENT) {
            return true;
        }
        wi_set_error(err, err_cap, "读取失败: %s: %s", path, strerror(errno));
        return false;
    }
    if (!S_ISDIR(st.st_mode)) {
        return wi_remove_file(path, removed, err, err_cap);
    }
    directory = opendir(path);
    if (directory == NULL) {
        int saved = errno;

        wi_set_error(err, err_cap, "打开目录失败: %s: %s", path,
                     strerror(saved));
        return false;
    }
    while ((entry = readdir(directory)) != NULL) {
        char child[WINSTALL_PATH_CAP];
        bool child_removed = false;

        if (strcmp(entry->d_name, ".") == 0
            || strcmp(entry->d_name, "..") == 0) {
            continue;
        }
        if (!wi_join_path(child, sizeof(child), path, entry->d_name)) {
            closedir(directory);
            wi_set_error(err, err_cap, "路径过长: %s/%s", path,
                         entry->d_name);
            return false;
        }
        if (!wi_remove_tree(child, &child_removed, err, err_cap)) {
            closedir(directory);
            return false;
        }
    }
    closedir(directory);
    if (rmdir(path) != 0) {
        int saved = errno;

        if (saved == ENOENT) {
            return true;
        }
        wi_set_error(err, err_cap, "删除目录失败: %s: %s", path,
                     strerror(saved));
        return false;
    }
    if (removed != NULL) {
        *removed = true;
    }
    return true;
}

/* ------------------------------------------------------------------ */
/* JSON                                                                */
/* ------------------------------------------------------------------ */

void wi_json_write_string(FILE *stream, const char *value)
{
    const unsigned char *p = (const unsigned char *)(value != NULL ? value : "");

    fputc('"', stream);
    for (; *p != '\0'; p++) {
        switch (*p) {
        case '"':
            fputs("\\\"", stream);
            break;
        case '\\':
            fputs("\\\\", stream);
            break;
        case '\b':
            fputs("\\b", stream);
            break;
        case '\f':
            fputs("\\f", stream);
            break;
        case '\n':
            fputs("\\n", stream);
            break;
        case '\r':
            fputs("\\r", stream);
            break;
        case '\t':
            fputs("\\t", stream);
            break;
        default:
            if (*p < 0x20) {
                fprintf(stream, "\\u%04x", (unsigned)*p);
            } else {
                fputc((int)*p, stream);
            }
            break;
        }
    }
    fputc('"', stream);
}

const char *wi_json_field(const char *json, const char *key)
{
    char pattern[128];
    const char *p;

    if (json == NULL || key == NULL) {
        return NULL;
    }
    if (snprintf(pattern, sizeof(pattern), "\"%s\"", key) <= 0) {
        return NULL;
    }
    p = strstr(json, pattern);
    if (p == NULL) {
        return NULL;
    }
    p += strlen(pattern);
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') {
        p++;
    }
    if (*p != ':') {
        return NULL;
    }
    p++;
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') {
        p++;
    }
    return p;
}

static size_t json_put_utf8(char *out, size_t cap, unsigned codepoint)
{
    if (codepoint < 0x80) {
        if (cap > 0) {
            out[0] = (char)codepoint;
        }
        return 1;
    }
    if (codepoint < 0x800) {
        if (cap > 1) {
            out[0] = (char)(0xc0 | (codepoint >> 6));
            out[1] = (char)(0x80 | (codepoint & 0x3f));
        }
        return 2;
    }
    if (cap > 2) {
        out[0] = (char)(0xe0 | (codepoint >> 12));
        out[1] = (char)(0x80 | ((codepoint >> 6) & 0x3f));
        out[2] = (char)(0x80 | (codepoint & 0x3f));
    }
    return 3;
}

static bool json_parse_hex4(const char *p, unsigned *out)
{
    unsigned value = 0;
    int i;

    for (i = 0; i < 4; i++) {
        char c = p[i];

        value <<= 4;
        if (c >= '0' && c <= '9') {
            value |= (unsigned)(c - '0');
        } else if (c >= 'a' && c <= 'f') {
            value |= (unsigned)(c - 'a' + 10);
        } else if (c >= 'A' && c <= 'F') {
            value |= (unsigned)(c - 'A' + 10);
        } else {
            return false;
        }
    }
    *out = value;
    return true;
}

bool wi_json_get_string(const char *json, const char *key, char *out,
                        size_t out_cap)
{
    const char *p = wi_json_field(json, key);
    size_t used = 0;

    if (p == NULL || out == NULL || out_cap == 0 || *p != '"') {
        return false;
    }
    p++;
    while (*p != '\0' && *p != '"') {
        char decoded[4];
        size_t decoded_len = 1;

        if (*p == '\\' && p[1] != '\0') {
            p++;
            switch (*p) {
            case 'n':
                decoded[0] = '\n';
                break;
            case 'r':
                decoded[0] = '\r';
                break;
            case 't':
                decoded[0] = '\t';
                break;
            case 'b':
                decoded[0] = '\b';
                break;
            case 'f':
                decoded[0] = '\f';
                break;
            case 'u': {
                unsigned codepoint = 0;

                if (!json_parse_hex4(p + 1, &codepoint)) {
                    return false;
                }
                p += 4;
                decoded_len = json_put_utf8(decoded, sizeof(decoded),
                                            codepoint);
                break;
            }
            default:
                decoded[0] = *p;
                break;
            }
            p++;
        } else {
            decoded[0] = *p;
            p++;
        }
        if (decoded_len == 1) {
            if (used + 1 < out_cap) {
                out[used] = decoded[0];
            }
        } else {
            size_t i;

            for (i = 0; i < decoded_len; i++) {
                if (used + 1 < out_cap) {
                    out[used + i] = decoded[i];
                }
            }
        }
        used += decoded_len;
    }
    if (*p != '"') {
        return false;
    }
    out[used < out_cap ? used : out_cap - 1] = '\0';
    return true;
}

bool wi_json_get_bool(const char *json, const char *key, bool *out)
{
    const char *p = wi_json_field(json, key);

    if (p == NULL || out == NULL) {
        return false;
    }
    if (strncmp(p, "true", 4) == 0) {
        *out = true;
        return true;
    }
    if (strncmp(p, "false", 5) == 0) {
        *out = false;
        return true;
    }
    return false;
}

bool wi_json_get_long(const char *json, const char *key, long *out)
{
    const char *p = wi_json_field(json, key);
    char *end = NULL;
    long value;

    if (p == NULL || out == NULL) {
        return false;
    }
    value = strtol(p, &end, 10);
    if (end == p) {
        return false;
    }
    *out = value;
    return true;
}

/* ------------------------------------------------------------------ */
/* fcitx5 插件源与 systemd                                             */
/* ------------------------------------------------------------------ */

static bool first_existing(const char *const *candidates, size_t count,
                           char *out, size_t cap)
{
    size_t i;

    for (i = 0; i < count; i++) {
        if (candidates[i] != NULL && candidates[i][0] != '\0'
            && wi_is_regular(candidates[i])) {
            if (snprintf(out, cap, "%s", candidates[i]) <= 0
                || strlen(candidates[i]) >= cap) {
                return false;
            }
            return true;
        }
    }
    return false;
}

/* 当前可执行文件所在目录；读不到 /proc/self/exe 时返回空串。 */
static void exe_directory(char *out, size_t cap)
{
    char exe[WINSTALL_PATH_CAP];
    ssize_t length;
    char *slash;

    if (out == NULL || cap == 0) {
        return;
    }
    out[0] = '\0';
    length = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (length <= 0) {
        return;
    }
    exe[length] = '\0';
    if (snprintf(out, cap, "%s", exe) <= 0 || strlen(exe) >= cap) {
        out[0] = '\0';
        return;
    }
    slash = strrchr(out, '/');
    if (slash == NULL) {
        out[0] = '\0';
    } else if (slash == out) {
        out[1] = '\0';
    } else {
        *slash = '\0';
    }
}

/* 拼接路径后缀（不经过 snprintf，避免 -Wformat-truncation 噪音）。 */
static bool concat_path(char *out, size_t cap, const char *base,
                        const char *suffix)
{
    size_t base_length;
    size_t suffix_length;

    if (out == NULL || cap == 0 || base == NULL || suffix == NULL) {
        return false;
    }
    base_length = strlen(base);
    suffix_length = strlen(suffix);
    if (base_length + suffix_length + 1 > cap) {
        out[0] = '\0';
        return false;
    }
    memcpy(out, base, base_length);
    memcpy(out + base_length, suffix, suffix_length + 1);
    return true;
}

bool wi_find_plugin_sources(char *so, size_t so_cap, char *conf,
                            size_t conf_cap, char *err, size_t err_cap)
{
    char exe_dir[WINSTALL_PATH_CAP];
    char build_so[WINSTALL_PATH_CAP];
    char build_conf[WINSTALL_PATH_CAP];
    char root_so[WINSTALL_PATH_CAP];
    char root_conf[WINSTALL_PATH_CAP];
    char installed_so[WINSTALL_PATH_CAP];
    char installed_conf[WINSTALL_PATH_CAP];
    const char *so_candidates[5];
    const char *conf_candidates[5];
    winstall_paths paths;
    bool have_paths;
    size_t so_count = 0;
    size_t conf_count = 0;

    exe_directory(exe_dir, sizeof(exe_dir));
    if (exe_dir[0] != '\0') {
        (void)concat_path(build_so, sizeof(build_so), exe_dir,
                          "/fcitx5/wetype.so");
        (void)concat_path(build_conf, sizeof(build_conf), exe_dir,
                          "/../data/wetype.conf");
        (void)concat_path(root_so, sizeof(root_so), exe_dir,
                          "/build/fcitx5/wetype.so");
        (void)concat_path(root_conf, sizeof(root_conf), exe_dir,
                          "/data/wetype.conf");
    } else {
        build_so[0] = build_conf[0] = root_so[0] = root_conf[0] = '\0';
    }
    installed_so[0] = installed_conf[0] = '\0';
    have_paths = wi_paths_resolve(&paths, NULL, 0);
    if (have_paths) {
        snprintf(installed_so, sizeof(installed_so), "%s", paths.plugin_so);
        snprintf(installed_conf, sizeof(installed_conf), "%s",
                 paths.plugin_conf);
    }

    so_candidates[so_count++] = getenv("WETYPE_PLUGIN_SO");
    so_candidates[so_count++] = build_so;
    so_candidates[so_count++] = root_so;
    so_candidates[so_count++] = installed_so;
    so_candidates[so_count] = NULL;
    conf_candidates[conf_count++] = getenv("WETYPE_PLUGIN_CONF");
    conf_candidates[conf_count++] = build_conf;
    conf_candidates[conf_count++] = root_conf;
    conf_candidates[conf_count++] = installed_conf;
    conf_candidates[conf_count] = NULL;

    if (!first_existing(so_candidates, so_count, so, so_cap)) {
        wi_set_error(err, err_cap,
                     "找不到 fcitx5 插件 wetype.so（尝试: %s, %s, %s, %s）；"
                     "请先运行 make fcitx5，或用 --no-plugin 跳过",
                     so_candidates[0] != NULL ? so_candidates[0] : "-",
                     build_so[0] != '\0' ? build_so : "-",
                     root_so[0] != '\0' ? root_so : "-",
                     installed_so[0] != '\0' ? installed_so : "-");
        return false;
    }
    if (!first_existing(conf_candidates, conf_count, conf, conf_cap)) {
        wi_set_error(err, err_cap,
                     "找不到 fcitx5 addon 元数据 wetype.conf（尝试: %s, %s,"
                     " %s）；请先运行 make fcitx5，或用 --no-plugin 跳过",
                     build_conf[0] != '\0' ? build_conf : "-",
                     root_conf[0] != '\0' ? root_conf : "-",
                     installed_conf[0] != '\0' ? installed_conf : "-");
        return false;
    }
    return true;
}

bool wi_find_ibus_sources(const char *prefix, char *engine, size_t engine_cap,
                          char *xml, size_t xml_cap, char *err,
                          size_t err_cap)
{
    char exe_dir[WINSTALL_PATH_CAP];
    char build_engine[WINSTALL_PATH_CAP];
    char exe_engine[WINSTALL_PATH_CAP];
    char installed_engine[WINSTALL_PATH_CAP];
    char build_xml[WINSTALL_PATH_CAP];
    char exe_xml[WINSTALL_PATH_CAP];
    char installed_xml[WINSTALL_PATH_CAP];
    const char *engine_candidates[5];
    const char *xml_candidates[5];
    winstall_paths paths;
    size_t engine_count = 0;
    size_t xml_count = 0;

    build_engine[0] = exe_engine[0] = installed_engine[0] = '\0';
    build_xml[0] = exe_xml[0] = installed_xml[0] = '\0';
    exe_directory(exe_dir, sizeof(exe_dir));
    if (exe_dir[0] != '\0') {
        (void)concat_path(build_engine, sizeof(build_engine), exe_dir,
                          "/../tools/wetype-ibus");
        (void)concat_path(exe_engine, sizeof(exe_engine), exe_dir,
                          "/tools/wetype-ibus");
        (void)concat_path(build_xml, sizeof(build_xml), exe_dir,
                          "/../data/wetype-ibus.xml");
        (void)concat_path(exe_xml, sizeof(exe_xml), exe_dir,
                          "/data/wetype-ibus.xml");
    }
    if (prefix != NULL && prefix[0] == '/') {
        (void)concat_path(installed_engine, sizeof(installed_engine), prefix,
                          "/lib/wetype/ibus-engine-wetype");
    }
    if (wi_paths_resolve(&paths, NULL, 0)) {
        snprintf(installed_xml, sizeof(installed_xml), "%s",
                 paths.ibus_component);
    }

    engine_candidates[engine_count++] = getenv("WETYPE_IBUS_ENGINE");
    engine_candidates[engine_count++] = build_engine;
    engine_candidates[engine_count++] = exe_engine;
    engine_candidates[engine_count++] = installed_engine;
    engine_candidates[engine_count] = NULL;
    xml_candidates[xml_count++] = getenv("WETYPE_IBUS_XML");
    xml_candidates[xml_count++] = build_xml;
    xml_candidates[xml_count++] = exe_xml;
    xml_candidates[xml_count++] = installed_xml;
    xml_candidates[xml_count] = NULL;

    if (!first_existing(engine_candidates, engine_count, engine,
                        engine_cap)) {
        wi_set_error(
            err, err_cap,
            "找不到 IBus 引擎脚本（尝试: %s, %s, %s, %s）；请确认仓库的 "
            "tools/wetype-ibus 存在",
            engine_candidates[0] != NULL ? engine_candidates[0] : "-",
            build_engine[0] != '\0' ? build_engine : "-",
            exe_engine[0] != '\0' ? exe_engine : "-",
            installed_engine[0] != '\0' ? installed_engine : "-");
        return false;
    }
    if (!first_existing(xml_candidates, xml_count, xml, xml_cap)) {
        wi_set_error(
            err, err_cap,
            "找不到 IBus 组件描述模板（尝试: %s, %s, %s, %s）；请确认仓库的 "
            "data/wetype-ibus.xml 存在",
            xml_candidates[0] != NULL ? xml_candidates[0] : "-",
            build_xml[0] != '\0' ? build_xml : "-",
            exe_xml[0] != '\0' ? exe_xml : "-",
            installed_xml[0] != '\0' ? installed_xml : "-");
        return false;
    }
    return true;
}

static bool systemd_quote_arg(const char *value, char *out, size_t cap)
{
    static const char safe[] =
        "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789"
        "_@%+=:,./-";
    const unsigned char *p;
    size_t used = 0;
    bool needs_quote = false;

    for (p = (const unsigned char *)value; *p != '\0'; p++) {
        if (strchr(safe, (int)*p) == NULL) {
            needs_quote = true;
            break;
        }
    }
    if (!needs_quote) {
        if (snprintf(out, cap, "%s", value) <= 0
            || strlen(value) >= cap) {
            return false;
        }
        return true;
    }
    if (used + 1 < cap) {
        out[used++] = '"';
    }
    for (p = (const unsigned char *)value; *p != '\0'; p++) {
        const char *chunk = NULL;
        char single[2] = { (char)*p, '\0' };

        switch (*p) {
        case '"':
            chunk = "\\\"";
            break;
        case '\\':
            chunk = "\\\\";
            break;
        case '%':
            chunk = "%%";
            break;
        case '$':
            chunk = "$$";
            break;
        default:
            chunk = single;
            break;
        }
        if (used + strlen(chunk) + 2 > cap) {
            return false;
        }
        memcpy(out + used, chunk, strlen(chunk));
        used += strlen(chunk);
    }
    if (used + 2 > cap) {
        return false;
    }
    out[used++] = '"';
    out[used] = '\0';
    return true;
}

bool wi_write_systemd_unit(const char *prefix, const char *app_path,
                           const winstall_paths *paths, char *err,
                           size_t err_cap)
{
    char binary[WINSTALL_PATH_CAP];
    char quoted_binary[WINSTALL_PATH_CAP * 2];
    char quoted_app[WINSTALL_PATH_CAP * 2];
    char *content = NULL;
    size_t length = 0;
    FILE *stream;
    bool ok;

    if (!wi_join_path(binary, sizeof(binary), prefix, "bin/wetype")) {
        wi_set_error(err, err_cap, "可执行文件路径过长");
        return false;
    }
    if (!systemd_quote_arg(binary, quoted_binary, sizeof(quoted_binary))
        || !systemd_quote_arg(app_path, quoted_app, sizeof(quoted_app))) {
        wi_set_error(err, err_cap, "systemd ExecStart 参数过长");
        return false;
    }
    if (!wi_mkdirs(paths->unit_dir, err, err_cap)) {
        return false;
    }
    stream = open_memstream(&content, &length);
    if (stream == NULL) {
        wi_set_error(err, err_cap, "内存不足");
        return false;
    }
    fputs("[Unit]\nDescription=WeType Linux host\n[Service]\n", stream);
    fprintf(stream,
            "ExecStart=%s host --app %s --socket %%t/wetype-linux/host.sock\n",
            quoted_binary, quoted_app);
    fputs("Restart=on-failure\n[Install]\nWantedBy=default.target\n",
          stream);
    if (fclose(stream) != 0) {
        free(content);
        wi_set_error(err, err_cap, "生成 systemd unit 失败");
        return false;
    }
    ok = wi_write_atomic(paths->unit_file, content, length, 0644, err,
                         err_cap);
    free(content);
    return ok;
}

bool wi_systemctl_enable(char *err, size_t err_cap)
{
    pid_t pid;
    int status = 0;

    pid = fork();
    if (pid < 0) {
        wi_set_error(err, err_cap, "fork 失败: %s", strerror(errno));
        return false;
    }
    if (pid == 0) {
        int null_fd = open("/dev/null", O_WRONLY);

        if (null_fd >= 0) {
            dup2(null_fd, STDOUT_FILENO);
            dup2(null_fd, STDERR_FILENO);
            close(null_fd);
        }
        execlp("systemctl", "systemctl", "--user", "enable",
               "wetype-host.service", (char *)NULL);
        _exit(127);
    }
    for (;;) {
        pid_t waited = waitpid(pid, &status, 0);

        if (waited < 0) {
            if (errno == EINTR) {
                continue;
            }
            wi_set_error(err, err_cap, "等待 systemctl 失败: %s",
                         strerror(errno));
            return false;
        }
        break;
    }
    if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
        return true;
    }
    if (WIFEXITED(status) && WEXITSTATUS(status) == 127) {
        wi_set_error(err, err_cap,
                     "找不到 systemctl，未启用开机自启（unit 已写入，可手动"
                     " systemctl --user enable wetype-host.service）");
        return false;
    }
    wi_set_error(err, err_cap,
                 "systemctl --user enable 退出码 %d；unit 已写入，可手动启用",
                 WIFEXITED(status) ? WEXITSTATUS(status) : -1);
    return false;
}

bool wi_socket_connectable(const char *path, char *err, size_t err_cap)
{
    struct sockaddr_un address;
    int fd;
    int saved;

    if (path == NULL || strlen(path) >= sizeof(address.sun_path)) {
        wi_set_error(err, err_cap, "socket 路径为空或过长: %s",
                     path != NULL ? path : "");
        return false;
    }
    fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        wi_set_error(err, err_cap, "创建 AF_UNIX socket 失败: %s",
                     strerror(errno));
        return false;
    }
    memset(&address, 0, sizeof(address));
    address.sun_family = AF_UNIX;
    snprintf(address.sun_path, sizeof(address.sun_path), "%s", path);
    if (connect(fd, (const struct sockaddr *)&address, sizeof(address)) != 0) {
        saved = errno;
        close(fd);
        wi_set_error(err, err_cap, "连接失败: %s", strerror(saved));
        return false;
    }
    close(fd);
    return true;
}
