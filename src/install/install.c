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
    char ibus_engine[WINSTALL_PATH_CAP];
    char ibus_component[WINSTALL_PATH_CAP];
    char ibus_engine_source[WINSTALL_PATH_CAP];
    char ibus_xml_source[WINSTALL_PATH_CAP];
    char ibus_env_file[WINSTALL_PATH_CAP];
    bool ibus_installed;
    bool ibus_env_written;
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
    fputs("},\"ibus\":{\"installed\":", stdout);
    fputs(state->ibus_installed ? "true" : "false", stdout);
    fputs(",\"engine\":", stdout);
    wi_json_write_string(stdout, state->ibus_engine);
    fputs(",\"component\":", stdout);
    wi_json_write_string(stdout, state->ibus_component);
    fputs(",\"source_engine\":", stdout);
    wi_json_write_string(stdout, state->ibus_engine_source);
    fputs(",\"source_xml\":", stdout);
    wi_json_write_string(stdout, state->ibus_xml_source);
    fputs(",\"environment_file\":", stdout);
    wi_json_write_string(stdout, state->ibus_env_file);
    fputs(",\"environment_file_written\":", stdout);
    fputs(state->ibus_env_written ? "true" : "false", stdout);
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

/*
 * IBus 用 g_shell_parse_argv 解析组件里的 <exec>，所以路径按 shell 单引号
 * 规则转义（prefix 里可能有空格或引号）。
 */
static bool shell_quote_path(const char *path, char *out, size_t cap)
{
    size_t used = 0;
    const char *p;

    if (path == NULL || out == NULL || cap < 3) {
        return false;
    }
    out[used++] = '\'';
    for (p = path; *p != '\0'; p++) {
        if (*p == '\'') {
            if (used + 5 >= cap) {
                return false;
            }
            memcpy(out + used, "'\\''", 4);
            used += 4;
        } else {
            if (used + 2 >= cap) {
                return false;
            }
            out[used++] = *p;
        }
    }
    if (used + 2 > cap) {
        return false;
    }
    out[used++] = '\'';
    out[used] = '\0';
    return true;
}

/*
 * 把组件模板里的 @WETYPE_IBUS_ENGINE@ 换成已安装引擎的路径。
 * 模板里没有占位符时按原样复制（重装时模板就是已渲染的组件文件）。
 */
static char *render_ibus_component(const char *template_data,
                                   size_t template_size,
                                   const char *engine_path, size_t *out_size)
{
    static const char marker[] = "@WETYPE_IBUS_ENGINE@";
    const char *found = NULL;
    char quoted[WINSTALL_PATH_CAP * 5];
    size_t quoted_length;
    size_t prefix_length;
    size_t suffix_length;
    size_t total;
    char *out;

    /*
     * 只替换 <exec> 元素里的占位符：模板顶部的注释也提到这个标记，不能
     * 被误替换。找不到 <exec> 内占位符时按原样复制（重装时模板是已渲染
     * 的组件文件）。
     */
    {
        const char *cursor = template_data;

        while ((cursor = strstr(cursor, "<exec>")) != NULL) {
            const char *body = cursor + strlen("<exec>");
            const char *exec_end = strstr(body, "</exec>");
            const char *hit = strstr(body, marker);

            if (hit != NULL && (exec_end == NULL || hit < exec_end)) {
                /* 取最后一个带 </exec> 的匹配，注释里的示例不会命中。 */
                found = hit;
            }
            cursor = body;
        }
    }
    if (found == NULL) {
        out = malloc(template_size + 1);
        if (out == NULL) {
            return NULL;
        }
        memcpy(out, template_data, template_size + 1);
        *out_size = template_size;
        return out;
    }
    if (!shell_quote_path(engine_path, quoted, sizeof(quoted))) {
        return NULL;
    }
    quoted_length = strlen(quoted);
    prefix_length = (size_t)(found - template_data);
    suffix_length = template_size - prefix_length - (sizeof(marker) - 1);
    total = prefix_length + quoted_length + suffix_length;
    out = malloc(total + 1);
    if (out == NULL) {
        return NULL;
    }
    memcpy(out, template_data, prefix_length);
    memcpy(out + prefix_length, quoted, quoted_length);
    memcpy(out + prefix_length + quoted_length,
           found + (sizeof(marker) - 1), suffix_length);
    out[total] = '\0';
    *out_size = total;
    return out;
}

/*
 * IBus 1.5.x 默认只扫描 /usr/share/ibus/component；用户级组件必须通过
 * IBUS_COMPONENT_PATH 告诉 ibus-daemon。变量是覆盖而不是追加，所以必须
 * 把系统目录一起写进去，否则 daemon 连 Config 组件都找不到。
 */
static bool write_ibus_environment_file(const winstall_paths *paths,
                                        char *out, size_t out_cap,
                                        char *err, size_t err_cap)
{
    char path[WINSTALL_PATH_CAP];
    char user_dir[WINSTALL_PATH_CAP];
    char *content = NULL;
    size_t length = 0;
    FILE *stream;
    bool ok;

    if (!wi_join_path(path, sizeof(path), paths->env_dir, "wetype-ibus.conf")) {
        wi_set_error(err, err_cap, "IBus environment.d 路径过长");
        return false;
    }
    if (!wi_mkdirs(paths->env_dir, err, err_cap)) {
        return false;
    }
    /*
     * environment.d 由 systemd 用户实例解析，支持 $HOME。默认数据目录写成
     * $HOME/.local/share 更利于迁移；XDG_DATA_HOME 被改过时只能写绝对路径。
     */
    {
        char default_data_home[WINSTALL_PATH_CAP];

        if (wi_join_path(default_data_home, sizeof(default_data_home),
                         paths->home, ".local/share")
            && strcmp(default_data_home, paths->data_home) == 0) {
            if (snprintf(user_dir, sizeof(user_dir),
                         "$HOME/.local/share/ibus/component") <= 0) {
                wi_set_error(err, err_cap, "IBus 组件目录路径过长");
                return false;
            }
        } else if (snprintf(user_dir, sizeof(user_dir), "%s",
                            paths->ibus_component_dir) <= 0) {
            wi_set_error(err, err_cap, "IBus 组件目录路径过长");
            return false;
        }
    }
    stream = open_memstream(&content, &length);
    if (stream == NULL) {
        wi_set_error(err, err_cap, "内存不足");
        return false;
    }
    fputs("# wetype IBus 引擎：IBus 默认只扫描 /usr/share/ibus/component，\n"
          "# 用户级组件目录需要通过 IBUS_COMPONENT_PATH 告诉 ibus-daemon。\n"
          "# 该变量是替换语义：必须保留系统目录，否则 daemon 找不到\n"
          "# org.freedesktop.IBus.Config 会直接退出。\n"
          "# 改动后需重新登录（或带该变量重启 ibus-daemon）才生效。\n",
          stream);
    fputs("IBUS_COMPONENT_PATH=", stream);
    fputs("/usr/share/ibus/component:", stream);
    fputs(user_dir, stream);
    fputs(":${IBUS_COMPONENT_PATH}\n", stream);
    if (fclose(stream) != 0) {
        free(content);
        wi_set_error(err, err_cap, "生成 IBus environment.d 失败");
        return false;
    }
    ok = wi_write_atomic(path, content, length, 0644, err, err_cap);
    free(content);
    if (!ok) {
        return false;
    }
    if (out != NULL && out_cap > 0) {
        if (snprintf(out, out_cap, "%s", path) <= 0 || strlen(path) >= out_cap) {
            out[0] = '\0';
        }
    }
    return true;
}

static bool install_ibus(install_state *state, char *err, size_t err_cap)
{
    char lib_dir[WINSTALL_PATH_CAP];
    char *template_data = NULL;
    size_t template_size = 0;
    char *rendered = NULL;
    size_t rendered_size = 0;
    bool ok;

    if (!wi_join_path(lib_dir, sizeof(lib_dir), state->prefix, "lib/wetype")) {
        wi_set_error(err, err_cap, "IBus 引擎安装路径过长");
        return false;
    }
    if (!wi_mkdirs(lib_dir, err, err_cap)
        || !wi_mkdirs(state->paths.ibus_component_dir, err, err_cap)) {
        return false;
    }
    if (!wi_copy_file(state->ibus_engine_source, state->ibus_engine, 0755,
                      err, err_cap)) {
        return false;
    }
    if (!wi_read_file(state->ibus_xml_source, &template_data,
                      &template_size)) {
        wi_set_error(err, err_cap, "读取 IBus 组件模板失败: %s",
                     state->ibus_xml_source);
        return false;
    }
    rendered = render_ibus_component(template_data, template_size,
                                     state->ibus_engine, &rendered_size);
    free(template_data);
    if (rendered == NULL) {
        wi_set_error(err, err_cap, "生成 IBus 组件描述失败（模板或路径过长）");
        return false;
    }
    ok = wi_write_atomic(state->ibus_component, rendered, rendered_size,
                         0644, err, err_cap);
    free(rendered);
    if (!ok) {
        return false;
    }
    state->ibus_installed = true;
    state->ibus_env_written = write_ibus_environment_file(
        &state->paths, state->ibus_env_file, sizeof(state->ibus_env_file),
        err, err_cap);
    return state->ibus_env_written;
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
    if (state->ibus_installed) {
        printf("ibus:       %s\n", state->ibus_engine);
        printf("            %s\n", state->ibus_component);
        printf("environment: %s\n", state->ibus_env_file);
    } else {
        printf("ibus:       未安装\n");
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
    if (!wi_join_path(state.ibus_engine, sizeof(state.ibus_engine),
                      state.prefix, "lib/wetype/ibus-engine-wetype")) {
        wi_set_error(err, sizeof(err), "IBus 引擎安装路径过长");
        goto fail;
    }
    snprintf(state.ibus_component, sizeof(state.ibus_component), "%s",
             state.paths.ibus_component);
    if (!wi_find_ibus_sources(state.prefix, state.ibus_engine_source,
                              sizeof(state.ibus_engine_source),
                              state.ibus_xml_source,
                              sizeof(state.ibus_xml_source), err,
                              sizeof(err))) {
        goto fail;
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
    if (!install_ibus(&state, err, sizeof(err))) {
        goto fail;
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
