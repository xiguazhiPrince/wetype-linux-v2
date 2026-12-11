#ifndef WETYPE_HOST_PROTOCOL_H
#define WETYPE_HOST_PROTOCOL_H

#include <stdbool.h>
#include <stddef.h>

#include "host/host.h"

typedef struct {
    char op[32];
    uint64_t session;
    bool has_session;
    long index;
    bool has_index;
    char text[WHOST_TEXT_CAP];
    bool has_text;
    char key[8];
    bool has_key;
    long key_int;
    bool has_key_int;
    long value;
    bool has_value;
} whost_request;

/* 解析一行 ndjson 请求；返回 0 成功，-1 非法 JSON。 */
int whost_parse_request(const char *line, whost_request *request);

/* JSON 字符串转义（不写引号）。 */
void whost_json_escape(const char *input, char *output, size_t capacity);

#endif
