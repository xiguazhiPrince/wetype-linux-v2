#include "host/host.h"

#include "common/log.h"
#include "engine/call.h"
#include "engine/init.h"
#include "engine/loop.h"
#include "engine/patch.h"
#include "engine/type.h"

#include <errno.h>
#include <inttypes.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void host_fatal_handler(const char *message, int length)
{
    fprintf(stderr, "FATAL %.*s\n", length, message != NULL ? message : "");
    fflush(stderr);
    _exit(90);
}

static void host_listener(uint64_t session, const int32_t *types,
                          void *const *payloads, uint32_t count, void *opaque);

static void collect_iterator(whost_engine *engine, uint64_t iterator)
{
    whost_session *entry = engine->active;

    if (entry == NULL || iterator == 0) {
        return;
    }
    while (entry->candidate_count < WHOST_MAX_CANDIDATES) {
        wsession_candidate record;
        whost_candidate *slot;
        const char *text = NULL;
        uint32_t text_len = 0;
        const char *id = NULL;
        uint32_t id_len = 0;
        int rc;

        memset(&record, 0, sizeof(record));
        rc = wsession_candidate_next(engine->macho, engine->api, iterator,
                                     &record);
        if (rc <= 0) {
            break;
        }
        memcpy(&text, (const char *)&record + 0x00, 8);
        memcpy(&text_len, (const char *)&record + 0x08, 4);
        memcpy(&id, (const char *)&record + 0x20, 8);
        memcpy(&id_len, (const char *)&record + 0x28, 4);
        slot = &entry->candidates[entry->candidate_count];
        memset(slot, 0, sizeof(*slot));
        if (text != NULL && text_len > 0) {
            size_t n = text_len < sizeof(slot->text) - 1
                           ? text_len
                           : sizeof(slot->text) - 1;

            memcpy(slot->text, text, n);
            slot->text[n] = '\0';
        }
        if (id == NULL || id_len == 0 || id_len >= sizeof(slot->id)) {
            /* 没有可用 id 的候选无法安全上屏（引擎会 FATAL），跳过。 */
            continue;
        }
        memcpy(slot->id, id, id_len);
        slot->id_len = id_len;
        entry->candidate_count++;
    }
}

static void host_listener(uint64_t session, const int32_t *types,
                          void *const *payloads, uint32_t count, void *opaque)
{
    whost_engine *engine = (whost_engine *)opaque;
    whost_session *entry = engine->active;
    uint32_t i;

    (void)session;
    if (entry == NULL) {
        return;
    }
    for (i = 0; i < count; i++) {
        int32_t type = types != NULL ? types[i] : -1;
        void *payload = payloads != NULL ? payloads[i] : NULL;

        if (payload == NULL) {
            continue;
        }
        if (type == 0) {
            uint64_t iterator = 0;
            uint64_t cloud = 0;

            entry->candidate_count = 0;
            memcpy(&iterator, payload, 8);
            memcpy(&cloud, (const char *)payload + 16, 8);
            if (!entry->awaiting_key) {
                collect_iterator(engine, iterator);
                if (cloud != 0 && cloud != iterator) {
                    collect_iterator(engine, cloud);
                }
            }
            if (iterator != 0) {
                wsession_delete_iterator(engine->macho, engine->api,
                                         iterator);
            }
            if (cloud != 0 && cloud != iterator) {
                wsession_delete_iterator(engine->macho, engine->api, cloud);
            }
        } else if (type == 2) {
            const char *text = NULL;
            uint32_t length = 0;

            memcpy(&text, payload, 8);
            memcpy(&length, (const char *)payload + 8, 4);
            if (text != NULL && length > 0) {
                size_t n = length < sizeof(entry->committed_text) - 1
                               ? length
                               : sizeof(entry->committed_text) - 1;

                memcpy(entry->committed_text, text, n);
                entry->committed_text[n] = '\0';
                entry->committed = true;
            }
        }
    }
}

whost_engine *whost_engine_init(const char *app, const wmacho *macho,
                                const wsession_api *api, bool verbose)
{
    whost_engine *engine;
    wengine_init_result init;
    char engine_dir[4096];
    char dict_dir[4096];
    char user_dict[4096];
    char version_addr = 0;
    uint64_t version_fn = 0;
    int rc;

    (void)version_addr;
    if (app == NULL || macho == NULL || api == NULL) {
        return NULL;
    }
    if (verbose) {
        wlog_set_verbose(true);
    }
    engine = calloc(1, sizeof(*engine));
    if (engine == NULL) {
        return NULL;
    }
    engine->macho = macho;
    engine->api = api;
    engine->next_session_id = 1;
    whost_config_defaults(&engine->config);
    if (wstore_open(&engine->store) != WERR_OK) {
        wlog_error("phase=host step=store detail=\"无法加载本地常用语/剪贴板\"");
        free(engine);
        return NULL;
    }

    if (!wtype_default_engine_dir(engine_dir, sizeof(engine_dir))) {
        wlog_error("phase=host detail=\"无法确定引擎目录\"");
        wstore_close(&engine->store);
        free(engine);
        return NULL;
    }
    snprintf(user_dict, sizeof(user_dict), "%s/user_dict", engine_dir);
    mkdir(engine_dir, 0775);
    mkdir(user_dict, 0775);

    rc = wtype_install_global_user_id();
    if (rc != WERR_OK) {
        wlog_warn("phase=host step=user_id pre rc=%d", rc);
    }
    wengine_set_fatal_handler(host_fatal_handler);
    rc = wengine_install_session_hook(macho);
    if (rc != WERR_OK) {
        wlog_error("phase=host step=session_hook rc=%d", rc);
        wstore_close(&engine->store);
        free(engine);
        return NULL;
    }
    rc = wengine_install_fatal_hook(macho);
    if (rc != WERR_OK) {
        wlog_warn("phase=host step=fatal_hook rc=%d", rc);
    }
    rc = wengine_initialize(macho, engine_dir, &init);
    if (rc != WERR_OK) {
        wlog_error("phase=host step=initialize rc=%d", rc);
        wstore_close(&engine->store);
        free(engine);
        return NULL;
    }
    rc = wtype_install_global_user_id();
    if (rc != WERR_OK) {
        wlog_warn("phase=host step=user_id rc=%d", rc);
    }
    rc = wengine_apply_patches(macho);
    if (rc != WERR_OK) {
        wlog_error("phase=host step=patch rc=%d", rc);
        wstore_close(&engine->store);
        free(engine);
        return NULL;
    }
    rc = wtype_patch_log_appender();
    if (rc != WERR_OK) {
        wlog_error("phase=host step=log_appender rc=%d", rc);
        wstore_close(&engine->store);
        free(engine);
        return NULL;
    }
    /* 官方 App 的 run loop 从 initialize 起就在跑。 */
    wengine_start_io_loops();

    if (!wtype_locate_dict_dir(app, NULL, dict_dir, sizeof(dict_dir))) {
        wlog_error("phase=host detail=\"找不到 imeData.bundle\"");
        wstore_close(&engine->store);
        free(engine);
        return NULL;
    }
    rc = wtype_load_dicts(macho, api, dict_dir, user_dict, false);
    if (rc != WERR_OK) {
        wlog_error("phase=host step=dicts rc=%d", rc);
        wstore_close(&engine->store);
        free(engine);
        return NULL;
    }

    /* 全局同步状态与会话配置 +0xf8 保持一致。 */
    {
        wsession_group_sync sync;

        memset(&sync, 0, sizeof(sync));
        sync.unknown = 1;
        ((void (*)(wsession_group_sync))(uintptr_t)0x10090a470ULL)(sync);
    }

    if (macho_find_export_trie(macho, "wxime_get_version", &version_fn)
        == WERR_OK) {
        wcall_result result;

        memset(&result, 0, sizeof(result));
        if (wcall_cstring(version_fn, &result) == WERR_OK) {
            snprintf(engine->version, sizeof(engine->version), "%s",
                     result.text);
        }
    }
    if (engine->version[0] == '\0') {
        snprintf(engine->version, sizeof(engine->version), "unknown");
    }
    wlog_info("phase=host engine_dir=\"%s\" version=%s", engine_dir,
              engine->version);
    return engine;
}

void whost_engine_free(whost_engine *engine)
{
    if (engine == NULL) {
        return;
    }
    wstore_close(&engine->store);
    free(engine);
}

const char *whost_engine_version(const whost_engine *engine)
{
    return engine != NULL ? engine->version : "unknown";
}

size_t whost_engine_session_count(const whost_engine *engine)
{
    return engine != NULL ? engine->session_count : 0;
}

whost_session *whost_session_by_id(whost_engine *engine, uint64_t id)
{
    size_t i;

    if (engine == NULL) {
        return NULL;
    }
    for (i = 0; i < WHOST_MAX_SESSIONS; i++) {
        if (engine->sessions[i].handle == id) {
            return &engine->sessions[i];
        }
    }
    return NULL;
}

whost_session *whost_session_find(whost_engine *engine, uint64_t id)
{
    return whost_session_by_id(engine, id);
}

void whost_engine_session_config(const whost_engine *engine,
                                 wsession_config *config)
{
    if (config == NULL) {
        return;
    }
    wsession_config_init(config);
    if (engine != NULL) {
        whost_config_apply_session(&engine->config, config);
    }
}

uint64_t whost_session_open(whost_engine *engine)
{
    wsession_config config;
    uint64_t handle = 0;
    size_t i;
    whost_session *entry = NULL;
    int rc;

    if (engine == NULL) {
        return 0;
    }
    for (i = 0; i < WHOST_MAX_SESSIONS; i++) {
        if (engine->sessions[i].handle == 0) {
            entry = &engine->sessions[i];
            break;
        }
    }
    if (entry == NULL) {
        return 0;
    }
    whost_engine_session_config(engine, &config);
    engine->active = NULL;
    rc = wsession_create(engine->macho, engine->api, &config, &handle);
    if (rc != WERR_OK || handle == 0) {
        wlog_error("phase=host step=create_session rc=%d", rc);
        return 0;
    }
    memset(entry, 0, sizeof(*entry));
    entry->handle = handle;
    rc = wsession_add_listener(engine->macho, engine->api, handle,
                               host_listener, engine);
    if (rc != WERR_OK) {
        wlog_error("phase=host step=add_listener rc=%d", rc);
        wsession_destroy(engine->macho, engine->api, handle);
        memset(entry, 0, sizeof(*entry));
        return 0;
    }
    engine->session_count++;
    engine->next_session_id++;
    wlog_info("phase=host session=0x%" PRIx64 " opened", handle);
    return engine->next_session_id - 1;
}

void whost_session_close(whost_engine *engine, uint64_t session)
{
    whost_session *entry = whost_session_by_id(engine, session);

    if (entry == NULL || entry->handle == 0) {
        return;
    }
    if (engine->active == entry) {
        engine->active = NULL;
    }
    wsession_destroy(engine->macho, engine->api, entry->handle);
    wlog_info("phase=host session=0x%" PRIx64 " closed", entry->handle);
    memset(entry, 0, sizeof(*entry));
    if (engine->session_count > 0) {
        engine->session_count--;
    }
}

/*
 * S09：预编辑串（大小写不敏感）恰好等于某条常用语的 trigger 时，把该短语
 * 插到候选列表最前面；其余候选依次后移，超出上限时丢弃最后一项。
 */
static void inject_phrase_candidate(whost_engine *engine, whost_session *entry)
{
    const wstore_phrase *phrase;
    size_t length;

    if (engine == NULL || entry == NULL || entry->preedit[0] == '\0') {
        return;
    }
    phrase = wstore_phrase_lookup_case(&engine->store, entry->preedit);
    if (phrase == NULL) {
        return;
    }
    if (entry->candidate_count >= WHOST_MAX_CANDIDATES) {
        entry->candidate_count = WHOST_MAX_CANDIDATES - 1;
    }
    memmove(&entry->candidates[1], &entry->candidates[0],
            entry->candidate_count * sizeof(entry->candidates[0]));
    memset(&entry->candidates[0], 0, sizeof(entry->candidates[0]));
    length = strlen(phrase->text);
    if (length >= sizeof(entry->candidates[0].text)) {
        length = sizeof(entry->candidates[0].text) - 1;
    }
    memcpy(entry->candidates[0].text, phrase->text, length);
    entry->candidates[0].text[length] = '\0';
    entry->candidates[0].from_phrase = true;
    entry->candidate_count++;
}

int whost_key(whost_engine *engine, uint64_t session, char key)
{
    whost_session *entry = whost_session_by_id(engine, session);
    wsession_input input;
    int ret = 0;
    int rc;

    if (entry == NULL || entry->handle == 0) {
        return WERR_INPUT;
    }
    if ((unsigned char)key < 0x20 || (unsigned char)key > 0x7e) {
        return WERR_INPUT;
    }
    entry->candidate_count = 0;
    entry->awaiting_key = false;
    entry->committed = false;
    entry->committed_text[0] = '\0';
    memset(&input, 0, sizeof(input));
    input.text = &key;
    input.text_len = 1;
    input.context = "";
    input.flags = 0;
    engine->active = entry;
    rc = wsession_process_input(engine->macho, engine->api, entry->handle,
                                &input, &ret);
    engine->active = NULL;
    if (rc != WERR_OK) {
        return rc;
    }
    if (entry->preedit_len + 1 < sizeof(entry->preedit)) {
        entry->preedit[entry->preedit_len++] = key;
        entry->preedit[entry->preedit_len] = '\0';
    }
    if (engine->config.phrases) {
        inject_phrase_candidate(engine, entry);
    }
    return WERR_OK;
}

int whost_select(whost_engine *engine, uint64_t session, int index,
                 const char *text)
{
    whost_session *entry = whost_session_by_id(engine, session);
    const char *chosen_text = NULL;
    const char *chosen_id = NULL;
    uint32_t chosen_id_len = 0;
    bool chosen_from_phrase = false;
    /*
     * 选中项必须复制到本地：wsession_select 会同步跑引擎，期间可能回调
     * 候选事件（listener 覆盖 entry->candidates），让 chosen_id 指向的
     * 内存当场失效，引擎于是判定 invalid candidate_id 并 FATAL 退出。
     * 长句输入更容易触发（候选更新更频繁），表现为“按空格选词打不出来”。
     */
    char chosen_text_buf[WHOST_CANDIDATE_CAP];
    char chosen_id_buf[512];
    int rc;

    if (entry == NULL || entry->handle == 0) {
        return WERR_INPUT;
    }
    /*
     * 上屏之后、下一次按键之前不存在可选的候选：此时引擎内部候选 id
     * 已经换代，拿旧 id 去 select 会让引擎 FATAL(invalid candidate_id)
     * 直接退出（实测输入中途崩溃）。这里必须先拒绝。
     */
    if (entry->awaiting_key) {
        return WERR_INPUT;
    }
    if (text != NULL && text[0] != '\0') {
        size_t i;

        for (i = 0; i < entry->candidate_count; i++) {
            if (strcmp(entry->candidates[i].text, text) == 0) {
                chosen_text = entry->candidates[i].text;
                chosen_id = entry->candidates[i].id;
                chosen_id_len = entry->candidates[i].id_len;
                chosen_from_phrase = entry->candidates[i].from_phrase;
                break;
            }
        }
        if (chosen_text == NULL) {
            return WERR_INPUT;
        }
    } else {
        if (index < 1 || (size_t)index > entry->candidate_count) {
            return WERR_INPUT;
        }
        chosen_text = entry->candidates[index - 1].text;
        chosen_id = entry->candidates[index - 1].id;
        chosen_id_len = entry->candidates[index - 1].id_len;
        chosen_from_phrase = entry->candidates[index - 1].from_phrase;
    }
    entry->committed = false;
    entry->committed_text[0] = '\0';
    snprintf(chosen_text_buf, sizeof(chosen_text_buf), "%s", chosen_text);
    chosen_text = chosen_text_buf;
    if (chosen_id != NULL && chosen_id_len > 0
        && chosen_id_len < sizeof(chosen_id_buf)) {
        memcpy(chosen_id_buf, chosen_id, chosen_id_len);
        chosen_id_buf[chosen_id_len] = '\0';
        chosen_id = chosen_id_buf;
    } else {
        chosen_id = NULL;
        chosen_id_len = 0;
    }
    if (chosen_from_phrase) {
        int reset_rc;

        /*
         * 常用语不是引擎候选：直接上屏短语文本，同时把引擎会话复位，
         * 避免预编辑串留在引擎里影响后续按键。
         */
        snprintf(entry->committed_text, sizeof(entry->committed_text), "%s",
                 chosen_text);
        engine->active = entry;
        reset_rc = wsession_reset(engine->macho, engine->api, entry->handle);
        engine->active = NULL;
        if (reset_rc != WERR_OK) {
            wlog_warn("phase=host step=phrase_reset rc=%d", reset_rc);
        }
        entry->committed = true;
        entry->preedit[0] = '\0';
        entry->preedit_len = 0;
        entry->candidate_count = 0;
        entry->awaiting_key = true;
        return WERR_OK;
    }
    engine->active = entry;
    rc = wsession_select(engine->macho, engine->api, entry->handle,
                         chosen_text, (uint32_t)strlen(chosen_text),
                         chosen_id, chosen_id_len);
    engine->active = NULL;
    if (rc != WERR_OK) {
        return rc;
    }
    if (!entry->committed) {
        snprintf(entry->committed_text, sizeof(entry->committed_text), "%s",
                 chosen_text);
        entry->committed = true;
    }
    entry->preedit[0] = '\0';
    entry->preedit_len = 0;
    entry->candidate_count = 0;
    entry->awaiting_key = true;
    return WERR_OK;
}

int whost_reset(whost_engine *engine, uint64_t session)
{
    whost_session *entry = whost_session_by_id(engine, session);
    int rc;

    if (entry == NULL || entry->handle == 0) {
        return WERR_INPUT;
    }
    engine->active = entry;
    rc = wsession_reset(engine->macho, engine->api, entry->handle);
    engine->active = NULL;
    wlog_verbose("phase=host reset rc=%d handle=0x%" PRIx64, rc,
                 entry->handle);
    entry->preedit[0] = '\0';
    entry->preedit_len = 0;
    entry->candidate_count = 0;
    entry->awaiting_key = false;
    entry->committed = false;
    entry->committed_text[0] = '\0';
    return rc;
}

int whost_set_option(whost_engine *engine, uint64_t session, int key,
                     bool value)
{
    whost_session *entry = whost_session_by_id(engine, session);

    if (entry == NULL || entry->handle == 0) {
        return WERR_INPUT;
    }
    return wsession_set_bool_option(engine->macho, engine->api,
                                    entry->handle, key, value);
}
