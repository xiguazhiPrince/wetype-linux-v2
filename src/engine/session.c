#include "engine/session.h"

#include "common/log.h"
#include "engine/call.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void wsession_config_init(wsession_config *config)
{
    /*
     * 社区逆向结论：0x138 的 WXIME_SessionConfig 前 0xd0 字节是公共
     * wxime::config（官方构造点 0x1002b0438 memcpy 0x138 也印证是
     * “公共配置 + 0x68 会话选项”）。公共配置里有 4 个 string_view
     * （ptr+int32 len），UserID 构造器（0x101182860）会取其中第 4 个
     * 做 stoull。宿主没有 App 层填这些值，空串会让 create_session 抛
     * std::invalid_argument。这里给 4 个 view 都填 "0"：
     *   +0x40/+0x48, +0x58/+0x60, +0x68/+0x70, +0x78/+0x80
     * 第 4 个是 uin。
     */
    static const char zero[] = "0";

    if (config == NULL) {
        return;
    }
    memset(config, 0, sizeof(*config));
    {
        /*
         * 官方 create_service_session：memcpy(config + 0xf8, &current_group_sync,
         * 40)，current_group_sync = {unknown=true, debug=false, 0,0,0,0}。
         */
        wsession_group_sync sync;

        memset(&sync, 0, sizeof(sync));
        sync.unknown = 1;
        sync.debug = 0;
        memcpy((uint8_t *)config + 0xf8, &sync, sizeof(sync));
    }
    /*
     * 官方构造点 0x1002af765 / 0x1002af837 的两个常量。其余字段在官方
     * 代码里来自运行时设置/环境探测，宿主按 0 处理。
     */
    config->flag_01 = 1;
    config->flag_128 = 1;
    /*
     * 官方 WeTypeX 的 2048 字节 config 是清零的，不含这几个 string_view；
     * 我们之前往 +0x40..+0x80 写 "0" 会覆盖 correction/input/most_likely
     * 等会话选项字节（cloud 开关就在这一带），导致云请求被意外打开。
     * UserID 已由宿主的 install_global_user_id 全局注入，这里保持清零。
     */
    (void)zero;
}

bool wsession_config_set_fuzzy(wsession_config *config, wsession_fuzzy option,
                               bool enabled)
{
    if (config == NULL || (int)option < 0
        || (int)option >= WSESSION_FUZZY_COUNT) {
        return false;
    }
    config->extra_option[5 + (size_t)option] = enabled ? 1 : 0;
    return true;
}

bool wsession_config_get_fuzzy(const wsession_config *config,
                               wsession_fuzzy option)
{
    if (config == NULL || (int)option < 0
        || (int)option >= WSESSION_FUZZY_COUNT) {
        return false;
    }
    return config->extra_option[5 + (size_t)option] != 0;
}

typedef struct {
    const char *symbol;
    size_t offset;
} wsession_export;

int wsession_api_resolve(const wmacho *macho, wsession_api *api)
{
    static const wsession_export exports[] = {
        { "wxime_create_session", offsetof(wsession_api, create) },
        { "wxime_add_session_listener", offsetof(wsession_api, add_listener) },
        { "wxime_process_input", offsetof(wsession_api, process_input) },
        { "wxime_candidate_next", offsetof(wsession_api, candidate_next) },
        { "wxime_select_candidate", offsetof(wsession_api, select_candidate) },
        { "wxime_delete_candidate_iterator",
          offsetof(wsession_api, delete_iterator) },
        { "wxime_add_cell_dict", offsetof(wsession_api, add_cell_dict) },
        { "wxime_config_dict", offsetof(wsession_api, config_dict) },
        { "wxime_reset_user_id", offsetof(wsession_api, reset_user_id) },
        { "wxime_reset_session", offsetof(wsession_api, reset_session) },
        { "wxime_destroy_session", offsetof(wsession_api, destroy_session) },
        { "wxime_session_set_bool_option",
          offsetof(wsession_api, set_bool_option) },
    };
    size_t i;

    if (macho == NULL || api == NULL) {
        return WERR_INPUT;
    }
    memset(api, 0, sizeof(*api));
    for (i = 0; i < sizeof(exports) / sizeof(exports[0]); i++) {
        uint64_t address = 0;
        uint64_t *slot = (uint64_t *)((uint8_t *)api + exports[i].offset);

        if (macho_find_export_trie(macho, exports[i].symbol, &address)
            != WERR_OK) {
            wlog_error("phase=session symbol=\"%s\""
                       " detail=\"dyld export trie 里没有该符号\"",
                       exports[i].symbol);
            return WERR_INPUT;
        }
        *slot = address;
        wlog_verbose("phase=session symbol=\"%s\" address=0x%" PRIx64,
                     exports[i].symbol, address);
    }
    return WERR_OK;
}

int wsession_create(const wmacho *macho, const wsession_api *api,
                    const wsession_config *config, uint64_t *out_handle)
{
    uint64_t args[1];
    uint64_t rax = 0;
    int rc;

    if (macho == NULL || api == NULL || config == NULL
        || out_handle == NULL) {
        return WERR_INPUT;
    }
    *out_handle = 0;
    args[0] = (uint64_t)(uintptr_t)config;
    rc = wcall_multi(api->create, 1, args, &rax);
    if (rc != WERR_OK) {
        return rc;
    }
    wlog_verbose("phase=session call=create_session config=0x%" PRIxPTR
                 " ret=0x%" PRIx64, (uintptr_t)config, rax);
    if (rax == 0) {
        wlog_error("phase=session call=create_session"
                   " detail=\"官方函数返回 NULL 会话\"");
        return WERR_RESULT;
    }
    *out_handle = rax;
    return WERR_OK;
}

int wsession_add_listener(const wmacho *macho, const wsession_api *api,
                          uint64_t session, wsession_listener listener,
                          void *userdata)
{
    uint64_t args[3];
    uint64_t rax = 0;
    int rc;

    if (macho == NULL || api == NULL || session == 0 || listener == NULL) {
        return WERR_INPUT;
    }
    args[0] = session;
    args[1] = (uint64_t)(uintptr_t)listener;
    args[2] = (uint64_t)(uintptr_t)userdata;
    rc = wcall_multi(api->add_listener, 3, args, &rax);
    if (rc != WERR_OK) {
        return rc;
    }
    wlog_verbose("phase=session call=add_session_listener session=0x%" PRIx64
                 " ret=0x%" PRIx64, session, rax);
    return WERR_OK;
}

int wsession_process_input(const wmacho *macho, const wsession_api *api,
                           uint64_t session, const wsession_input *input,
                           int *out_ret)
{
    uint64_t args[5];
    uint64_t rax = 0;
    int rc;

    if (macho == NULL || api == NULL || session == 0 || input == NULL
        || input->text == NULL || input->text_len < 0 || out_ret == NULL) {
        return WERR_INPUT;
    }
    *out_ret = 0;
    args[0] = session;
    args[1] = (uint64_t)(uintptr_t)input->text;
    args[2] = (uint32_t)input->text_len;
    /*
     * 第 4 参是官方调用点传的本地结果结构（rbp-0x58），不是上下文。
     * 结构内容官方也没初始化，宿主给一个足够大的清零缓冲；第 5 参是
     * flags（整串输入为 0x10）。
     */
    /*
     * 官方 WeTypeX：process_input(engine, key, 1, nullptr, 0)。
     * 传本地 result 缓冲会让引擎走另一条路径（之前 hint updater 的
     * 越界异常就来自那里）。
     */
    args[3] = 0;
    args[4] = (uint32_t)input->flags;
    rc = wcall_multi(api->process_input, 5, args, &rax);
    if (rc != WERR_OK) {
        return rc;
    }
    *out_ret = (int)(int32_t)(uint32_t)rax;
    wlog_verbose("phase=session call=process_input session=0x%" PRIx64
                 " text_len=%d flags=0x%x ret=%d", session, input->text_len,
                 input->flags, *out_ret);
    return WERR_OK;
}

int wsession_add_cell_dict(const wmacho *macho, const wsession_api *api,
                           const char *path, int32_t type, int *out_ret)
{
    uint64_t args[3];
    uint64_t rax = 0;
    int rc;

    if (macho == NULL || api == NULL || path == NULL || out_ret == NULL) {
        return WERR_INPUT;
    }
    *out_ret = 0;
    args[0] = (uint64_t)(uintptr_t)path;
    args[1] = (uint32_t)type;
    args[2] = 0;
    rc = wcall_multi(api->add_cell_dict, 3, args, &rax);
    if (rc != WERR_OK) {
        return rc;
    }
    *out_ret = (int)(int32_t)(uint32_t)rax;
    wlog_verbose("phase=session call=add_cell_dict path=\"%s\" type=0x%x"
                 " ret=%d", path, (unsigned)type, *out_ret);
    return WERR_OK;
}

int wsession_config_dicts(const wmacho *macho, const wsession_api *api,
                          const wsession_dict_entry *entries, size_t count,
                          const char *user_dict_path, int *out_ret)
{
    struct {
        uint64_t entries;
        int32_t count;
        uint8_t reserved[4];
        const char *user_dict_path;
    } dict;
    uint64_t args[1];
    uint64_t rax = 0;
    int rc;

    if (macho == NULL || api == NULL || entries == NULL || count == 0
        || count > 4096 || user_dict_path == NULL || out_ret == NULL) {
        return WERR_INPUT;
    }
    memset(&dict, 0, sizeof(dict));
    dict.entries = (uint64_t)(uintptr_t)entries;
    dict.count = (int32_t)count;
    dict.user_dict_path = user_dict_path;
    *out_ret = 0;
    args[0] = (uint64_t)(uintptr_t)&dict;
    rc = wcall_multi(api->config_dict, 1, args, &rax);
    if (rc != WERR_OK) {
        return rc;
    }
    *out_ret = (int)(int32_t)(uint32_t)rax;
    wlog_verbose("phase=session call=config_dict entries=%zu ret=%d", count,
                 *out_ret);
    return WERR_OK;
}

int wsession_reset_user_id(const wmacho *macho, const wsession_api *api,
                           const char *uin)
{
    uint64_t args[2];
    uint64_t rax = 0;
    int rc;

    if (macho == NULL || api == NULL || uin == NULL) {
        return WERR_INPUT;
    }
    args[0] = (uint64_t)(uintptr_t)uin;
    args[1] = (uint64_t)strlen(uin);
    rc = wcall_multi(api->reset_user_id, 2, args, &rax);
    if (rc != WERR_OK) {
        return rc;
    }
    wlog_verbose("phase=session call=reset_user_id uin=\"%s\"", uin);
    return WERR_OK;
}

int wsession_reset(const wmacho *macho, const wsession_api *api,
                   uint64_t session)
{
    uint64_t args[1];
    uint64_t rax = 0;

    if (macho == NULL || api == NULL || session == 0
        || api->reset_session == 0) {
        return WERR_INPUT;
    }
    args[0] = session;
    return wcall_multi(api->reset_session, 1, args, &rax) == WERR_OK
               ? WERR_OK
               : WERR_CALL;
}

int wsession_destroy(const wmacho *macho, const wsession_api *api,
                     uint64_t session)
{
    uint64_t args[1];
    uint64_t rax = 0;

    if (macho == NULL || api == NULL || session == 0
        || api->destroy_session == 0) {
        return WERR_INPUT;
    }
    args[0] = session;
    return wcall_multi(api->destroy_session, 1, args, &rax) == WERR_OK
               ? WERR_OK
               : WERR_CALL;
}

int wsession_set_bool_option(const wmacho *macho, const wsession_api *api,
                             uint64_t session, int key, bool value)
{
    uint64_t args[3];
    uint64_t rax = 0;

    if (macho == NULL || api == NULL || session == 0
        || api->set_bool_option == 0) {
        return WERR_INPUT;
    }
    args[0] = session;
    args[1] = (uint32_t)key;
    args[2] = value ? 1 : 0;
    return wcall_multi(api->set_bool_option, 3, args, &rax) == WERR_OK
               ? WERR_OK
               : WERR_CALL;
}

int wsession_select(const wmacho *macho, const wsession_api *api,
                    uint64_t session, const char *text, uint32_t text_len,
                    const char *id, uint32_t id_len)
{
    uint64_t args[12];
    uint64_t rax = 0;
    int rc;

    if (macho == NULL || api == NULL || session == 0 || text == NULL) {
        return WERR_INPUT;
    }
    memset(args, 0, sizeof(args));
    args[0] = session;
    args[1] = (uint64_t)(uintptr_t)text;
    args[2] = text_len;
    args[3] = (uint64_t)(uintptr_t)id;
    args[4] = id_len;
    rc = wcall_multi(api->select_candidate, 12, args, &rax);
    if (rc != WERR_OK) {
        return rc;
    }
    wlog_verbose("phase=session call=select_candidate ret=0x%" PRIx64, rax);
    return WERR_OK;
}

int wsession_delete_iterator(const wmacho *macho, const wsession_api *api,
                             uint64_t iterator)
{
    uint64_t args[1];
    uint64_t rax = 0;

    if (macho == NULL || api == NULL || iterator == 0
        || api->delete_iterator == 0) {
        return WERR_INPUT;
    }
    args[0] = iterator;
    if (wcall_multi(api->delete_iterator, 1, args, &rax) != WERR_OK) {
        return WERR_CALL;
    }
    return WERR_OK;
}

int wsession_candidate_next(const wmacho *macho, const wsession_api *api,
                            uint64_t iterator, wsession_candidate *out)
{
    uint64_t args[2];
    uint64_t rax = 0;
    int rc;

    if (macho == NULL || api == NULL || iterator == 0 || out == NULL) {
        return -1;
    }
    memset(out, 0, sizeof(*out));
    args[0] = iterator;
    args[1] = (uint64_t)(uintptr_t)out;
    rc = wcall_multi(api->candidate_next, 2, args, &rax);
    if (rc != WERR_OK) {
        return -1;
    }
    return (rax & 0xffu) != 0 ? 1 : 0;
}

/*
 * 从官方内存里复制 const char* + 长度。长度必须 >0、< 1 MiB，且源地址
 * 落在可读映射里；先按 /proc/self/maps 判断，再逐字节拷贝（官方字符串
 * 不保证 NUL 结尾，候选结构里长度是权威）。
 */
static bool copy_bounded(const char *source, int32_t length, char *out,
                         size_t out_size)
{
    size_t span;
    size_t want;

    if (source == NULL || length <= 0 || out == NULL || out_size == 0) {
        return false;
    }
    if ((uint64_t)length > (1u << 20)) {
        return false;
    }
    span = wcall_readable_span((uintptr_t)source, (size_t)length);
    if (span < (size_t)length) {
        return false;
    }
    want = (size_t)length;
    if (want >= out_size) {
        want = out_size - 1;
    }
    memcpy(out, source, want);
    out[want] = '\0';
    return true;
}

bool wsession_candidate_text(const wsession_candidate *candidate, char *out,
                             size_t out_size)
{
    if (candidate == NULL) {
        return false;
    }
    return copy_bounded(candidate->text, candidate->text_len, out, out_size);
}

bool wsession_candidate_comment(const wsession_candidate *candidate,
                                char *out, size_t out_size)
{
    if (candidate == NULL) {
        return false;
    }
    return copy_bounded(candidate->comment, candidate->comment_len, out,
                        out_size);
}
