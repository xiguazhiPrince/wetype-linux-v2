#ifndef WETYPE_HOST_PROTOCOL_H
#define WETYPE_HOST_PROTOCOL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>

#include "host/host.h"

#define WHOST_OP_CAP 32
#define WHOST_KEY_CAP 8
#define WHOST_TRIGGER_CAP (WSTORE_TRIGGER_MAX + 1)
#define WHOST_REQUEST_TEXT_CAP (WSTORE_CLIP_TEXT_MAX + 1)

typedef struct {
    char op[WHOST_OP_CAP];
    uint64_t session;
    bool has_session;
    long index;
    bool has_index;
    char text[WHOST_REQUEST_TEXT_CAP];
    bool has_text;
    char key[WHOST_KEY_CAP];
    bool has_key;
    long key_int;
    bool has_key_int;
    long value;
    bool has_value;
    char trigger[WHOST_TRIGGER_CAP];
    bool has_trigger;
    long limit;
    bool has_limit;
    /* S11 config_set：fuzzy 对象、page_size、phrases、clipboard。 */
    bool fuzzy[WSESSION_FUZZY_COUNT];
    bool has_fuzzy[WSESSION_FUZZY_COUNT];
    long page_size;
    bool has_page_size;
    bool phrases;
    bool has_phrases;
    bool clipboard;
    bool has_clipboard;
    bool too_large;   /* 字符串字段超出容量，响应应报 field too long */
} whost_request;

/* 解析一行 ndjson 请求；返回 0 成功，-1 非法 JSON。 */
int whost_parse_request(const char *line, whost_request *request);

/* JSON 字符串转义（不写引号）。 */
void whost_json_escape(const char *input, char *output, size_t capacity);

/* 直接向流里写一个带引号的 JSON 字符串（转义规则同 whost_json_escape）。 */
void whost_json_write_string(FILE *stream, const char *input);

#endif
