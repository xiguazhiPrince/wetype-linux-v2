#include "host/host.h"

#include "common/log.h"
#include "common/timing.h"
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
    int64_t t_all;
    int64_t t_step;
    int rc;

    t_all = wtiming_now_us();
    t_step = t_all;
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
    wtiming_log("worker", "store_open", t_step);
    t_step = wtiming_now_us();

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
    wtiming_log("worker", "engine_dir", t_step);
    t_step = wtiming_now_us();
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
    wtiming_log("worker", "session_hook", t_step);
    t_step = wtiming_now_us();
    rc = wengine_initialize(macho, engine_dir, &init);
    if (rc != WERR_OK) {
        wlog_error("phase=host step=initialize rc=%d", rc);
        wstore_close(&engine->store);
        free(engine);
        return NULL;
    }
    wtiming_log("worker", "engine_initialize", t_step);
    t_step = wtiming_now_us();
    rc = wtype_install_global_user_id();
    if (rc != WERR_OK) {
        wlog_warn("phase=host step=user_id rc=%d", rc);
    }
    wtiming_log("worker", "user_id", t_step);
    t_step = wtiming_now_us();
    rc = wengine_apply_patches(macho);
    if (rc != WERR_OK) {
        wlog_error("phase=host step=patch rc=%d", rc);
        wstore_close(&engine->store);
        free(engine);
        return NULL;
    }
    wtiming_log("worker", "patches", t_step);
    t_step = wtiming_now_us();
    rc = wtype_patch_log_appender();
    if (rc != WERR_OK) {
        wlog_error("phase=host step=log_appender rc=%d", rc);
        wstore_close(&engine->store);
        free(engine);
        return NULL;
    }
    wtiming_log("worker", "log_appender", t_step);
    t_step = wtiming_now_us();
    /* 官方 App 的 run loop 从 initialize 起就在跑。 */
    wengine_start_io_loops();
    wtiming_log("worker", "io_loops", t_step);
    t_step = wtiming_now_us();

    if (!wtype_locate_dict_dir(app, NULL, dict_dir, sizeof(dict_dir))) {
        wlog_error("phase=host detail=\"找不到 imeData.bundle\"");
        wstore_close(&engine->store);
        free(engine);
        return NULL;
    }
    wtiming_log("worker", "dict_locate", t_step);
    t_step = wtiming_now_us();
    rc = wtype_load_dicts(macho, api, dict_dir, user_dict, false);
    if (rc != WERR_OK) {
        wlog_error("phase=host step=dicts rc=%d", rc);
        wstore_close(&engine->store);
        free(engine);
        return NULL;
    }
    wtiming_log("worker", "dict_load", t_step);
    t_step = wtiming_now_us();

    /* 全局同步状态与会话配置 +0xf8 保持一致。 */
    {
        wsession_group_sync sync;

        memset(&sync, 0, sizeof(sync));
        sync.unknown = 1;
        ((void (*)(wsession_group_sync))(uintptr_t)0x10090a470ULL)(sync);
    }
    wtiming_log("worker", "group_sync", t_step);
    t_step = wtiming_now_us();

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
    wtiming_log("worker", "version", t_step);
    wlog_info("phase=host engine_dir=\"%s\" version=%s", engine_dir,
              engine->version);
    wtiming_log("worker", "engine_init_total", t_all);
    return engine;
}

void whost_engine_free(whost_engine *engine)
{
    if (engine == NULL) {
        return;
    }
    /*
     * 空闲池里的会话不销毁：进程马上就要退出，而 destroy_session 本身
     * 会同步跑引擎并泄漏资源（见 host.h 的池注释），退出路径上没必要付
     * 这个成本。
     */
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
        if (engine->sessions[i].wire_id == id) {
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

/*
 * S13：会话配置指纹。wsession_config 是纯 POD（没有指针，构造时整体
 * memset 0），逐字节哈希即可代表“这个会话是按什么配置建的”。配置变了
 * （模糊音/页大小）就不能复用旧会话。
 */
static uint64_t session_config_hash(const wsession_config *config)
{
    const uint8_t *bytes = (const uint8_t *)config;
    uint64_t hash = 1469598103934665603ULL;    /* FNV-1a 64 */
    size_t i;

    for (i = 0; i < sizeof(*config); i++) {
        hash ^= bytes[i];
        hash *= 1099511628211ULL;
    }
    return hash;
}

static uint64_t session_pool_take(whost_engine *engine, uint64_t config_hash)
{
    size_t i;

    for (i = 0; i < engine->pool_count; i++) {
        if (engine->pool[i].config_hash != config_hash) {
            continue;
        }
        {
            uint64_t handle = engine->pool[i].handle;

            memmove(&engine->pool[i], &engine->pool[i + 1],
                    (engine->pool_count - i - 1) * sizeof(engine->pool[0]));
            engine->pool_count--;
            return handle;
        }
    }
    return 0;
}

static void session_pool_put(whost_engine *engine, uint64_t handle,
                             uint64_t config_hash)
{
    if (engine->pool_count < WHOST_SESSION_POOL_MAX) {
        engine->pool[engine->pool_count].handle = handle;
        engine->pool[engine->pool_count].config_hash = config_hash;
        engine->pool_count++;
        return;
    }
    /*
     * 池满（配置变化频繁时才会发生）：淘汰最久的一项，销毁它再收新的。
     * 池容量是有界的，避免把 32 个会话都攒在内存里。
     */
    wsession_destroy(engine->macho, engine->api, engine->pool[0].handle);
    memmove(&engine->pool[0], &engine->pool[1],
            (WHOST_SESSION_POOL_MAX - 1) * sizeof(engine->pool[0]));
    engine->pool[WHOST_SESSION_POOL_MAX - 1].handle = handle;
    engine->pool[WHOST_SESSION_POOL_MAX - 1].config_hash = config_hash;
}

uint64_t whost_session_open(whost_engine *engine)
{
    wsession_config config;
    uint64_t handle = 0;
    uint64_t config_hash;
    size_t i;
    whost_session *entry = NULL;
    int rc;

    if (engine == NULL) {
        return 0;
    }
    for (i = 0; i < WHOST_MAX_SESSIONS; i++) {
        if (engine->sessions[i].wire_id == 0) {
            entry = &engine->sessions[i];
            break;
        }
    }
    if (entry == NULL) {
        return 0;
    }
    whost_engine_session_config(engine, &config);
    config_hash = session_config_hash(&config);
    memset(entry, 0, sizeof(*entry));

    /*
     * S13：先看空闲池里有没有相同配置的会话。引擎的 destroy_session
     * 不归还全部资源（每次 create+destroy 常驻 RSS +550~610 KB），
     * 而复用只需要一次 reset，连 0.2 ms 都不到。
     */
    handle = session_pool_take(engine, config_hash);
    if (handle != 0) {
        entry->handle = handle;
        entry->config_hash = config_hash;
        engine->session_count++;
        engine->next_session_id++;
        entry->wire_id = engine->next_session_id - 1;
        wlog_verbose("phase=host session=0x%" PRIx64 " reused wire=%" PRIu64,
                     handle, entry->wire_id);
        return entry->wire_id;
    }

    engine->active = NULL;
    rc = wsession_create(engine->macho, engine->api, &config, &handle);
    if (rc != WERR_OK || handle == 0) {
        wlog_error("phase=host step=create_session rc=%d", rc);
        return 0;
    }
    entry->handle = handle;
    entry->config_hash = config_hash;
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
    entry->wire_id = engine->next_session_id - 1;
    wlog_info("phase=host session=0x%" PRIx64 " opened", handle);
    return entry->wire_id;
}

void whost_session_close(whost_engine *engine, uint64_t session)
{
    whost_session *entry = whost_session_by_id(engine, session);
    uint64_t handle;
    uint64_t config_hash;

    if (entry == NULL || entry->handle == 0) {
        return;
    }
    handle = entry->handle;
    config_hash = entry->config_hash;
    if (engine->active == entry) {
        engine->active = NULL;
    }
    /*
     * S13：关闭的会话不销毁，复位后进空闲池。复位期间 active 已清空，
     * 引擎即便回调候选事件也不会写回这个 entry。
     */
    if (wsession_reset(engine->macho, engine->api, handle) != WERR_OK) {
        wsession_destroy(engine->macho, engine->api, handle);
    } else {
        session_pool_put(engine, handle, config_hash);
    }
    wlog_info("phase=host session=0x%" PRIx64 " closed", handle);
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

/*
 * S13：启动就绪探测。
 *
 * 为什么不是“等某个标志”：引擎导出表里只有 user_hot_word 的增删查
 * （wxime_get_user_hot_word / import / set / reset_user_dict），没有
 * “加载完成”状态；官方 App 等的 loguru 文本 "User hot word loaded"
 * 宿主也拿不到（Impl+0x70 的 appender 已被替换成 no-op）。用户词库的
 * 静态索引本身在 wtype_load_dicts 里同步加载完，剩余异步任务（CompactKV
 * 大词典、NNLM 模型）都在引擎自己的线程里，不阻塞会话。
 *
 * 能观测到的最强信号就是真实请求路径本身：建一个探针会话，喂一个按键，
 * 确认引擎同步回调出了候选更新与预编辑串，再关掉。成功即证明
 * create_session / process_input / 候选迭代器 / 事件回调这条链路可用；
 * 失败按 1 ms 退避重试，超时返回错误让监督进程按启动失败重启。
 */
int whost_engine_wait_ready(whost_engine *engine, int timeout_ms)
{
    int64_t start;
    int64_t deadline;
    unsigned attempts = 0;
    int last_rc = WERR_RESULT;

    if (engine == NULL) {
        return WERR_INPUT;
    }
    if (timeout_ms <= 0) {
        timeout_ms = 1;
    }
    start = wtiming_now_us();
    deadline = start + (int64_t)timeout_ms * 1000;
    for (;;) {
        uint64_t wire = whost_session_open(engine);

        attempts++;
        if (wire != 0) {
            whost_session *entry = whost_session_by_id(engine, wire);
            size_t candidates = 0;
            int rc = whost_key(engine, wire, 'n');

            if (entry != NULL) {
                candidates = entry->candidate_count;
            }
            if (rc == WERR_OK && entry != NULL && entry->preedit_len == 1
                && entry->preedit[0] == 'n') {
                whost_session_close(engine, wire);
                wtiming_log("worker", "ready_probe", start);
                wlog_info("phase=worker step=ready_probe attempts=%u"
                          " candidates=%zu", attempts, candidates);
                return WERR_OK;
            }
            last_rc = rc != WERR_OK ? rc : WERR_RESULT;
            whost_session_close(engine, wire);
        } else {
            last_rc = WERR_CALL;
        }
        if (wtiming_now_us() >= deadline) {
            break;
        }
        usleep(1000);
    }
    wlog_error("phase=worker step=ready_probe attempts=%u"
               " detail=\"引擎在 %d ms 内没有接受探针会话\"", attempts,
               timeout_ms);
    wtiming_log("worker", "ready_probe_failed", start);
    return last_rc;
}
