#ifndef WETYPE_HOST_CONFIG_H
#define WETYPE_HOST_CONFIG_H

#include <stdbool.h>
#include <stddef.h>

#include "engine/session.h"

/*
 * S11：输入选项（模糊音、候选个数、常用语/剪贴板开关）。
 *
 * 配置源是 fcitx5 的配置页（WetypeConfig），经 ndjson 的 config_set 下发到
 * 宿主。宿主只在内存里保存，不落盘：fcitx5 自己的配置文件是唯一持久化
 * 位置，重启宿主后由插件重新推送。
 *
 * 模糊音真正影响输入：新建会话时按这份配置写 wsession_config 的
 * +0x0d..+0x1f（见 docs/11-config.md）。已有会话的 config 在创建时就已
 * 复制给引擎，后续修改不追溯。
 */

/* 开放给用户的 9 个模糊音开关。 */
#define WHOST_FUZZY_OPTION_COUNT 9
/* 会话 config 里模糊音字节区（+0x0d..+0x1f，19 字节）。 */
#define WHOST_SESSION_FUZZY_BYTES WSESSION_FUZZY_COUNT
#define WHOST_SESSION_HEX_CAP (WHOST_SESSION_FUZZY_BYTES * 2 + 1)

#define WHOST_PAGE_SIZE_DEFAULT 5
#define WHOST_PAGE_SIZE_MIN 3
#define WHOST_PAGE_SIZE_MAX 9

/*
 * 协议名到 wsession_fuzzy 的映射。name 是 config_get 输出、config_set 与
 * CLI 使用的规范名；alias 是同一开关的另一种常见写法（调用方只传小写）。
 */
typedef struct {
    const char *name;
    const char *alias;   /* 没有别名时为 NULL */
    wsession_fuzzy option;
} whost_fuzzy_option;

extern const whost_fuzzy_option whost_fuzzy_options[WHOST_FUZZY_OPTION_COUNT];

typedef struct {
    /* 按 wsession_fuzzy 下标保存；只使用开放给用户的 9 个，其余恒为 false。 */
    bool fuzzy[WSESSION_FUZZY_COUNT];
    int page_size;
    bool phrases;
    bool clipboard;
} whost_config;

/* 默认值：模糊音全关、候选 5 个、常用语与剪贴板开启。 */
void whost_config_defaults(whost_config *config);

/* 候选个数是否落在 3..9。 */
bool whost_config_page_size_valid(long value);

/* 按协议名/别名查开放选项，返回 whost_fuzzy_options 的下标；未命中 -1。 */
int whost_fuzzy_option_index(const char *name);

/* 把开放选项的开关写进新会话 config（未开放的位保持 config 原值 0）。 */
void whost_config_apply_session(const whost_config *config,
                                wsession_config *session);

/*
 * 把会话 config 的 +0x0d..+0x1f 共 19 字节写成 38 个小写十六进制字符。
 * 调用方传入的必须是**将要交给 wxime_create_session 的那份 config**。
 */
void whost_session_config_bytes(const wsession_config *session,
                                char out[WHOST_SESSION_HEX_CAP]);

#endif /* WETYPE_HOST_CONFIG_H */
