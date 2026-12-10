#include "common/util.h"

#include "common/log.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

uint32_t util_u32le(const uint8_t *p)
{
    return (uint32_t)p[0]
        | ((uint32_t)p[1] << 8)
        | ((uint32_t)p[2] << 16)
        | ((uint32_t)p[3] << 24);
}

uint32_t util_u32be(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24)
        | ((uint32_t)p[1] << 16)
        | ((uint32_t)p[2] << 8)
        | (uint32_t)p[3];
}

uint64_t util_u64le(const uint8_t *p)
{
    return (uint64_t)p[0]
        | ((uint64_t)p[1] << 8)
        | ((uint64_t)p[2] << 16)
        | ((uint64_t)p[3] << 24)
        | ((uint64_t)p[4] << 32)
        | ((uint64_t)p[5] << 40)
        | ((uint64_t)p[6] << 48)
        | ((uint64_t)p[7] << 56);
}

uint64_t util_u64be(const uint8_t *p)
{
    return ((uint64_t)p[0] << 56)
        | ((uint64_t)p[1] << 48)
        | ((uint64_t)p[2] << 40)
        | ((uint64_t)p[3] << 32)
        | ((uint64_t)p[4] << 24)
        | ((uint64_t)p[5] << 16)
        | ((uint64_t)p[6] << 8)
        | (uint64_t)p[7];
}

bool util_u64_add(uint64_t a, uint64_t b, uint64_t *out)
{
    if (UINT64_MAX - a < b) {
        return false;
    }
    *out = a + b;
    return true;
}

bool util_u64_mul(uint64_t a, uint64_t b, uint64_t *out)
{
    if (a != 0 && b > UINT64_MAX / a) {
        return false;
    }
    *out = a * b;
    return true;
}

bool util_u64_round_up(uint64_t value, uint64_t alignment, uint64_t *out)
{
    uint64_t remainder;

    if (alignment == 0) {
        return false;
    }
    remainder = value % alignment;
    if (remainder == 0) {
        *out = value;
        return true;
    }
    return util_u64_add(value, alignment - remainder, out);
}

size_t util_page_size(void)
{
    static size_t cached = 0;

    if (cached == 0) {
        long value = sysconf(_SC_PAGESIZE);

        cached = (value > 0) ? (size_t)value : (size_t)4096;
    }
    return cached;
}

int util_pread_full(int fd, void *buf, size_t len, uint64_t offset)
{
    size_t done = 0;
    uint8_t *bytes = (uint8_t *)buf;

    if (offset > (uint64_t)INT64_MAX
        || (uint64_t)len > (uint64_t)INT64_MAX - offset) {
        errno = EOVERFLOW;
        return -1;
    }

    while (done < len) {
        size_t chunk = len - done;
        ssize_t got;

        if (chunk > (size_t)(1u << 30)) {
            chunk = (size_t)(1u << 30);
        }
        got = pread(fd, bytes + done, chunk,
                    (off_t)(offset + (uint64_t)done));
        if (got < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (got == 0) {
            errno = EIO;
            return -1;
        }
        done += (size_t)got;
    }
    return 0;
}

uint8_t *util_read_alloc(int fd, uint64_t offset, uint64_t len)
{
    uint8_t *buffer;
    size_t alloc_size;

    if (len > (uint64_t)SIZE_MAX) {
        errno = EOVERFLOW;
        return NULL;
    }
    alloc_size = (len == 0) ? (size_t)1 : (size_t)len;
    buffer = (uint8_t *)malloc(alloc_size);
    if (buffer == NULL) {
        return NULL;
    }
    if (util_pread_full(fd, buffer, (size_t)len, offset) != 0) {
        int saved = errno;

        free(buffer);
        errno = saved;
        return NULL;
    }
    return buffer;
}

static bool copy_string(char *out, size_t out_size, const char *src)
{
    size_t len = strlen(src);

    if (len + 1 > out_size) {
        errno = ENAMETOOLONG;
        return false;
    }
    memcpy(out, src, len + 1);
    return true;
}

static bool join_path(char *out, size_t out_size, const char *dir,
                      const char *relative)
{
    int written = snprintf(out, out_size, "%s/%s", dir, relative);

    if (written < 0) {
        errno = EINVAL;
        return false;
    }
    if ((size_t)written >= out_size) {
        errno = ENAMETOOLONG;
        return false;
    }
    return true;
}

static bool expand_tilde(const char *path, char *out, size_t out_size)
{
    const char *home;
    int written;

    if (path[0] != '~' || (path[1] != '/' && path[1] != '\0')) {
        return copy_string(out, out_size, path);
    }

    home = getenv("HOME");
    if (home == NULL || home[0] == '\0') {
        errno = ENOENT;
        return false;
    }
    if (path[1] == '\0') {
        return copy_string(out, out_size, home);
    }

    written = snprintf(out, out_size, "%s%s", home, path + 1);
    if (written < 0) {
        errno = EINVAL;
        return false;
    }
    if ((size_t)written >= out_size) {
        errno = ENAMETOOLONG;
        return false;
    }
    return true;
}

bool util_path_resolve_app(const char *app, char *out, size_t out_size)
{
    char expanded[4096];
    struct stat st;

    if (app == NULL || app[0] == '\0' || out == NULL || out_size == 0) {
        errno = EINVAL;
        wlog_error("phase=resolve key=app detail=\"empty path or buffer\"");
        return false;
    }

    if (!expand_tilde(app, expanded, sizeof(expanded))) {
        int saved = errno;

        wlog_error("phase=resolve app=\"%s\" errno=%d detail=\"%s\"",
                   app, saved, strerror(saved));
        return false;
    }

    if (stat(expanded, &st) != 0) {
        int saved = errno;

        wlog_error("phase=resolve path=\"%s\" errno=%d detail=\"%s\"",
                   expanded, saved, strerror(saved));
        return false;
    }

    if (S_ISDIR(st.st_mode)) {
        char binary[4096];

        if (!join_path(binary, sizeof(binary), expanded,
                       "Contents/MacOS/WeType")) {
            int saved = errno;

            wlog_error("phase=resolve path=\"%s\" errno=%d detail=\"%s\"",
                       expanded, saved, strerror(saved));
            return false;
        }
        if (stat(binary, &st) != 0) {
            int saved = errno;

            wlog_error("phase=resolve binary=\"%s\" errno=%d detail=\"%s\"",
                       binary, saved, strerror(saved));
            return false;
        }
        if (!S_ISREG(st.st_mode)) {
            wlog_error("phase=resolve binary=\"%s\" detail=\"not a regular file\"",
                       binary);
            return false;
        }
        if (!copy_string(out, out_size, binary)) {
            int saved = errno;

            wlog_error("phase=resolve binary=\"%s\" errno=%d detail=\"%s\"",
                       binary, saved, strerror(saved));
            return false;
        }
        wlog_verbose("phase=resolve app=\"%s\" binary=\"%s\"", expanded, out);
        return true;
    }

    if (!S_ISREG(st.st_mode)) {
        wlog_error("phase=resolve path=\"%s\" detail=\"not a regular file\"",
                   expanded);
        return false;
    }
    if (!copy_string(out, out_size, expanded)) {
        int saved = errno;

        wlog_error("phase=resolve path=\"%s\" errno=%d detail=\"%s\"",
                   expanded, saved, strerror(saved));
        return false;
    }
    wlog_verbose("phase=resolve app=\"%s\" binary=\"%s\"", expanded, out);
    return true;
}
