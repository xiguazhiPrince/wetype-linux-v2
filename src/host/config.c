#include "host/config.h"

#include <stdio.h>
#include <string.h>

/*
 * 开放选项的顺序就是 config_get 里 fuzzy 对象的输出顺序，也是配置页上
 * 展示的顺序。前三个用「zh_z」这种读法（与 S11 规格和验收脚本一致），
 * 同时接受引擎字段名 z_zh 的写法；nl 同样接受 n_l。
 */
const whost_fuzzy_option whost_fuzzy_options[WHOST_FUZZY_OPTION_COUNT] = {
    { "zh_z", "z_zh", WSESSION_FUZZY_Z_ZH },
    { "ch_c", "c_ch", WSESSION_FUZZY_C_CH },
    { "sh_s", "s_sh", WSESSION_FUZZY_S_SH },
    { "nl", "n_l", WSESSION_FUZZY_NL },
    { "an_ang", NULL, WSESSION_FUZZY_AN_ANG },
    { "en_eng", NULL, WSESSION_FUZZY_EN_ENG },
    { "in_ing", NULL, WSESSION_FUZZY_IN_ING },
    { "hui_fei", NULL, WSESSION_FUZZY_HUI_FEI },
    { "huang_wang", NULL, WSESSION_FUZZY_HUANG_WANG },
};

void whost_config_defaults(whost_config *config)
{
    if (config == NULL) {
        return;
    }
    memset(config, 0, sizeof(*config));
    config->page_size = WHOST_PAGE_SIZE_DEFAULT;
    config->phrases = true;
    config->clipboard = true;
}

bool whost_config_page_size_valid(long value)
{
    return value >= WHOST_PAGE_SIZE_MIN && value <= WHOST_PAGE_SIZE_MAX;
}

int whost_fuzzy_option_index(const char *name)
{
    int i;

    if (name == NULL) {
        return -1;
    }
    for (i = 0; i < WHOST_FUZZY_OPTION_COUNT; i++) {
        if (strcmp(name, whost_fuzzy_options[i].name) == 0) {
            return i;
        }
        if (whost_fuzzy_options[i].alias != NULL
            && strcmp(name, whost_fuzzy_options[i].alias) == 0) {
            return i;
        }
    }
    return -1;
}

void whost_config_apply_session(const whost_config *config,
                                wsession_config *session)
{
    int i;

    if (config == NULL || session == NULL) {
        return;
    }
    for (i = 0; i < WHOST_FUZZY_OPTION_COUNT; i++) {
        wsession_fuzzy option = whost_fuzzy_options[i].option;

        (void)wsession_config_set_fuzzy(session, option,
                                        config->fuzzy[option]);
    }
}

void whost_session_config_bytes(const wsession_config *session,
                                char out[WHOST_SESSION_HEX_CAP])
{
    const unsigned char *bytes;
    size_t i;

    if (out == NULL) {
        return;
    }
    out[0] = '\0';
    if (session == NULL) {
        return;
    }
    bytes = (const unsigned char *)session + WSESSION_FUZZY_OFFSET;
    for (i = 0; i < WHOST_SESSION_FUZZY_BYTES; i++) {
        (void)snprintf(out + i * 2, 3, "%02x", bytes[i]);
    }
    out[WHOST_SESSION_FUZZY_BYTES * 2] = '\0';
}
