#ifndef WETYPE_ENGINE_TYPE_H
#define WETYPE_ENGINE_TYPE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "engine/session.h"
#include "macho/macho.h"

#define WTYPE_MAX_CANDIDATES 64
#define WTYPE_TEXT_CAP 512

typedef struct {
    const char *app;          /* .app 目录，用于定位 imeData.bundle */
    const char *engine_dir;   /* 引擎可写目录（state/ 下） */
    const char *dict_dir;     /* 显式指定 imeData.bundle 目录 */
    const char *text;         /* 要喂给引擎的 ASCII 拼音 */
    int select;               /* 0 = 不选词；1 起 */
    bool json;
    bool keys;                /* 逐键喂入（默认整串） */
    bool load_all;            /* 加载 index.json 外的全部已知词典 */
    bool no_dicts;            /* 不加载词典（诊断用） */
    bool dump_events;         /* 打印监听器原始事件（诊断用） */
} wtype_options;

typedef struct {
    int index;                /* 1 起 */
    char text[WTYPE_TEXT_CAP];
    char comment[WTYPE_TEXT_CAP];
    char id[128];             /* 官方候选 id（select_candidate 用） */
    uint32_t id_len;
} wtype_candidate;

typedef struct {
    char input[WTYPE_TEXT_CAP];
    wtype_candidate candidates[WTYPE_MAX_CANDIDATES];
    size_t count;
    bool committed;
    char committed_text[WTYPE_TEXT_CAP];
} wtype_result;

/*
 * 完成“初始化 → 加载词典 → 建会话 → 注册监听 → 喂输入 → 收候选 → 选词”。
 * macho/api 必须已经映射/绑定完成。
 * 返回 WERR_OK / WERR_INPUT / WERR_CALL / WERR_RESULT。
 */
int wtype_run(const wmacho *macho, const wsession_api *api,
              const wtype_options *options, wtype_result *result);

/*
 * 默认引擎目录（用户态数据）：$XDG_DATA_HOME/wetype-linux/state/engine，
 * 回退 $HOME/.local/share/wetype-linux/state/engine，再回退
 * /tmp/wetype-linux-<uid>/state/engine。
 */
bool wtype_default_engine_dir(char *out, size_t out_size);

/*
 * 从 .app 目录定位 imeData.bundle：
 *   <app>/Contents/Resources/imeData.bundle
 *   <app>/Contents/Resources
 * 也接受直接指定的 bundle 目录。命中返回 true。
 */
bool wtype_locate_dict_dir(const char *app, const char *explicit_dir,
                           char *out, size_t out_size);

/*
 * 日志 appender 运行时补丁：把 wxime::logging::Manager 的 Impl+0x70
 * 换成宿主的 no-op 假 appender。成功返回 WERR_OK，地址校验失败返回
 * WERR_INPUT（版本不匹配）。
 */
int wtype_patch_log_appender(void);

/* 宿主复用：装 index.json 全量非 cell 词典（含 synth），供 host 子命令使用。 */
int wtype_load_dicts(const wmacho *macho, const wsession_api *api,
                     const char *dict_dir, const char *user_dict_path,
                     bool load_all);

/* 宿主复用：把 UserID 写进引擎全局槽（S06 的 install_global_user_id）。 */
int wtype_install_global_user_id(void);

#endif /* WETYPE_ENGINE_TYPE_H */
