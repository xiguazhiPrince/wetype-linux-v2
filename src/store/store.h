#ifndef WETYPE_STORE_STORE_H
#define WETYPE_STORE_STORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * S09：本地常用语（phrases.jsonl）与剪贴板历史（clipboard.jsonl）。
 *
 * 存储格式与语义见 docs/09-phrases.md：
 *   - 常用语：trigger 1–16 字节可打印 ASCII（大小写不敏感），text ≤ 4096 字节，
 *     同一 trigger 只保留一条，上限 2000 条，超出淘汰最久未更新的；
 *   - 剪贴板：按 SHA-256 前 16 个十六进制字符去重，最新的排最前，上限 500 条，
 *     单条 ≤ 65536 字节。
 *
 * 所有写操作都走「临时文件 + rename」，读写在进程内串行；两个进程同时写时
 * 接受最后写入者胜。
 */

#define WSTORE_TRIGGER_MAX 16
#define WSTORE_PHRASE_TEXT_MAX 4096
#define WSTORE_CLIP_TEXT_MAX 65536
#define WSTORE_MAX_PHRASES 2000
#define WSTORE_MAX_CLIPS 500
#define WSTORE_HASH_HEX 16

typedef struct {
    char *trigger;
    char *text;
    long long updated;
} wstore_phrase;

typedef struct {
    char *text;
    long long updated;
    char hash[WSTORE_HASH_HEX + 1];
} wstore_clip;

typedef struct {
    char home[4096];
    char phrases_path[4096];
    char clips_path[4096];
    wstore_phrase *phrases;
    size_t phrase_count;
    size_t phrase_capacity;
    wstore_clip *clips;
    size_t clip_count;
    size_t clip_capacity;
} wstore;

/*
 * 解析数据目录：优先 $WETYPE_HOME；否则沿用既有约定
 * $XDG_DATA_HOME/wetype-linux 或 $HOME/.local/share/wetype-linux。
 * 只计算路径，不创建目录。成功返回 true。
 */
bool wstore_home(char *out, size_t capacity);

/* 创建数据目录并一次性加载两个 JSONL 文件。返回 WERR_OK / WERR_RESULT。 */
int wstore_open(wstore *store);
void wstore_close(wstore *store);

/*
 * 常用语写入/删除。trigger 非法或 text 超长返回 WERR_INPUT；磁盘写入失败
 * 返回 WERR_RESULT。remove 对不存在的 trigger 幂等（*removed=false）。
 */
int wstore_phrase_add(wstore *store, const char *trigger, const char *text);
int wstore_phrase_remove(wstore *store, const char *trigger, bool *removed);

/* 按 trigger 查找（大小写不敏感）；未命中返回 NULL。 */
const wstore_phrase *wstore_phrase_lookup_case(const wstore *store,
                                               const char *trigger);

/* 剪贴板写入/清空。超长返回 WERR_INPUT，去重后置顶。 */
int wstore_clip_add(wstore *store, const char *text);
int wstore_clip_clear(wstore *store, size_t *cleared);

/* 把 text 的 SHA-256 摘要写成 16 个十六进制字符（+NUL）。 */
void wstore_hash_hex16(const char *text, char out[WSTORE_HASH_HEX + 1]);

#endif /* WETYPE_STORE_STORE_H */
