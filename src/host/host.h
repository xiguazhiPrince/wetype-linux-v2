#ifndef WETYPE_HOST_H
#define WETYPE_HOST_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "engine/session.h"
#include "macho/macho.h"
#include "store/store.h"

#define WHOST_MAX_CANDIDATES 32
#define WHOST_TEXT_CAP 256        /* 预编辑串上限 */
/* 候选/上屏文本上限（常用语最长 4096 字节，再留 NUL） */
#define WHOST_CANDIDATE_CAP (WSTORE_PHRASE_TEXT_MAX + 1)
#define WHOST_MAX_SESSIONS 32

typedef struct whost_engine whost_engine;

typedef struct {
    char text[WHOST_CANDIDATE_CAP];
    char id[128];
    uint32_t id_len;
    bool from_phrase;
} whost_candidate;

typedef struct {
    uint64_t handle;
    char preedit[WHOST_TEXT_CAP];
    size_t preedit_len;
    whost_candidate candidates[WHOST_MAX_CANDIDATES];
    size_t candidate_count;
    bool committed;
    char committed_text[WHOST_CANDIDATE_CAP];
} whost_session;

struct whost_engine {
    const wmacho *macho;
    const wsession_api *api;
    char version[64];
    wstore store;
    whost_session sessions[WHOST_MAX_SESSIONS];
    size_t session_count;
    uint64_t next_session_id;
    whost_session *active;
};

/* 引擎初始化：initialize → patch/hook → io loop → 词典 → group sync。 */
whost_engine *whost_engine_init(const char *app, const wmacho *macho,
                                const wsession_api *api, bool verbose);
void whost_engine_free(whost_engine *engine);
const char *whost_engine_version(const whost_engine *engine);
size_t whost_engine_session_count(const whost_engine *engine);

whost_session *whost_session_find(whost_engine *engine, uint64_t id);
uint64_t whost_session_open(whost_engine *engine);
void whost_session_close(whost_engine *engine, uint64_t session);
int whost_key(whost_engine *engine, uint64_t session, char key);
whost_session *whost_session_by_id(whost_engine *engine, uint64_t id);
int whost_select(whost_engine *engine, uint64_t session, int index,
                 const char *text);
int whost_reset(whost_engine *engine, uint64_t session);
int whost_set_option(whost_engine *engine, uint64_t session, int key,
                     bool value);

/* 常驻宿主主循环。 */
int whost_run(const char *app, const wmacho *macho, const wsession_api *api,
              const char *socket_path, bool json, bool verbose,
              const char *engine_dir);

#endif
