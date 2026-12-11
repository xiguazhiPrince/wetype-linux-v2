#include "install/install.h"

#include "common/log.h"
#include "common/util.h"
#include "host/host.h"
#include "install/dicts.h"
#include "install/internal.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define WDOCTOR_MAX_MESSAGES 16

typedef struct {
    char text[WINSTALL_ERROR_CAP];
} doctor_message;

typedef struct {
    char prefix[WINSTALL_PATH_CAP];
    winstall_config config;
    bool config_found;
    char config_path[WINSTALL_PATH_CAP];
    char app_path[WINSTALL_PATH_CAP];
    bool app_exists;
    char app_binary[WINSTALL_PATH_CAP];
    bool app_binary_exists;
    char runtime_dir[WINSTALL_PATH_CAP];
    bool runtime_exists;
    char manifest_path[WINSTALL_PATH_CAP];
    bool manifest_found;
    char manifest_mode[16];
    char manifest_app[WINSTALL_PATH_CAP];
    bool manifest_mismatch;
    wdict_report dicts;
    char binary_path[WINSTALL_PATH_CAP];
    bool binary_installed;
    bool binary_executable;
    char plugin_so[WINSTALL_PATH_CAP];
    bool so_exists;
    char plugin_conf[WINSTALL_PATH_CAP];
    bool conf_exists;
    bool plugin_installed;
    bool plugin_required;
    char env_file[WINSTALL_PATH_CAP];
    bool env_file_exists;
    bool searchable;
    char covered_by[64];
    char search_detail[WINSTALL_ERROR_CAP];
    char socket_path[WINSTALL_PATH_CAP];
    bool socket_checked;
    bool socket_connected;
    char socket_detail[WINSTALL_ERROR_CAP];
    char stored_version[WINSTALL_VERSION_CAP];
    bool stored_version_ok;
    bool probe_attempted;
    bool probe_ok;
    char probe_version[WINSTALL_VERSION_CAP];
    char probe_error[WINSTALL_ERROR_CAP];
    bool autostart_expected;
    char unit_file[WINSTALL_PATH_CAP];
    bool unit_exists;
    char ibus_engine[WINSTALL_PATH_CAP];
    bool ibus_engine_exists;
    bool ibus_engine_executable;
    char ibus_component[WINSTALL_PATH_CAP];
    bool ibus_component_exists;
    bool ibus_component_valid;
    char ibus_env_file[WINSTALL_PATH_CAP];
    bool ibus_env_exists;
    bool ibus_env_covers;
    char ibus_command[WINSTALL_PATH_CAP];
    bool ibus_command_found;
    char ibus_detail[WINSTALL_ERROR_CAP];
    bool ibus_ok;
    doctor_message errors[WDOCTOR_MAX_MESSAGES];
    size_t error_count;
    doctor_message warnings[WDOCTOR_MAX_MESSAGES];
    size_t warning_count;
    bool ok;
} doctor_state;

static void add_message(doctor_message *messages, size_t *count, size_t cap,
                        const char *text)
{
    if (*count >= cap || text == NULL || text[0] == '\0') {
        return;
    }
    snprintf(messages[*count].text, sizeof(messages[*count].text), "%s",
             text);
    (*count)++;
}

static void add_error(doctor_state *state, const char *fmt, ...)
{
    char buffer[WINSTALL_ERROR_CAP];
    va_list va;

    va_start(va, fmt);
    vsnprintf(buffer, sizeof(buffer), fmt, va);
    va_end(va);
    add_message(state->errors, &state->error_count, WDOCTOR_MAX_MESSAGES,
                buffer);
}

static void add_warning(doctor_state *state, const char *fmt, ...)
{
    char buffer[WINSTALL_ERROR_CAP];
    va_list va;

    va_start(va, fmt);
    vsnprintf(buffer, sizeof(buffer), fmt, va);
    va_end(va);
    add_message(state->warnings, &state->warning_count,
                WDOCTOR_MAX_MESSAGES, buffer);
}

static void join_names(char *out, size_t cap,
                       const char names[][WINSTALL_MAX_NAME], size_t count)
{
    size_t used = 0;
    size_t i;

    out[0] = '\0';
    for (i = 0; i < count; i++) {
        int written = snprintf(out + used, cap - used, "%s%s",
                               i == 0 ? "" : ",", names[i]);

        if (written <= 0 || (size_t)written >= cap - used) {
            break;
        }
        used += (size_t)written;
    }
}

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

static void json_write_messages(FILE *stream, const doctor_message *messages,
                                size_t count)
{
    size_t i;

    fputc('[', stream);
    for (i = 0; i < count; i++) {
        if (i > 0) {
            fputc(',', stream);
        }
        wi_json_write_string(stream, messages[i].text);
    }
    fputc(']', stream);
}

static void json_write_dicts(FILE *stream, const wdict_report *report)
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

/* 组件 XML 是否描述了 wetype 引擎，且 <exec> 已渲染成真实路径。 */
static bool ibus_component_valid(const char *content)
{
    const char *cursor;
    const char *exec = NULL;
    const char *end;
    char text[WINSTALL_PATH_CAP * 2];
    size_t length;

    if (content == NULL || strstr(content, "<name>wetype</name>") == NULL) {
        return false;
    }
    cursor = content;
    while ((cursor = strstr(cursor, "<exec>")) != NULL) {
        exec = cursor;
        cursor += strlen("<exec>");
    }
    if (exec == NULL) {
        return false;
    }
    exec += strlen("<exec>");
    end = strstr(exec, "</exec>");
    if (end == NULL) {
        return false;
    }
    length = (size_t)(end - exec);
    if (length >= sizeof(text)) {
        return false;
    }
    memcpy(text, exec, length);
    text[length] = '\0';
    return strstr(text, "ibus-engine-wetype") != NULL
           && strstr(text, "@WETYPE_IBUS_ENGINE@") == NULL;
}

/* 在 PATH 里找可执行文件（IBus 只关心命令是否存在，不执行它）。 */
static bool find_in_path(const char *name, char *out, size_t cap)
{
    const char *path = getenv("PATH");
    const char *p;

    if (out != NULL && cap > 0) {
        out[0] = '\0';
    }
    if (name == NULL || name[0] == '\0') {
        return false;
    }
    if (path == NULL || path[0] == '\0') {
        path = "/usr/local/bin:/usr/bin:/bin";
    }
    p = path;
    for (;;) {
        const char *end = strchr(p, ':');
        size_t length = end != NULL ? (size_t)(end - p) : strlen(p);
        char candidate[WINSTALL_PATH_CAP];

        if (length == 0) {
            snprintf(candidate, sizeof(candidate), "./%s", name);
        } else if (length + strlen(name) + 2 < sizeof(candidate)) {
            snprintf(candidate, sizeof(candidate), "%.*s/%s", (int)length,
                     p, name);
        } else {
            candidate[0] = '\0';
        }
        if (candidate[0] != '\0' && wi_is_executable(candidate)) {
            snprintf(out, cap, "%s", candidate);
            return true;
        }
        if (end == NULL) {
            break;
        }
        p = end + 1;
    }
    return false;
}

static void print_doctor_json(const doctor_state *state)
{
    fputs("{\"ok\":", stdout);
    fputs(state->ok ? "true" : "false", stdout);
    fputs(",\"prefix\":", stdout);
    wi_json_write_string(stdout, state->prefix);
    fputs(",\"app_path\":", stdout);
    wi_json_write_string(stdout, state->app_path);
    fputs(",\"config\":{\"path\":", stdout);
    wi_json_write_string(stdout, state->config_path);
    printf(",\"found\":%s}", state->config_found ? "true" : "false");
    fputs(",\"runtime\":{\"path\":", stdout);
    wi_json_write_string(stdout, state->runtime_dir);
    printf(",\"exists\":%s,\"mode\":",
           state->runtime_exists ? "true" : "false");
    wi_json_write_string(stdout, state->config_found
                                     ? state->config.mode
                                     : state->manifest_mode);
    printf(",\"manifest\":%s}",
           state->manifest_found ? "true" : "false");
    fputs(",\"dicts\":", stdout);
    json_write_dicts(stdout, &state->dicts);
    fputs(",\"binary\":{\"path\":", stdout);
    wi_json_write_string(stdout, state->binary_path);
    printf(",\"installed\":%s,\"executable\":%s}",
           state->binary_installed ? "true" : "false",
           state->binary_executable ? "true" : "false");
    fputs(",\"plugin\":{\"installed\":", stdout);
    fputs(state->plugin_installed ? "true" : "false", stdout);
    printf(",\"required\":%s,\"so\":",
           state->plugin_required ? "true" : "false");
    wi_json_write_string(stdout, state->plugin_so);
    printf(",\"so_exists\":%s,\"conf\":",
           state->so_exists ? "true" : "false");
    wi_json_write_string(stdout, state->plugin_conf);
    printf(",\"conf_exists\":%s,\"environment_file\":",
           state->conf_exists ? "true" : "false");
    wi_json_write_string(stdout, state->env_file);
    printf(",\"environment_file_exists\":%s,\"searchable\":%s,"
           "\"covered_by\":",
           state->env_file_exists ? "true" : "false",
           state->searchable ? "true" : "false");
    wi_json_write_string(stdout, state->covered_by);
    fputs(",\"search_detail\":", stdout);
    wi_json_write_string(stdout, state->search_detail);
    fputc('}', stdout);
    fputs(",\"socket\":{\"path\":", stdout);
    wi_json_write_string(stdout, state->socket_path);
    printf(",\"checked\":%s,\"connectable\":%s,\"detail\":",
           state->socket_checked ? "true" : "false",
           state->socket_connected ? "true" : "false");
    wi_json_write_string(stdout, state->socket_detail);
    fputc('}', stdout);
    fputs(",\"engine\":{\"version\":", stdout);
    wi_json_write_string(stdout, state->stored_version);
    printf(",\"stored_ok\":%s,\"app_binary\":",
           state->stored_version_ok ? "true" : "false");
    wi_json_write_string(stdout, state->app_binary);
    printf(",\"app_binary_exists\":%s,\"probe\":{\"attempted\":%s,"
           "\"ok\":%s,\"version\":",
           state->app_binary_exists ? "true" : "false",
           state->probe_attempted ? "true" : "false",
           state->probe_ok ? "true" : "false");
    wi_json_write_string(stdout, state->probe_version);
    fputs(",\"error\":", stdout);
    wi_json_write_string(stdout, state->probe_error);
    fputs("}}", stdout);
    fputs(",\"autostart\":{\"expected\":", stdout);
    fputs(state->autostart_expected ? "true" : "false", stdout);
    fputs(",\"unit\":", stdout);
    wi_json_write_string(stdout, state->unit_file);
    printf(",\"present\":%s}", state->unit_exists ? "true" : "false");
    fputs(",\"ibus\":{\"ok\":", stdout);
    fputs(state->ibus_ok ? "true" : "false", stdout);
    fputs(",\"engine\":", stdout);
    wi_json_write_string(stdout, state->ibus_engine);
    printf(",\"engine_exists\":%s,\"engine_executable\":%s",
           state->ibus_engine_exists ? "true" : "false",
           state->ibus_engine_executable ? "true" : "false");
    fputs(",\"component\":", stdout);
    wi_json_write_string(stdout, state->ibus_component);
    printf(",\"component_exists\":%s,\"component_valid\":%s",
           state->ibus_component_exists ? "true" : "false",
           state->ibus_component_valid ? "true" : "false");
    fputs(",\"environment_file\":", stdout);
    wi_json_write_string(stdout, state->ibus_env_file);
    printf(",\"environment_file_exists\":%s,\"environment_covered\":%s",
           state->ibus_env_exists ? "true" : "false",
           state->ibus_env_covers ? "true" : "false");
    fputs(",\"command\":", stdout);
    wi_json_write_string(stdout, state->ibus_command);
    printf(",\"command_found\":%s,\"detail\":",
           state->ibus_command_found ? "true" : "false");
    wi_json_write_string(stdout, state->ibus_detail);
    fputc('}', stdout);
    fputs(",\"errors\":", stdout);
    json_write_messages(stdout, state->errors, state->error_count);
    fputs(",\"warnings\":", stdout);
    json_write_messages(stdout, state->warnings, state->warning_count);
    fputs("}\n", stdout);
}

static void print_doctor_human(const doctor_state *state)
{
    size_t i;

    printf("config   %-4s %s\n", state->config_found ? "ok" : "FAIL",
           state->config_path);
    printf("runtime  %-4s %s\n",
           state->runtime_exists ? "ok" : "FAIL", state->runtime_dir);
    printf("dicts    %-4s %zu checked, %zu failed, %zu missing (%s)\n",
           wdict_report_ok(&state->dicts) ? "ok" : "FAIL",
           state->dicts.checked, state->dicts.failed, state->dicts.missing,
           state->dicts.dir);
    printf("binary   %-4s %s\n",
           state->binary_executable ? "ok" : "FAIL", state->binary_path);
    printf("plugin   %-4s %s | %s\n",
           state->plugin_installed ? "ok" : "FAIL", state->plugin_so,
           state->plugin_conf);
    printf("search   %-4s %s\n", state->searchable ? "ok" : "warn",
           state->search_detail);
    printf("socket   %-4s %s\n",
           state->socket_connected ? "ok" : "warn", state->socket_detail);
    printf("ibus     %-4s %s | %s\n", state->ibus_ok ? "ok" : "warn",
           state->ibus_engine, state->ibus_component);
    printf("engine   %-4s stored=%s probe=%s\n",
           state->stored_version_ok && (!state->probe_attempted
                                        || state->probe_ok)
               ? "ok"
               : "FAIL",
           state->stored_version,
           state->probe_attempted
               ? (state->probe_ok ? state->probe_version : "failed")
               : "not attempted");
    for (i = 0; i < state->warning_count; i++) {
        fprintf(stderr, "doctor: 警告: %s\n", state->warnings[i].text);
    }
    for (i = 0; i < state->error_count; i++) {
        fprintf(stderr, "doctor: 错误: %s\n", state->errors[i].text);
    }
    printf("doctor: %s\n", state->ok ? "OK" : "FAIL");
}

static bool plugin_search_coverage(const winstall_paths *paths,
                                   const doctor_state *state, char *detail,
                                   size_t detail_cap, char *covered_by,
                                   size_t covered_cap)
{
    const char *env = getenv("FCITX_ADDON_DIRS");
    static const char system_so[] = "/usr/lib/x86_64-linux-gnu/fcitx5/wetype.so";

    snprintf(covered_by, covered_cap, "none");
    if (env != NULL && env[0] != '\0') {
        const char *p = env;

        while (*p != '\0') {
            const char *end = strchr(p, ':');
            size_t length = end != NULL ? (size_t)(end - p) : strlen(p);

            while (length > 0 && p[length - 1] == '/') {
                length--;
            }
            if (length == strlen(paths->lib_dir)
                && strncmp(p, paths->lib_dir, length) == 0) {
                snprintf(covered_by, covered_cap, "FCITX_ADDON_DIRS");
                snprintf(detail, detail_cap,
                         "FCITX_ADDON_DIRS 包含 %s（当前会话已生效）",
                         paths->lib_dir);
                return true;
            }
            if (end == NULL) {
                break;
            }
            p = end + 1;
        }
    }
    if (wi_is_regular(system_so)) {
        snprintf(covered_by, covered_cap, "system");
        snprintf(detail, detail_cap, "系统前缀已有插件: %s", system_so);
        return true;
    }
    if (state->env_file_exists) {
        char *content = NULL;
        size_t size = 0;

        if (wi_read_file(paths->env_file, &content, &size)) {
            bool mentions = strstr(content, "FCITX_ADDON_DIRS") != NULL
                            && strstr(content, ".local/lib/fcitx5") != NULL;

            free(content);
            if (mentions) {
                snprintf(covered_by, covered_cap, "environment.d");
                snprintf(detail, detail_cap,
                         "%.120s 已写入 FCITX_ADDON_DIRS（下次登录生效；当前"
                         "会话可手动: FCITX_ADDON_DIRS=%.120s fcitx5 -r "
                         "--replace）",
                         paths->env_file, paths->lib_dir);
                return true;
            }
        }
    }
    snprintf(detail, detail_cap,
             "fcitx5 不会从用户级 lib 目录自动加载 %s；缺少环境变量或"
             "environment.d 文件", paths->lib_dir);
    return false;
}

static void read_runtime_manifest(doctor_state *state)
{
    char *content = NULL;
    size_t size = 0;

    if (!wi_join_path(state->manifest_path, sizeof(state->manifest_path),
                      state->runtime_dir, "runtime.json")) {
        state->manifest_path[0] = '\0';
        return;
    }
    if (!wi_read_file(state->manifest_path, &content, &size)) {
        add_warning(state, "运行时清单不存在: %s", state->manifest_path);
        return;
    }
    state->manifest_found = true;
    if (!wi_json_get_string(content, "mode", state->manifest_mode,
                            sizeof(state->manifest_mode))) {
        snprintf(state->manifest_mode, sizeof(state->manifest_mode),
                 "import");
    }
    if (!wi_json_get_string(content, "app_path", state->manifest_app,
                            sizeof(state->manifest_app))) {
        state->manifest_app[0] = '\0';
    }
    free(content);
    if (state->manifest_app[0] != '\0'
        && strcmp(state->manifest_app, state->app_path) != 0) {
        state->manifest_mismatch = true;
        add_warning(state,
                    "config.json 的 app_path 与 runtime.json 不一致: %s != %s",
                    state->app_path, state->manifest_app);
    }
    if (state->config_found
        && strcmp(state->manifest_mode, state->config.mode) != 0) {
        add_warning(state, "config.json 的 mode 与 runtime.json 不一致: %s != %s",
                    state->config.mode, state->manifest_mode);
    }
}

int wdoctor_run(const wdoctor_options *options, const winstall_config *config,
                const wdoctor_probe *probe)
{
    doctor_state state;
    char raw_prefix[WINSTALL_PATH_CAP];
    const char *prefix = options != NULL ? options->prefix : NULL;
    winstall_paths paths;
    bool have_paths;
    int rc;

    memset(&state, 0, sizeof(state));
    if (options == NULL) {
        return WERR_USAGE;
    }
    if (prefix == NULL || prefix[0] == '\0') {
        if (!winstall_prefix_discover(raw_prefix, sizeof(raw_prefix))
            || !winstall_prefix_absolute(raw_prefix, state.prefix,
                                         sizeof(state.prefix))) {
            fprintf(stderr, "doctor: 无法确定安装 prefix\n");
            return WERR_INPUT;
        }
    } else {
        snprintf(state.prefix, sizeof(state.prefix), "%s", prefix);
    }
    if (config != NULL) {
        state.config = *config;
        state.config_found = config->found;
    }
    winstall_config_path(state.prefix, state.config_path,
                         sizeof(state.config_path));
    snprintf(state.app_path, sizeof(state.app_path), "%s",
             state.config.app_path);
    snprintf(state.stored_version, sizeof(state.stored_version), "%s",
             state.config.version);

    if (!state.config_found) {
        add_error(&state,
                  "config.json 不存在或无法解析: %s；请先运行 wetype install",
                  state.config_path);
    }
    if (state.config_found && state.config.prefix[0] != '\0'
        && strcmp(state.config.prefix, state.prefix) != 0) {
        add_warning(&state, "config.json 记录的 prefix 与当前 prefix 不同: %s",
                    state.config.prefix);
    }
    state.app_exists = wi_is_dir(state.app_path);
    if (state.config_found && !state.app_exists) {
        add_error(&state, "App 路径不存在: %s", state.app_path);
    }

    if (state.config.runtime_dir[0] != '\0') {
        snprintf(state.runtime_dir, sizeof(state.runtime_dir), "%s",
                 state.config.runtime_dir);
    } else {
        char share[WINSTALL_PATH_CAP];

        if (wi_join_path(share, sizeof(share), state.prefix, "share")
            && wi_join_path(state.runtime_dir, sizeof(state.runtime_dir),
                            share, "wetype-linux/runtime")) {
            /* 已填充。 */
        }
    }
    state.runtime_exists = wi_is_dir(state.runtime_dir);
    if (state.config_found && !state.runtime_exists) {
        add_error(&state, "运行时目录不存在: %s", state.runtime_dir);
    }
    if (state.runtime_exists) {
        read_runtime_manifest(&state);
    }

    /* 词典：import 模式校验 App 里的 imeData.bundle；copy 模式校验副本。 */
    if (state.config_found) {
        const char *mode = state.config_found ? state.config.mode
                                              : state.manifest_mode;

        if (strcmp(mode, "copy") == 0) {
            char copy_dir[WINSTALL_PATH_CAP];

            if (!wi_join_path(copy_dir, sizeof(copy_dir), state.runtime_dir,
                              "imeData.bundle")) {
                add_error(&state, "运行时副本路径过长");
            } else if (!wdict_validate_dir(copy_dir, &state.dicts)) {
                add_error(&state, "%s",
                          state.dicts.error[0] != '\0'
                              ? state.dicts.error
                              : "复制运行时词典校验失败");
            }
            if (!state.dicts.index_ok) {
                add_error(&state, "copy 模式但没有可用的运行时词典副本: %s",
                          copy_dir);
            }
        } else if (!wdict_validate_app(state.app_path, &state.dicts)) {
            add_error(&state, "%s",
                      state.dicts.error[0] != '\0'
                          ? state.dicts.error
                          : "词典完整性校验失败");
        }
    }
    if (state.config_found && state.dicts.missing_required_count > 0) {
        char names[WINSTALL_ERROR_CAP];

        join_names(names, sizeof(names), state.dicts.missing_required,
                   state.dicts.missing_required_count);
        add_error(&state, "缺少必需词典: %s", names);
    }
    if (state.config_found && state.dicts.failed_count > 0) {
        char names[WINSTALL_ERROR_CAP];

        join_names(names, sizeof(names), state.dicts.failed_files,
                   state.dicts.failed_count);
        add_error(&state, "md5 校验失败: %s", names);
    }
    if (state.config_found && state.dicts.missing_optional_count > 0) {
        char names[WINSTALL_ERROR_CAP];

        join_names(names, sizeof(names), state.dicts.missing_optional,
                   state.dicts.missing_optional_count);
        add_warning(&state, "index.json 标记的非必需文件缺失: %s", names);
    }
    if (state.config_found && state.dicts.checked == 0
        && state.dicts.index_ok) {
        add_error(&state, "没有实际校验任何词典: %s", state.dicts.index_path);
    }

    if (!wi_join_path(state.binary_path, sizeof(state.binary_path),
                      state.prefix, "bin/wetype")) {
        add_error(&state, "可执行文件路径过长");
    }
    state.binary_installed = wi_is_regular(state.binary_path);
    state.binary_executable = wi_is_executable(state.binary_path);
    if (!state.binary_installed) {
        add_error(&state, "可执行文件未安装: %s", state.binary_path);
    } else if (!state.binary_executable) {
        add_error(&state, "可执行文件没有执行权限: %s", state.binary_path);
    }

    have_paths = wi_paths_resolve(&paths, NULL, 0);
    state.plugin_required = state.config_found ? state.config.plugin : true;
    if (have_paths) {
        snprintf(state.plugin_so, sizeof(state.plugin_so), "%s",
                 paths.plugin_so);
        snprintf(state.plugin_conf, sizeof(state.plugin_conf), "%s",
                 paths.plugin_conf);
        snprintf(state.env_file, sizeof(state.env_file), "%s",
                 paths.env_file);
        snprintf(state.unit_file, sizeof(state.unit_file), "%s",
                 paths.unit_file);
        state.so_exists = wi_is_regular(state.plugin_so);
        state.conf_exists = wi_is_regular(state.plugin_conf);
        state.plugin_installed = state.so_exists && state.conf_exists;
        state.env_file_exists = wi_is_regular(state.env_file);
        state.searchable = plugin_search_coverage(
            &paths, &state, state.search_detail, sizeof(state.search_detail),
            state.covered_by, sizeof(state.covered_by));
    } else {
        snprintf(state.search_detail, sizeof(state.search_detail),
                 "HOME 未设置，无法确定用户级插件路径");
        add_error(&state, "HOME 未设置，无法检查 fcitx5 插件");
    }
    if (state.plugin_required && !state.plugin_installed) {
        if (!state.so_exists) {
            add_error(&state, "fcitx5 插件库未安装: %s", state.plugin_so);
        }
        if (!state.conf_exists) {
            add_error(&state, "fcitx5 addon 元数据未安装: %s",
                      state.plugin_conf);
        }
    } else if (!state.plugin_required && !state.plugin_installed) {
        add_warning(&state, "安装时跳过 fcitx5 插件（--no-plugin）");
    }
    if (state.plugin_installed && have_paths && !state.env_file_exists) {
        add_warning(&state, "缺少 environment.d 文件: %s", state.env_file);
    }
    if (state.plugin_installed && have_paths && !state.searchable) {
        add_warning(&state, "%s", state.search_detail);
    }

    /* IBus 引擎：缺失或未配置只告警（IBus 可能根本未启用）。 */
    {
        char lib_dir[WINSTALL_PATH_CAP];

        if (!wi_join_path(lib_dir, sizeof(lib_dir), state.prefix,
                          "lib/wetype")
            || !wi_join_path(state.ibus_engine, sizeof(state.ibus_engine),
                             lib_dir, "ibus-engine-wetype")) {
            add_warning(&state, "IBus 引擎路径过长");
        } else {
            state.ibus_engine_exists = wi_is_regular(state.ibus_engine);
            state.ibus_engine_executable =
                wi_is_executable(state.ibus_engine);
        }
        if (have_paths) {
            snprintf(state.ibus_component, sizeof(state.ibus_component),
                     "%s", paths.ibus_component);
            snprintf(state.ibus_env_file, sizeof(state.ibus_env_file), "%s",
                     paths.ibus_env_file);
            state.ibus_component_exists =
                wi_is_regular(state.ibus_component);
            state.ibus_env_exists = wi_is_regular(state.ibus_env_file);
            if (state.ibus_component_exists) {
                char *content = NULL;
                size_t size = 0;

                if (wi_read_file(state.ibus_component, &content, &size)) {
                    state.ibus_component_valid =
                        ibus_component_valid(content);
                    free(content);
                }
            }
            if (state.ibus_env_exists) {
                char *content = NULL;
                size_t size = 0;

                if (wi_read_file(state.ibus_env_file, &content, &size)) {
                    state.ibus_env_covers =
                        strstr(content, "IBUS_COMPONENT_PATH=") != NULL
                        && strstr(content, "ibus/component") != NULL
                        && strstr(content, "/usr/share/ibus/component") != NULL;
                    free(content);
                }
            }
        }
        state.ibus_command_found = find_in_path(
            "ibus", state.ibus_command, sizeof(state.ibus_command));
        if (!state.ibus_engine_exists) {
            add_warning(&state, "IBus 引擎未安装: %s", state.ibus_engine);
        } else if (!state.ibus_engine_executable) {
            add_warning(&state, "IBus 引擎不可执行: %s", state.ibus_engine);
        }
        if (!have_paths) {
            add_warning(&state, "HOME 未设置，无法检查 IBus 组件");
        } else if (!state.ibus_component_exists) {
            add_warning(&state, "IBus 组件未安装: %s",
                        state.ibus_component);
        } else if (!state.ibus_component_valid) {
            add_warning(&state,
                        "IBus 组件内容不完整（engine wetype 或 exec）: %s",
                        state.ibus_component);
        }
        if (have_paths && state.ibus_component_exists
            && !state.ibus_env_exists) {
            add_warning(&state,
                        "缺少 IBus environment.d 文件: %s（IBus 1.5.x 不会"
                        "自动扫描用户组件目录）", state.ibus_env_file);
        } else if (have_paths && state.ibus_env_exists
                   && !state.ibus_env_covers) {
            add_warning(&state,
                        "IBus environment.d 未覆盖组件目录或缺少系统目录: %s",
                        state.ibus_env_file);
        }
        if (!state.ibus_command_found) {
            add_warning(&state, "找不到 ibus 命令（IBus 可能未安装）");
        }
        state.ibus_ok = state.ibus_engine_exists
                        && state.ibus_engine_executable
                        && state.ibus_component_exists
                        && state.ibus_component_valid
                        && state.ibus_env_exists
                        && state.ibus_env_covers
                        && state.ibus_command_found;
        if (state.ibus_ok) {
            snprintf(state.ibus_detail, sizeof(state.ibus_detail),
                     "引擎与组件已安装，environment.d 已覆盖用户组件目录"
                     "（重新登录后对 ibus-daemon 生效）");
        } else {
            snprintf(state.ibus_detail, sizeof(state.ibus_detail),
                     "IBus 集成不完整，详见 warnings（IBus 未启用时可忽略）");
        }
    }

    /* 宿主 socket：可选，不存在只是提示。 */
    {
        const char *socket_path = options->socket_path;

        if (socket_path == NULL || socket_path[0] == '\0') {
            char default_path[WINSTALL_PATH_CAP];

            whost_default_socket_path(default_path, sizeof(default_path));
            snprintf(state.socket_path, sizeof(state.socket_path), "%s",
                     default_path);
        } else {
            snprintf(state.socket_path, sizeof(state.socket_path), "%s",
                     socket_path);
        }
        if (wi_path_exists(state.socket_path)) {
            state.socket_checked = true;
            state.socket_connected = wi_socket_connectable(
                state.socket_path, state.socket_detail,
                sizeof(state.socket_detail));
            if (!state.socket_connected) {
                add_warning(&state, "宿主 socket 无法连接: %s",
                            state.socket_detail);
            } else {
                snprintf(state.socket_detail, sizeof(state.socket_detail),
                         "宿主可连接");
            }
        } else {
            snprintf(state.socket_detail, sizeof(state.socket_detail),
                     "宿主未运行（socket 不存在: %.300s）",
                     state.socket_path);
            add_warning(&state, "%s", state.socket_detail);
        }
    }

    /* 引擎版本：配置值是安装时真实调用的结果；probe 是本次现场调用。 */
    state.stored_version_ok = state.stored_version[0] != '\0'
                              && strcmp(state.stored_version, "unknown") != 0;
    if (!state.stored_version_ok) {
        add_error(&state, "config.json 没有有效的引擎版本串");
    }
    if (state.app_exists) {
        if (!util_path_resolve_app(state.app_path, state.app_binary,
                                   sizeof(state.app_binary))) {
            add_error(&state,
                      "找不到引擎可执行文件: %s/Contents/MacOS/WeType",
                      state.app_path);
        } else {
            state.app_binary_exists = wi_is_regular(state.app_binary);
            if (!state.app_binary_exists) {
                add_error(&state, "引擎可执行文件不存在: %s",
                          state.app_binary);
            }
        }
    }
    if (probe != NULL && probe->probed) {
        state.probe_attempted = true;
        state.probe_ok = probe->ok;
        snprintf(state.probe_version, sizeof(state.probe_version), "%s",
                 probe->version);
        snprintf(state.probe_error, sizeof(state.probe_error), "%s",
                 probe->error);
        if (!probe->ok) {
            add_error(&state, "无法从 App 读取引擎版本: %s",
                      probe->error[0] != '\0' ? probe->error : "未知错误");
        } else if (state.stored_version_ok
                   && strcmp(probe->version, state.stored_version) != 0) {
            add_warning(&state,
                        "配置里的引擎版本 %s 与实际 %s 不一致，建议重新"
                        " install", state.stored_version, probe->version);
        }
    } else if (state.app_exists) {
        add_warning(&state, "未执行引擎版本探测");
    }

    state.autostart_expected = state.config_found ? state.config.autostart
                                                  : false;
    state.unit_exists = state.unit_file[0] != '\0'
                        && wi_is_regular(state.unit_file);
    if (state.autostart_expected && !state.unit_exists) {
        add_warning(&state, "systemd unit 不存在: %s", state.unit_file);
    }

    state.ok = state.error_count == 0;
    rc = state.ok ? WERR_OK : WERR_RESULT;
    if (options->json) {
        print_doctor_json(&state);
    } else {
        print_doctor_human(&state);
    }
    if (fflush(stdout) != 0) {
        wlog_error("phase=doctor fd=stdout errno=%d detail=\"%s\"",
                   errno, strerror(errno));
        return WERR_RESULT;
    }
    return rc;
}
