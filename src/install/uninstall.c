#include "install/install.h"

#include "common/log.h"
#include "install/internal.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct {
    char prefix[WINSTALL_PATH_CAP];
    char runtime_dir[WINSTALL_PATH_CAP];
    char config_path[WINSTALL_PATH_CAP];
    char registry_path[WINSTALL_PATH_CAP];
    bool keep_config;
    char removed[32][WINSTALL_PATH_CAP];
    size_t removed_count;
    char kept[16][WINSTALL_PATH_CAP];
    size_t kept_count;
    char errors[16][WINSTALL_ERROR_CAP];
    size_t error_count;
    char warnings[8][WINSTALL_ERROR_CAP];
    size_t warning_count;
    bool ok;
} uninstall_state;

static void add_removed(uninstall_state *state, const char *path)
{
    if (state->removed_count >= 32) {
        return;
    }
    snprintf(state->removed[state->removed_count++], WINSTALL_PATH_CAP, "%s",
             path);
}

static void add_kept(uninstall_state *state, const char *path)
{
    if (state->kept_count >= 16) {
        return;
    }
    snprintf(state->kept[state->kept_count++], WINSTALL_PATH_CAP, "%s", path);
}

static void add_error(uninstall_state *state, const char *path,
                      const char *message)
{
    int written;

    if (state->error_count >= 16) {
        return;
    }
    written = snprintf(state->errors[state->error_count],
                       WINSTALL_ERROR_CAP, "%s: %s", path, message);
    if (written > 0) {
        state->error_count++;
    }
}

static void add_warning(uninstall_state *state, const char *path,
                        const char *message)
{
    int written;

    if (state->warning_count >= 8) {
        return;
    }
    written = snprintf(state->warnings[state->warning_count],
                       WINSTALL_ERROR_CAP, "%s: %s", path, message);
    if (written > 0) {
        state->warning_count++;
    }
}

/* path 必须位于 prefix 目录之内，避免被篡改的 runtime_dir 删除外部路径。 */
static bool path_within(const char *prefix, const char *path)
{
    size_t length;

    if (prefix == NULL || path == NULL || prefix[0] != '/'
        || path[0] != '/') {
        return false;
    }
    length = strlen(prefix);
    if (strncmp(prefix, path, length) != 0) {
        return false;
    }
    return path[length] == '/' || path[length] == '\0';
}

static void remove_one(uninstall_state *state, const char *path)
{
    char err[WINSTALL_ERROR_CAP] = "";
    bool removed = false;

    if (path == NULL || path[0] == '\0') {
        return;
    }
    if (!wi_remove_file(path, &removed, err, sizeof(err))) {
        add_error(state, path, err);
        return;
    }
    if (removed) {
        add_removed(state, path);
    }
}

static void remove_tree_one(uninstall_state *state, const char *path)
{
    char err[WINSTALL_ERROR_CAP] = "";
    bool removed = false;

    if (path == NULL || path[0] == '\0') {
        return;
    }
    if (!wi_remove_tree(path, &removed, err, sizeof(err))) {
        add_error(state, path, err);
        return;
    }
    if (removed) {
        add_removed(state, path);
    }
}

/* 只删除空目录；非空说明还有别的东西，保留即可，不算错误。 */
static void remove_empty_dir(uninstall_state *state, const char *path)
{
    if (path == NULL || path[0] == '\0') {
        return;
    }
    if (rmdir(path) == 0) {
        add_removed(state, path);
        return;
    }
    if (errno != ENOENT && errno != ENOTEMPTY && errno != EEXIST) {
        add_error(state, path, strerror(errno));
    }
}

static void print_uninstall_json(const uninstall_state *state)
{
    size_t i;

    fputs("{\"ok\":", stdout);
    fputs(state->ok ? "true" : "false", stdout);
    fputs(",\"prefix\":", stdout);
    wi_json_write_string(stdout, state->prefix);
    fputs(",\"keep_config\":", stdout);
    fputs(state->keep_config ? "true" : "false", stdout);
    fputs(",\"removed\":[", stdout);
    for (i = 0; i < state->removed_count; i++) {
        if (i > 0) {
            fputc(',', stdout);
        }
        wi_json_write_string(stdout, state->removed[i]);
    }
    fputs("],\"kept\":[", stdout);
    for (i = 0; i < state->kept_count; i++) {
        if (i > 0) {
            fputc(',', stdout);
        }
        wi_json_write_string(stdout, state->kept[i]);
    }
    fputs("],\"errors\":[", stdout);
    for (i = 0; i < state->error_count; i++) {
        if (i > 0) {
            fputc(',', stdout);
        }
        wi_json_write_string(stdout, state->errors[i]);
    }
    fputs("],\"warnings\":[", stdout);
    for (i = 0; i < state->warning_count; i++) {
        if (i > 0) {
            fputc(',', stdout);
        }
        wi_json_write_string(stdout, state->warnings[i]);
    }
    fputs("],\"user_data\":\"preserved\"}\n", stdout);
}

static void print_uninstall_human(const uninstall_state *state)
{
    size_t i;

    printf("prefix: %s\n", state->prefix);
    for (i = 0; i < state->removed_count; i++) {
        printf("removed: %s\n", state->removed[i]);
    }
    for (i = 0; i < state->kept_count; i++) {
        printf("kept:    %s\n", state->kept[i]);
    }
    for (i = 0; i < state->error_count; i++) {
        fprintf(stderr, "uninstall: 错误: %s\n", state->errors[i]);
    }
    for (i = 0; i < state->warning_count; i++) {
        fprintf(stderr, "uninstall: 警告: %s\n", state->warnings[i]);
    }
    printf("user data (phrases/clipboard): preserved\n");
    printf("uninstall: %s\n", state->ok ? "OK" : "FAIL");
}

int wuninstall_run(const wuninstall_options *options)
{
    uninstall_state state;
    char raw_prefix[WINSTALL_PATH_CAP];
    char share[WINSTALL_PATH_CAP];
    char runtime[WINSTALL_PATH_CAP];
    winstall_paths paths;
    winstall_config config;
    bool have_paths;
    bool config_found;
    bool ok;
    int rc;

    if (options == NULL) {
        return WERR_USAGE;
    }
    memset(&state, 0, sizeof(state));
    state.keep_config = options->keep_config;
    {
        const char *prefix = options->prefix;

        if (prefix == NULL || prefix[0] == '\0') {
            if (!winstall_prefix_discover(raw_prefix, sizeof(raw_prefix))) {
                fprintf(stderr, "uninstall: 无法确定安装 prefix\n");
                return WERR_INPUT;
            }
            prefix = raw_prefix;
        }
        if (!winstall_prefix_absolute(prefix, state.prefix,
                                      sizeof(state.prefix))) {
            fprintf(stderr, "uninstall: prefix 路径无效: %s\n", prefix);
            return WERR_INPUT;
        }
        if (strcmp(state.prefix, "/") == 0) {
            fprintf(stderr,
                    "uninstall: 拒绝以文件系统根目录作为 prefix\n");
            return WERR_USAGE;
        }
    }
    if (!winstall_config_path(state.prefix, state.config_path,
                              sizeof(state.config_path))
        || !winstall_registry_path(state.registry_path,
                                   sizeof(state.registry_path))) {
        fprintf(stderr, "uninstall: 路径过长\n");
        return WERR_INPUT;
    }
    config_found = winstall_config_read(state.prefix, &config) == WERR_OK;
    if (config_found && config.runtime_dir[0] != '\0'
        && path_within(state.prefix, config.runtime_dir)) {
        snprintf(runtime, sizeof(runtime), "%s", config.runtime_dir);
    } else if (config_found && config.runtime_dir[0] != '\0') {
        add_warning(&state, config.runtime_dir,
                    "config.json 的 runtime_dir 不在 prefix 内，已忽略并按"
                    "默认路径清理");
        if (wi_join_path(share, sizeof(share), state.prefix, "share")
            && wi_join_path(runtime, sizeof(runtime), share,
                            "wetype-linux/runtime")) {
            /* 已填充默认运行时目录。 */
        } else {
            runtime[0] = '\0';
        }
    } else if (wi_join_path(share, sizeof(share), state.prefix, "share")
               && wi_join_path(runtime, sizeof(runtime), share,
                               "wetype-linux/runtime")) {
        /* 已填充默认运行时目录。 */
    } else {
        runtime[0] = '\0';
    }
    snprintf(state.runtime_dir, sizeof(state.runtime_dir), "%s", runtime);

    have_paths = wi_paths_resolve(&paths, NULL, 0);
    if (!have_paths) {
        add_error(&state, "HOME/XDG_CONFIG_HOME",
                  "未设置，无法清理用户级插件与 environment.d/systemd "
                  "unit");
    }

    /* 1. 可执行文件与运行时目录。 */
    {
        char binary[WINSTALL_PATH_CAP];

        if (wi_join_path(binary, sizeof(binary), state.prefix,
                         "bin/wetype")) {
            remove_one(&state, binary);
        }
    }
    remove_tree_one(&state, state.runtime_dir);
    if (state.keep_config) {
        add_kept(&state, state.config_path);
        add_kept(&state, state.registry_path);
    } else {
        remove_one(&state, state.config_path);
        remove_one(&state, state.registry_path);
    }

    /* 2. IBus 引擎、fcitx5 插件、environment.d、systemd unit 与 enable 软链。 */
    {
        char engine[WINSTALL_PATH_CAP];

        if (wi_join_path(engine, sizeof(engine), state.prefix,
                         "lib/wetype/ibus-engine-wetype")) {
            remove_one(&state, engine);
        }
    }
    if (have_paths) {
        remove_one(&state, paths.ibus_component);
        remove_one(&state, paths.ibus_env_file);
        remove_one(&state, paths.plugin_so);
        remove_one(&state, paths.plugin_conf);
        remove_one(&state, paths.env_file);
        remove_one(&state, paths.unit_file);
        remove_one(&state, paths.unit_wants);
    }

    /* 3. 只清理空目录，用户自己放进去的东西不动。 */
    {
        char directory[WINSTALL_PATH_CAP];

        if (wi_join_path(share, sizeof(share), state.prefix, "share")
            && wi_join_path(directory, sizeof(directory), share,
                            "wetype-linux")) {
            remove_empty_dir(&state, directory);
        }
        if (wi_join_path(directory, sizeof(directory), state.prefix, "bin")) {
            remove_empty_dir(&state, directory);
        }
        if (wi_join_path(directory, sizeof(directory), state.prefix,
                         "lib/wetype")) {
            remove_empty_dir(&state, directory);
        }
        if (wi_join_path(directory, sizeof(directory), state.prefix, "lib")) {
            remove_empty_dir(&state, directory);
        }
        if (have_paths) {
            remove_empty_dir(&state, paths.lib_dir);
            remove_empty_dir(&state, paths.addon_dir);
            remove_empty_dir(&state, paths.ibus_component_dir);
            remove_empty_dir(&state, paths.env_dir);
            remove_empty_dir(&state, paths.unit_dir);
        }
    }

    ok = state.ok = state.error_count == 0;
    rc = ok ? WERR_OK : WERR_RESULT;
    if (options->json) {
        print_uninstall_json(&state);
    } else {
        print_uninstall_human(&state);
    }
    if (fflush(stdout) != 0) {
        wlog_error("phase=uninstall fd=stdout errno=%d detail=\"%s\"",
                   errno, strerror(errno));
        return WERR_RESULT;
    }
    return rc;
}
