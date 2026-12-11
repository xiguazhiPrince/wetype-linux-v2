#ifndef WETYPE_INSTALL_DICTS_H
#define WETYPE_INSTALL_DICTS_H

#include "install/install.h"

#include <stdbool.h>
#include <stddef.h>

/* 官方清单里标记为必需、缺一不可的关键词典。 */
#define WDICT_REQUIRED_COUNT 4

typedef struct {
    char dir[WINSTALL_PATH_CAP];
    char index_path[WINSTALL_PATH_CAP];
    bool index_ok;
    size_t entries;              /* index.json 里的条目数 */
    size_t checked;              /* 实际做了 md5 校验的文件数 */
    size_t failed;               /* md5 不匹配或读文件失败 */
    size_t missing;              /* in_ime_data=true 但磁盘上不存在 */
    char failed_files[WINSTALL_MAX_ENTRIES][WINSTALL_MAX_NAME];
    size_t failed_count;
    char missing_required[WINSTALL_MAX_ENTRIES][WINSTALL_MAX_NAME];
    size_t missing_required_count;
    char missing_optional[WINSTALL_MAX_ENTRIES][WINSTALL_MAX_NAME];
    size_t missing_optional_count;
    char error[WINSTALL_ERROR_CAP];
} wdict_report;

/* 按 index.json 对目录里的词典做 md5 校验；总是填充 report。 */
bool wdict_validate_dir(const char *dict_dir, wdict_report *report);

/* 用 wtype_locate_dict_dir 从 App 定位后校验。 */
bool wdict_validate_app(const char *app_path, wdict_report *report);

bool wdict_is_required(const char *name);

/* index 可解析、校验数 > 0、无失败、无必需缺失。 */
bool wdict_report_ok(const wdict_report *report);

void wdict_report_clear(wdict_report *report);

#endif /* WETYPE_INSTALL_DICTS_H */
