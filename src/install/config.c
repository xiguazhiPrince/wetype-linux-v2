#include "install/install.h"

#include "install/internal.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

bool winstall_prefix_default(char *out, size_t cap)
{
    char home[WINSTALL_PATH_CAP];

    if (!wi_home(home, sizeof(home))) {
        return false;
    }
    return wi_join_path(out, cap, home, ".local");
}

bool winstall_registry_path(char *out, size_t cap)
{
    char config_home[WINSTALL_PATH_CAP];
    char directory[WINSTALL_PATH_CAP];

    if (!wi_config_home(config_home, sizeof(config_home))
        || !wi_join_path(directory, sizeof(directory), config_home,
                         "wetype-linux")) {
        return false;
    }
    return wi_join_path(out, cap, directory, "install-prefix");
}

bool winstall_prefix_absolute(const char *raw, char *out, size_t cap)
{
    char expanded[WINSTALL_PATH_CAP];
    char cwd[WINSTALL_PATH_CAP];
    size_t length;

    if (raw == NULL || out == NULL || cap == 0 || raw[0] == '\0') {
        return false;
    }
    if (raw[0] == '~' && (raw[1] == '/' || raw[1] == '\0')) {
        char home[WINSTALL_PATH_CAP];

        if (!wi_home(home, sizeof(home))) {
            return false;
        }
        if (raw[1] == '\0') {
            if (snprintf(expanded, sizeof(expanded), "%s", home) <= 0) {
                return false;
            }
        } else if (snprintf(expanded, sizeof(expanded), "%s%s", home,
                            raw + 1) <= 0) {
            return false;
        }
    } else if (snprintf(expanded, sizeof(expanded), "%s", raw) <= 0) {
        return false;
    }
    if (strlen(expanded) >= sizeof(expanded)) {
        return false;
    }
    if (expanded[0] == '/') {
        if (snprintf(out, cap, "%s", expanded) <= 0) {
            return false;
        }
    } else {
        if (getcwd(cwd, sizeof(cwd)) == NULL) {
            return false;
        }
        if (snprintf(out, cap, "%s/%s", cwd, expanded) <= 0) {
            return false;
        }
    }
    length = strlen(out);
    while (length > 1 && out[length - 1] == '/') {
        out[--length] = '\0';
    }
    return true;
}

bool winstall_prefix_discover(char *out, size_t cap)
{
    char registry[WINSTALL_PATH_CAP];
    char *data = NULL;
    size_t size = 0;
    char *begin;
    char *end;

    if (winstall_registry_path(registry, sizeof(registry))
        && wi_read_file(registry, &data, &size)) {
        begin = data;
        while (*begin == ' ' || *begin == '\t' || *begin == '\n'
               || *begin == '\r') {
            begin++;
        }
        end = begin + strlen(begin);
        while (end > begin
               && (end[-1] == ' ' || end[-1] == '\t' || end[-1] == '\n'
                   || end[-1] == '\r')) {
            *--end = '\0';
        }
        if (begin[0] != '\0') {
            bool ok = winstall_prefix_absolute(begin, out, cap);

            free(data);
            if (ok) {
                return true;
            }
        } else {
            free(data);
        }
    }
    return winstall_prefix_default(out, cap);
}

bool winstall_config_path(const char *prefix, char *out, size_t cap)
{
    char share[WINSTALL_PATH_CAP];

    if (prefix == NULL || !wi_join_path(share, sizeof(share), prefix, "share")) {
        return false;
    }
    return wi_join_path(out, cap, share, "wetype-linux/config.json");
}

int winstall_config_read(const char *prefix, winstall_config *out)
{
    char path[WINSTALL_PATH_CAP];
    char *data = NULL;
    size_t size = 0;
    bool flag;

    if (out == NULL) {
        return WERR_INPUT;
    }
    memset(out, 0, sizeof(*out));
    if (prefix == NULL || prefix[0] == '\0'
        || !winstall_config_path(prefix, path, sizeof(path))
        || !wi_read_file(path, &data, &size)) {
        return WERR_INPUT;
    }
    if (!wi_json_get_string(data, "app_path", out->app_path,
                            sizeof(out->app_path))
        || out->app_path[0] == '\0') {
        free(data);
        return WERR_INPUT;
    }
    if (!wi_json_get_string(data, "prefix", out->prefix,
                            sizeof(out->prefix))
        || out->prefix[0] == '\0') {
        snprintf(out->prefix, sizeof(out->prefix), "%s", prefix);
    }
    if (!wi_json_get_string(data, "runtime_dir", out->runtime_dir,
                            sizeof(out->runtime_dir))
        || out->runtime_dir[0] == '\0') {
        char share[WINSTALL_PATH_CAP];

        if (wi_join_path(share, sizeof(share), prefix, "share")
            && wi_join_path(out->runtime_dir, sizeof(out->runtime_dir),
                            share, "wetype-linux/runtime")) {
            /* 已填充默认值。 */
        } else {
            out->runtime_dir[0] = '\0';
        }
    }
    if (!wi_json_get_string(data, "version", out->version,
                            sizeof(out->version))) {
        out->version[0] = '\0';
    }
    if (!wi_json_get_string(data, "mode", out->mode, sizeof(out->mode))
        || out->mode[0] == '\0') {
        snprintf(out->mode, sizeof(out->mode), "import");
    }
    if (!wi_json_get_long(data, "installed_at", &out->installed_at)) {
        out->installed_at = 0;
    }
    flag = true;
    if (!wi_json_get_bool(data, "plugin", &flag)) {
        flag = true;
    }
    out->plugin = flag;
    flag = true;
    if (!wi_json_get_bool(data, "autostart", &flag)) {
        flag = true;
    }
    out->autostart = flag;
    out->found = true;
    free(data);
    return WERR_OK;
}
