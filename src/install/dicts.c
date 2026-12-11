#include "install/dicts.h"

#include "common/log.h"
#include "common/md5.h"
#include "engine/type.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static const char *const k_required_dicts[WDICT_REQUIRED_COUNT] = {
    "bwcnmac.bin",
    "bccn.bin",
    "hpmac_base.bin",
    "lmcnmac.bin",
};

bool wdict_is_required(const char *name)
{
    size_t i;

    if (name == NULL) {
        return false;
    }
    for (i = 0; i < WDICT_REQUIRED_COUNT; i++) {
        if (strcmp(name, k_required_dicts[i]) == 0) {
            return true;
        }
    }
    return false;
}

void wdict_report_clear(wdict_report *report)
{
    if (report != NULL) {
        memset(report, 0, sizeof(*report));
    }
}

bool wdict_report_ok(const wdict_report *report)
{
    if (report == NULL) {
        return false;
    }
    return report->index_ok && report->checked > 0 && report->failed == 0
           && report->missing_required_count == 0;
}

static char *read_whole_file(const char *path, size_t *out_size)
{
    FILE *file;
    long size;
    char *buffer;
    size_t read_size;

    file = fopen(path, "rb");
    if (file == NULL) {
        return NULL;
    }
    if (fseek(file, 0, SEEK_END) != 0) {
        fclose(file);
        return NULL;
    }
    size = ftell(file);
    if (size <= 0 || fseek(file, 0, SEEK_SET) != 0) {
        fclose(file);
        return NULL;
    }
    buffer = malloc((size_t)size + 1);
    if (buffer == NULL) {
        fclose(file);
        return NULL;
    }
    read_size = fread(buffer, 1, (size_t)size, file);
    if (ferror(file)) {
        free(buffer);
        fclose(file);
        return NULL;
    }
    fclose(file);
    buffer[read_size] = '\0';
    *out_size = read_size;
    return buffer;
}

static const char *skip_space(const char *p)
{
    while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') {
        p++;
    }
    return p;
}

/* 在扁平对象 [begin,end) 里取字符串字段；不处理转义（清单里没有）。 */
static bool object_string(const char *begin, const char *end, const char *key,
                          char *out, size_t out_size)
{
    char pattern[64];
    const char *hit;
    const char *p;
    size_t used = 0;

    if (begin == NULL || end == NULL || out == NULL || out_size == 0) {
        return false;
    }
    if (snprintf(pattern, sizeof(pattern), "\"%s\"", key)
        <= 0) {
        return false;
    }
    hit = strstr(begin, pattern);
    if (hit == NULL || hit >= end) {
        return false;
    }
    p = skip_space(hit + strlen(pattern));
    if (*p != ':') {
        return false;
    }
    p = skip_space(p + 1);
    if (*p != '"') {
        return false;
    }
    p++;
    while (p < end && *p != '"') {
        if (used + 1 < out_size) {
            out[used] = *p;
        }
        used++;
        p++;
    }
    if (p >= end) {
        return false;
    }
    out[used < out_size ? used : out_size - 1] = '\0';
    return true;
}

static bool object_bool(const char *begin, const char *end, const char *key,
                        bool *out)
{
    char pattern[64];
    const char *hit;
    const char *p;

    if (begin == NULL || end == NULL || out == NULL) {
        return false;
    }
    if (snprintf(pattern, sizeof(pattern), "\"%s\"", key) <= 0) {
        return false;
    }
    hit = strstr(begin, pattern);
    if (hit == NULL || hit >= end) {
        return false;
    }
    p = skip_space(hit + strlen(pattern));
    if (*p != ':') {
        return false;
    }
    p = skip_space(p + 1);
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

static void add_unique_name(char names[WINSTALL_MAX_ENTRIES][WINSTALL_MAX_NAME],
                            size_t *count, const char *name)
{
    size_t i;

    if (*count >= WINSTALL_MAX_ENTRIES) {
        return;
    }
    for (i = 0; i < *count; i++) {
        if (strcmp(names[i], name) == 0) {
            return;
        }
    }
    snprintf(names[*count], WINSTALL_MAX_NAME, "%s", name);
    (*count)++;
}

bool wdict_validate_dir(const char *dict_dir, wdict_report *report)
{
    char *buffer = NULL;
    size_t size = 0;
    size_t parse_errors = 0;
    bool seen_required[WDICT_REQUIRED_COUNT] = { false, false, false, false };
    const char *p;
    size_t i;

    if (report == NULL) {
        return false;
    }
    wdict_report_clear(report);
    if (dict_dir == NULL || dict_dir[0] == '\0') {
        snprintf(report->error, sizeof(report->error),
                 "词典目录为空");
        return false;
    }
    snprintf(report->dir, sizeof(report->dir), "%s", dict_dir);
    if (snprintf(report->index_path, sizeof(report->index_path),
                 "%s/index.json", dict_dir)
        <= 0) {
        snprintf(report->error, sizeof(report->error), "index.json 路径过长");
        return false;
    }
    buffer = read_whole_file(report->index_path, &size);
    if (buffer == NULL) {
        snprintf(report->error, sizeof(report->error),
                 "index.json 不存在或无法读取: %.300s",
                 report->index_path);
        return false;
    }

    p = buffer;
    for (;;) {
        const char *begin = strchr(p, '{');
        const char *end;
        char name[WINSTALL_MAX_NAME] = "";
        char expected[WMD5_HEX_SIZE] = "";
        char actual[WMD5_HEX_SIZE] = "";
        char path[WINSTALL_PATH_CAP];
        bool in_ime_data = false;
        bool have_in_ime_data;
        struct stat st;
        int saved = 0;

        if (begin == NULL) {
            break;
        }
        end = strchr(begin + 1, '}');
        if (end == NULL) {
            parse_errors++;
            break;
        }
        if (!object_string(begin, end, "name", name, sizeof(name))
            || name[0] == '\0') {
            /* 非条目对象或损坏条目：记一次解析失败，继续扫描。 */
            parse_errors++;
            p = end + 1;
            continue;
        }
        report->entries++;
        have_in_ime_data =
            object_bool(begin, end, "in_ime_data", &in_ime_data);
        if (!have_in_ime_data) {
            parse_errors++;
            p = end + 1;
            continue;
        }
        if (!in_ime_data) {
            p = end + 1;
            continue;
        }
        for (i = 0; i < WDICT_REQUIRED_COUNT; i++) {
            if (strcmp(name, k_required_dicts[i]) == 0) {
                seen_required[i] = true;
            }
        }
        if (!object_string(begin, end, "md5", expected, sizeof(expected))
            || strlen(expected) != WMD5_HEX_SIZE - 1) {
            parse_errors++;
            p = end + 1;
            continue;
        }
        if (snprintf(path, sizeof(path), "%s/%s", dict_dir, name) <= 0) {
            parse_errors++;
            p = end + 1;
            continue;
        }
        if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
            report->missing++;
            if (wdict_is_required(name)) {
                add_unique_name(report->missing_required,
                                &report->missing_required_count, name);
            } else {
                add_unique_name(report->missing_optional,
                                &report->missing_optional_count, name);
            }
            p = end + 1;
            continue;
        }
        report->checked++;
        if (!wmd5_file_hex(path, actual, NULL, &saved)) {
            report->failed++;
            add_unique_name(report->failed_files, &report->failed_count, name);
            wlog_warn("phase=install dict=\"%s\" errno=%d detail=\"读取失败: %s\"",
                      path, saved, strerror(saved));
            p = end + 1;
            continue;
        }
        if (strcmp(actual, expected) != 0) {
            report->failed++;
            add_unique_name(report->failed_files, &report->failed_count, name);
            wlog_warn("phase=install dict=\"%s\" expected_md5=\"%s\""
                      " actual_md5=\"%s\" detail=\"md5 不匹配\"",
                      path, expected, actual);
        }
        p = end + 1;
    }
    free(buffer);

    for (i = 0; i < WDICT_REQUIRED_COUNT; i++) {
        if (!seen_required[i]) {
            add_unique_name(report->missing_required,
                            &report->missing_required_count,
                            k_required_dicts[i]);
        }
    }
    if (report->entries == 0) {
        snprintf(report->error, sizeof(report->error),
                 "index.json 没有可用条目: %.300s", report->index_path);
        return false;
    }
    if (parse_errors > 0) {
        snprintf(report->error, sizeof(report->error),
                 "index.json 有 %zu 个条目无法解析: %.300s", parse_errors,
                 report->index_path);
        return false;
    }
    report->index_ok = true;
    if (report->failed > 0) {
        snprintf(report->error, sizeof(report->error),
                 "%zu 个词典 md5 校验失败", report->failed);
    } else if (report->missing_required_count > 0) {
        snprintf(report->error, sizeof(report->error),
                 "%zu 个必需词典缺失", report->missing_required_count);
    } else if (report->checked == 0) {
        snprintf(report->error, sizeof(report->error),
                 "没有可校验的词典（index.json 标记的文件都不在磁盘上）");
    }
    return wdict_report_ok(report);
}

bool wdict_validate_app(const char *app_path, wdict_report *report)
{
    char dict_dir[WINSTALL_PATH_CAP];

    if (report == NULL) {
        return false;
    }
    wdict_report_clear(report);
    if (app_path == NULL || app_path[0] == '\0') {
        snprintf(report->error, sizeof(report->error), "未配置 App 路径");
        return false;
    }
    if (!wtype_locate_dict_dir(app_path, NULL, dict_dir, sizeof(dict_dir))) {
        snprintf(report->error, sizeof(report->error),
                 "找不到 imeData.bundle: %s", app_path);
        return false;
    }
    return wdict_validate_dir(dict_dir, report);
}
