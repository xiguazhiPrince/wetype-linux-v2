#include "install/install.h"

#include "common/log.h"
#include "install/dicts.h"
#include "install/internal.h"

#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    char prefix[WINSTALL_PATH_CAP];
    char app_path[WINSTALL_PATH_CAP];
    char config_path[WINSTALL_PATH_CAP];
    char runtime_dir[WINSTALL_PATH_CAP];
    char copy_dir[WINSTALL_PATH_CAP];
    char binary_path[WINSTALL_PATH_CAP];
    char registry_path[WINSTALL_PATH_CAP];
    char version[WINSTALL_VERSION_CAP];
    char mode[16];
    long installed_at;
    bool copy_requested;
    bool plugin_requested;
    bool autostart_requested;
    bool plugin_installed;
    bool autostart_written;
    bool autostart_attempted;
    bool autostart_enabled;
    char autostart_error[WINSTALL_ERROR_CAP];
    char plugin_so_source[WINSTALL_PATH_CAP];
    char plugin_conf_source[WINSTALL_PATH_CAP];
    char plugin_so[WINSTALL_PATH_CAP];
    char plugin_conf[WINSTALL_PATH_CAP];
    char env_file[WINSTALL_PATH_CAP];
    char unit_file[WINSTALL_PATH_CAP];
    wdict_report dicts;
    wdict_report copied_dicts;
    winstall_paths paths;
} install_state;

/* ------------------------------------------------------------------ */
/* JSON 输出                                                           */
/* ------------------------------------------------------------------ */

static void json_write_name_array(FILE *stream,
                                  const char names[][WINSTALL_MAX_NAME],
                                  size_t count)
{
    size_t i;

    fputc('[', stream);
    for (i = 0; i < count; i++) {
        if (i > 0) {
            fputc(',', stream);
        }
        wi_json_write_string(stream, names[i]);
    }
    fputc(']', stream);
}

static void json_write_dict_report(FILE *stream, const wdict_report *report)
{
    fprintf(stream,
            "{\"checked\":%zu,\"failed\":%zu,\"missing\":%zu,"
            "\"entries\":%zu,\"index_ok\":%s,\"dir\":",
            report->checked, report->failed, report->missing,
            report->entries, report->index_ok ? "true" : "false");
    wi_json_write_string(stream, report->dir);
    fputs(",\"failed_files\":", stream);
    json_write_name_array(stream, report->failed_files,
                          report->failed_count);
    fputs(",\"missing_required\":", stream);
    json_write_name_array(stream, report->missing_required,
                          report->missing_required_count);
    fputs(",\"missing_optional\":", stream);
    json_write_name_array(stream, report->missing_optional,
                          report->missing_optional_count);
    fputc('}', stream);
}

static void print_install_json(const install_state *state, bool ok,
                               const char *error)
{
    fputs("{\"ok\":", stdout);
    fputs(ok ? "true" : "false", stdout);
    if (!ok) {
        fputs(",\"error\":", stdout);
        wi_json_write_string(stdout, error);
    }
    fputs(",\"app_path\":", stdout);
    wi_json_write_string(stdout, state->app_path);
    fputs(",\"prefix\":", stdout);
    wi_json_write_string(stdout, state->prefix);
    fputs(",\"version\":", stdout);
    wi_json_write_string(stdout, state->version);
    fputs(",\"runtime_dir\":", stdout);
    wi_json_write_string(stdout, state->runtime_dir);
    fputs(",\"mode\":", stdout);
    wi_json_write_string(stdout, state->mode);
    fputs(",\"config\":", stdout);
    wi_json_write_string(stdout, state->config_path);
    fputs(",\"binary\":", stdout);
    wi_json_write_string(stdout, state->binary_path);
    fputs(",\"dicts\":", stdout);
    json_write_dict_report(stdout, &state->dicts);
    if (state->copy_requested) {
        fputs(",\"copied_dicts\":", stdout);
        json_write_dict_report(stdout, &state->copied_dicts);
    }
    fputs(",\"plugin\":{\"installed\":", stdout);
    fputs(state->plugin_installed ? "true" : "false", stdout);
    fputs(",\"so\":", stdout);
    wi_json_write_string(stdout, state->plugin_so);
    fputs(",\"conf\":", stdout);
    wi_json_write_string(stdout, state->plugin_conf);
    fputs(",\"source_so\":", stdout);
    wi_json_write_string(stdout, state->plugin_so_source);
    fputs(",\"source_conf\":", stdout);
    wi_json_write_string(stdout, state->plugin_conf_source);
    fputs(",\"environment_file\":", stdout);
    wi_json_write_string(stdout, state->env_file);
    fputs("},\"autostart\":{\"unit\":", stdout);
    wi_json_write_string(stdout, state->unit_file);
    fputs(",\"enabled\":", stdout);
    fputs(state->autostart_enabled ? "true" : "false", stdout);
    fputs(",\"written\":", stdout);
    fputs(state->autostart_written ? "true" : "false", stdout);
    fputs(",\"attempted\":", stdout);
    fputs(state->autostart_attempted ? "true" : "false", stdout);
    if (state->autostart_error[0] != '\0') {
        fputs(",\"warning\":", stdout);
        wi_json_write_string(stdout, state->autostart_error);
    }
    fputs("}}\n", stdout);
}

/* ------------------------------------------------------------------ */
/* 写文件                                                              */
/* ------------------------------------------------------------------ */

static bool write_config_file(const install_state *state, char *err,
                              size_t err_cap)
{
    char *content = NULL;
    size_t length = 0;
    FILE *stream;
    bool ok;

    stream = open_memstream(&content, &length);
    if (stream == NULL) {
        wi_set_error(err, err_cap, "内存不足");
        return false;
    }
    fputs("{\n  \"app_path\": ", stream);
    wi_json_write_string(stream, state->app_path);
    fputs(",\n  \"prefix\": ", stream);
    wi_json_write_string(stream, state->prefix);
    fprintf(stream, ",\n  \"installed_at\": %ld", state->installed_at);
    fputs(",\n  \"version\": ", stream);
    wi_json_write_string(stream, state->version);
    fputs(",\n  \"runtime_dir\": ", stream);
    wi_json_write_string(stream, state->runtime_dir);
    fputs(",\n  \"mode\": ", stream);
    wi_json_write_string(stream, state->mode);
    fputs(",\n  \"plugin\": ", stream);
    fputs(state->plugin_requested ? "true" : "false", stream);
    fputs(",\n  \"autostart\": ", stream);
    fputs(state->autostart_requested ? "true" : "false", stream);
    fputs("\n}\n", stream);
    if (fclose(stream) != 0) {
        free(content);
        wi_set_error(err, err_cap, "生成 config.json 失败");
        return false;
    }
    ok = wi_write_atomic(state->config_path, content, length, 0644, err,
                         err_cap);
    free(content);
    return ok;
}

static bool write_registry(const char *registry_path, const char *prefix,
                           char *err, size_t err_cap)
{
    char directory[WINSTALL_PATH_CAP];
    char content[WINSTALL_PATH_CAP + 2];
    int written;

    snprintf(directory, sizeof(directory), "%s", registry_path);
    {
        char *slash = strrchr(directory, '/');

        if (slash == NULL) {
            snprintf(directory, sizeof(directory), ".");
        } else if (slash == directory) {
            directory[1] = '\0';
        } else {
            *slash = '\0';
        }
    }
    if (!wi_mkdirs(directory, err, err_cap)) {
        return false;
    }
    written = snprintf(content, sizeof(content), "%s\n", prefix);
    if (written <= 0 || (size_t)written >= sizeof(content)) {
        wi_set_error(err, err_cap, "prefix 路径过长");
        return false;
    }
    return wi_write_atomic(registry_path, content, (size_t)written, 0644, err,
                           err_cap);
}

static bool write_runtime_manifest(const install_state *state, char *err,
                                   size_t err_cap)
{
    char path[WINSTALL_PATH_CAP];
    char *content = NULL;
    size_t length = 0;
    FILE *stream;
    bool ok;

    if (!wi_join_path(path, sizeof(path), state->runtime_dir,
                      "runtime.json")) {
        wi_set_error(err, err_cap, "运行时清单路径过长");
        return false;
    }
    stream = open_memstream(&content, &length);
    if (stream == NULL) {
        wi_set_error(err, err_cap, "内存不足");
        return false;
    }
    fputs("{\"mode\":", stream);
    wi_json_write_string(stream, state->mode);
    fputs(",\"app_path\":", stream);
    wi_json_write_string(stream, state->app_path);
    fputs(",\"version\":", stream);
    wi_json_write_string(stream, state->version);
    fprintf(stream, ",\"installed_at\":%ld}\n", state->installed_at);
    if (fclose(stream) != 0) {
        free(content);
        wi_set_error(err, err_cap, "生成运行时清单失败");
        return false;
    }
    ok = wi_write_atomic(path, content, length, 0644, err, err_cap);
    free(content);
    return ok;
}

static bool write_environment_file(const winstall_paths *paths, char *err,
                                   size_t err_cap)
{
    static const char content[] =
        "# wetype fcitx5 addon: fcitx5 只从系统前缀或 FCITX_ADDON_DIRS "
        "找插件库。\n"
        "FCITX_ADDON_DIRS=$HOME/.local/lib/fcitx5:${FCITX_ADDON_DIRS}\n";

    if (!wi_mkdirs(paths->env_dir, err, err_cap)) {
        return false;
    }
    return wi_write_atomic(paths->env_file, content, sizeof(content) - 1,
                           0644, err, err_cap);
}

/* ------------------------------------------------------------------ */
/* 各部分安装                                                          */
/* ------------------------------------------------------------------ */

static bool install_binary(const char *prefix, char *out, size_t out_cap,
                           char *err, size_t err_cap)
{
    char source[WINSTALL_PATH_CAP];
    char bin_dir[WINSTALL_PATH_CAP];
    ssize_t length;

    length = readlink("/proc/self/exe", source, sizeof(source) - 1);
    if (length <= 0) {
        wi_set_error(err, err_cap, "无法读取 /proc/self/exe: %s",
                     strerror(errno));
        return false;
    }
    source[length] = '\0';
    if (!wi_join_path(bin_dir, sizeof(bin_dir), prefix, "bin")
        || !wi_join_path(out, out_cap, bin_dir, "wetype")) {
        wi_set_error(err, err_cap, "可执行文件安装路径过长");
        return false;
    }
    if (!wi_mkdirs(bin_dir, err, err_cap)) {
        return false;
    }
    if (!wi_copy_file(source, out, 0755, err, err_cap)) {
        return false;
    }
    return true;
}

static bool install_plugin(const winstall_paths *paths, const char *so_src,
                           const char *conf_src, char *err, size_t err_cap)
{
    if (!wi_mkdirs(paths->lib_dir, err, err_cap)
        || !wi_mkdirs(paths->addon_dir, err, err_cap)) {
        return false;
    }
    if (!wi_copy_file(so_src, paths->plugin_so, 0755, err, err_cap)) {
        return false;
    }
    if (!wi_copy_file(conf_src, paths->plugin_conf, 0644, err, err_cap)) {
        return false;
    }
    if (!write_environment_file(paths, err, err_cap)) {
        return false;
    }
    return true;
}

static void print_install_human(const install_state *state, bool ok,
                                const char *error)
{
    if (!ok) {
        fprintf(stderr, "install: 失败: %s\n", error);
        return;
    }
    printf("app:        %s\n", state->app_path);
    printf("prefix:     %s\n", state->prefix);
    printf("runtime:    %s (%s)\n", state->runtime_dir, state->mode);
    printf("dicts:      %zu checked, %zu failed, %zu missing\n",
           state->dicts.checked, state->dicts.failed, state->dicts.missing);
    printf("binary:     %s\n", state->binary_path);
    if (state->plugin_requested) {
        printf("plugin:     %s\n", state->plugin_so);
        printf("            %s\n", state->plugin_conf);
        printf("environment: %s\n", state->env_file);
    } else {
        printf("plugin:     已跳过 (--no-plugin)\n");
    }
    if (state->autostart_requested) {
        printf("autostart:  %s (%s)\n", state->unit_file,
               state->autostart_enabled ? "已 enable"
                                        : "未启用，需要时执行: systemctl "
                                          "--user enable wetype-host.service");
        if (state->autostart_error[0] != '\0') {
            fprintf(stderr, "install: 警告: %s\n", state->autostart_error);
        }
    } else {
        printf("autostart:  已跳过 (--no-autostart)\n");
    }
    printf("config:     %s\n", state->config_path);
    printf("install: OK\n");
}

/* ------------------------------------------------------------------ */
/* install                                                             */
/* ------------------------------------------------------------------ */

int winstall_run(const winstall_options *options, const char *engine_version)
{
    install_state state;
    char err[WINSTALL_ERROR_CAP] = "";
    char raw_prefix[WINSTALL_PATH_CAP];
    char resolved[PATH_MAX];
    char share_dir[WINSTALL_PATH_CAP];
    const char *prefix_arg;
    const char *app_arg;
    winstall_config existing;
    bool have_config;
    bool ok = false;
    int rc = WERR_RESULT;

    if (options == NULL) {
        return WERR_USAGE;
    }
    memset(&state, 0, sizeof(state));
    if (engine_version == NULL || engine_version[0] == '\0') {
        wi_set_error(err, sizeof(err), "引擎版本为空（wxime_get_version 未返回）");
        goto fail;
    }

    prefix_arg = options->prefix;
    if (prefix_arg == NULL || prefix_arg[0] == '\0') {
        if (!winstall_prefix_discover(raw_prefix, sizeof(raw_prefix))) {
            wi_set_error(err, sizeof(err), "无法确定安装 prefix");
            goto fail;
        }
        prefix_arg = raw_prefix;
    }
    if (!winstall_prefix_absolute(prefix_arg, state.prefix,
                                  sizeof(state.prefix))) {
        wi_set_error(err, sizeof(err), "prefix 路径无效: %s", prefix_arg);
        goto fail;
    }
    if (strcmp(state.prefix, "/") == 0) {
        wi_set_error(err, sizeof(err),
                     "拒绝安装到文件系统根目录，请指定 --prefix");
        rc = WERR_USAGE;
        goto fail;
    }
    if (!wi_mkdirs(state.prefix, err, sizeof(err))) {
        goto fail;
    }
    if (realpath(state.prefix, resolved) != NULL) {
        snprintf(state.prefix, sizeof(state.prefix), "%s", resolved);
    }
    if (!winstall_config_path(state.prefix, state.config_path,
                              sizeof(state.config_path))) {
        wi_set_error(err, sizeof(err), "config.json 路径过长");
        goto fail;
    }

    have_config = winstall_config_read(state.prefix, &existing) == WERR_OK;
    app_arg = options->app;
    if ((app_arg == NULL || app_arg[0] == '\0') && have_config) {
        app_arg = existing.app_path;
    }
    if (app_arg == NULL || app_arg[0] == '\0') {
        wi_set_error(err, sizeof(err),
                     "需要 --app <WeType.app>（没有已安装配置可复用）");
        rc = WERR_USAGE;
        goto fail;
    }
    if (!winstall_prefix_absolute(app_arg, state.app_path,
                                  sizeof(state.app_path))) {
        wi_set_error(err, sizeof(err), "App 路径无效: %s", app_arg);
        rc = WERR_INPUT;
        goto fail;
    }
    if (!wi_is_dir(state.app_path)) {
        wi_set_error(err, sizeof(err), "App 路径不存在或不是目录: %s",
                     state.app_path);
        rc = WERR_INPUT;
        goto fail;
    }
    if (realpath(state.app_path, resolved) != NULL) {
        snprintf(state.app_path, sizeof(state.app_path), "%s", resolved);
    }
    snprintf(state.version, sizeof(state.version), "%s", engine_version);
    state.installed_at = (long)time(NULL);
    state.copy_requested = options->copy;
    snprintf(state.mode, sizeof(state.mode), "%s",
             options->copy ? "copy" : "import");
    state.plugin_requested = !options->no_plugin;
    state.autostart_requested = !options->no_autostart;

    if (!wdict_validate_app(state.app_path, &state.dicts)) {
        wi_set_error(err, sizeof(err), "%s",
                     state.dicts.error[0] != '\0'
                         ? state.dicts.error
                         : "词典完整性校验失败");
        goto fail;
    }
    if (!wi_paths_resolve(&state.paths, err, sizeof(err))) {
        goto fail;
    }
    if (state.plugin_requested) {
        if (!wi_find_plugin_sources(state.plugin_so_source,
                                    sizeof(state.plugin_so_source),
                                    state.plugin_conf_source,
                                    sizeof(state.plugin_conf_source), err,
                                    sizeof(err))) {
            goto fail;
        }
        snprintf(state.plugin_so, sizeof(state.plugin_so), "%s",
                 state.paths.plugin_so);
        snprintf(state.plugin_conf, sizeof(state.plugin_conf), "%s",
                 state.paths.plugin_conf);
    }
    state.env_file[0] = '\0';
    if (state.plugin_requested) {
        snprintf(state.env_file, sizeof(state.env_file), "%s",
                 state.paths.env_file);
    }
    snprintf(state.unit_file, sizeof(state.unit_file), "%s",
             state.paths.unit_file);
    if (!wi_join_path(state.runtime_dir, sizeof(state.runtime_dir),
                      state.prefix, "share/wetype-linux/runtime")
        || !wi_join_path(state.copy_dir, sizeof(state.copy_dir),
                         state.runtime_dir, "imeData.bundle")
        || !wi_join_path(share_dir, sizeof(share_dir), state.prefix, "share")
        || !wi_join_path(state.binary_path, sizeof(state.binary_path),
                         state.prefix, "bin/wetype")
        || !winstall_registry_path(state.registry_path,
                                   sizeof(state.registry_path))) {
        wi_set_error(err, sizeof(err), "安装路径过长");
        goto fail;
    }

    /* 1. 目录与运行时。 */
    if (!wi_mkdirs(share_dir, err, sizeof(err))
        || !wi_mkdirs(state.runtime_dir, err, sizeof(err))) {
        goto fail;
    }
    if (state.copy_requested) {
        bool removed = false;

        if (wi_is_dir(state.copy_dir)
            && !wi_remove_tree(state.copy_dir, &removed, err,
                               sizeof(err))) {
            goto fail;
        }
        if (!wi_copy_tree(state.dicts.dir, state.copy_dir, err,
                          sizeof(err))) {
            goto fail;
        }
        if (!wdict_validate_dir(state.copy_dir, &state.copied_dicts)) {
            wi_set_error(err, sizeof(err), "复制的运行时词典校验失败: %s",
                         state.copied_dicts.error);
            goto fail;
        }
    }
    if (!write_runtime_manifest(&state, err, sizeof(err))) {
        goto fail;
    }

    /* 2. 配置、可执行文件、插件、systemd unit。 */
    if (!write_config_file(&state, err, sizeof(err))) {
        goto fail;
    }
    if (!install_binary(state.prefix, state.binary_path,
                        sizeof(state.binary_path), err, sizeof(err))) {
        goto fail;
    }
    if (state.plugin_requested
        && !install_plugin(&state.paths, state.plugin_so_source,
                           state.plugin_conf_source, err, sizeof(err))) {
        goto fail;
    }
    if (state.plugin_requested) {
        state.plugin_installed = true;
    }
    if (state.autostart_requested) {
        if (!wi_write_systemd_unit(state.prefix, state.app_path,
                                   &state.paths, err, sizeof(err))) {
            goto fail;
        }
        state.autostart_written = true;
        if (options->enable_autostart) {
            state.autostart_attempted = true;
            if (wi_systemctl_enable(state.autostart_error,
                                    sizeof(state.autostart_error))) {
                state.autostart_enabled = true;
            }
        }
    }
    if (!write_registry(state.registry_path, state.prefix, err,
                        sizeof(err))) {
        goto fail;
    }
    ok = true;
    rc = WERR_OK;

fail:
    if (options->json) {
        print_install_json(&state, ok, err);
    } else {
        print_install_human(&state, ok, err);
    }
    if (fflush(stdout) != 0) {
        wlog_error("phase=install fd=stdout errno=%d detail=\"%s\"",
                   errno, strerror(errno));
        return WERR_RESULT;
    }
    if (!ok && err[0] != '\0') {
        wlog_error("phase=install detail=\"%s\"", err);
    }
    return ok ? rc : rc;
}
