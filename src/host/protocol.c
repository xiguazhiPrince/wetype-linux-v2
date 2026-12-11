#include "host/protocol.h"

#include "host/config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *skip_ws(const char *p)
{
    while (p != NULL && (*p == ' ' || *p == '\t' || *p == '\r'
                         || *p == '\n')) {
        p++;
    }
    return p;
}

static int hex_value(char c)
{
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

static void append_decoded(char *out, size_t capacity, size_t *used,
                           unsigned char byte)
{
    if (out != NULL && *used + 1 < capacity) {
        out[*used] = (char)byte;
    }
    (*used)++;
}

static void append_codepoint(char *out, size_t capacity, size_t *used,
                             unsigned code)
{
    if (code < 0x80) {
        append_decoded(out, capacity, used, (unsigned char)code);
    } else if (code < 0x800) {
        append_decoded(out, capacity, used,
                       (unsigned char)(0xc0 | (code >> 6)));
        append_decoded(out, capacity, used,
                       (unsigned char)(0x80 | (code & 0x3f)));
    } else if (code < 0x10000) {
        append_decoded(out, capacity, used,
                       (unsigned char)(0xe0 | (code >> 12)));
        append_decoded(out, capacity, used,
                       (unsigned char)(0x80 | ((code >> 6) & 0x3f)));
        append_decoded(out, capacity, used,
                       (unsigned char)(0x80 | (code & 0x3f)));
    } else {
        append_decoded(out, capacity, used,
                       (unsigned char)(0xf0 | (code >> 18)));
        append_decoded(out, capacity, used,
                       (unsigned char)(0x80 | ((code >> 12) & 0x3f)));
        append_decoded(out, capacity, used,
                       (unsigned char)(0x80 | ((code >> 6) & 0x3f)));
        append_decoded(out, capacity, used,
                       (unsigned char)(0x80 | (code & 0x3f)));
    }
}

/*
 * 解析 JSON 字符串。out 可以为 NULL（只计数）；容量不够时按原长度截断，
 * 调用方通过 out_length 判断是否溢出。返回值指向右引号之后，失败返回 NULL。
 */
static const char *parse_string(const char *p, char *out, size_t capacity,
                                size_t *out_length)
{
    size_t used = 0;

    if (p == NULL || *p != '"') {
        return NULL;
    }
    p++;
    while (*p != '\0' && *p != '"') {
        unsigned char value = (unsigned char)*p;

        if (value == '\\') {
            p++;
            if (*p == 'u') {
                unsigned code = 0;
                int i;

                p++;
                for (i = 0; i < 4; i++) {
                    int digit;

                    if (p[i] == '\0') {
                        return NULL;
                    }
                    digit = hex_value(p[i]);
                    if (digit < 0) {
                        return NULL;
                    }
                    code = code * 16u + (unsigned)digit;
                }
                p += 4;
                if (code >= 0xd800 && code <= 0xdbff && p[0] == '\\'
                    && p[1] == 'u') {
                    unsigned low = 0;
                    bool valid = true;

                    for (i = 0; i < 4; i++) {
                        int digit;

                        if (p[2 + i] == '\0') {
                            valid = false;
                            break;
                        }
                        digit = hex_value(p[2 + i]);
                        if (digit < 0) {
                            valid = false;
                            break;
                        }
                        low = low * 16u + (unsigned)digit;
                    }
                    if (valid && low >= 0xdc00 && low <= 0xdfff) {
                        code = 0x10000u + ((code - 0xd800u) << 10)
                               + (low - 0xdc00u);
                        p += 6;
                    }
                }
                append_codepoint(out, capacity, &used, code);
                continue;
            }
            switch (*p) {
            case '"':
                value = '"';
                break;
            case '\\':
                value = '\\';
                break;
            case '/':
                value = '/';
                break;
            case 'b':
                value = '\b';
                break;
            case 'f':
                value = '\f';
                break;
            case 'n':
                value = '\n';
                break;
            case 'r':
                value = '\r';
                break;
            case 't':
                value = '\t';
                break;
            default:
                return NULL;
            }
            p++;
        } else {
            p++;
        }
        append_decoded(out, capacity, &used, value);
    }
    if (*p != '"') {
        return NULL;
    }
    if (out != NULL && capacity > 0) {
        out[used < capacity ? used : capacity - 1] = '\0';
    }
    if (out_length != NULL) {
        *out_length = used;
    }
    return p + 1;
}

static const char *parse_number(const char *p, long *out)
{
    char *end = NULL;
    long value = strtol(p, &end, 10);

    if (end == p) {
        return NULL;
    }
    if (out != NULL) {
        *out = value;
    }
    return end;
}

/* 跳过任意 JSON 值（未知字段用；嵌套深度有上限，防畸形输入）。 */
static const char *skip_json_value(const char *p, int depth)
{
    p = skip_ws(p);
    if (p == NULL || depth > 32) {
        return NULL;
    }
    if (*p == '"') {
        return parse_string(p, NULL, 0, NULL);
    }
    if (*p == '{') {
        p = skip_ws(p + 1);
        if (*p == '}') {
            return p + 1;
        }
        for (;;) {
            p = parse_string(p, NULL, 0, NULL);
            if (p == NULL) {
                return NULL;
            }
            p = skip_ws(p);
            if (*p != ':') {
                return NULL;
            }
            p = skip_json_value(p + 1, depth + 1);
            if (p == NULL) {
                return NULL;
            }
            p = skip_ws(p);
            if (*p == ',') {
                p = skip_ws(p + 1);
                continue;
            }
            if (*p == '}') {
                return p + 1;
            }
            return NULL;
        }
    }
    if (*p == '[') {
        p = skip_ws(p + 1);
        if (*p == ']') {
            return p + 1;
        }
        for (;;) {
            p = skip_json_value(p, depth + 1);
            if (p == NULL) {
                return NULL;
            }
            p = skip_ws(p);
            if (*p == ',') {
                p = skip_ws(p + 1);
                continue;
            }
            if (*p == ']') {
                return p + 1;
            }
            return NULL;
        }
    }
    if (strncmp(p, "true", 4) == 0) {
        return p + 4;
    }
    if (strncmp(p, "false", 5) == 0) {
        return p + 5;
    }
    if (strncmp(p, "null", 4) == 0) {
        return p + 4;
    }
    if (*p == '-' || (*p >= '0' && *p <= '9')) {
        long ignored = 0;

        return parse_number(p, &ignored);
    }
    return NULL;
}

/*
 * S11：config_set 的 fuzzy 对象。键用 host/config.c 里的规范名或别名；
 * 未知键按「忽略未知配置」处理（与 fcitx5 配置反序列化一致），值不是
 * bool 才算非法 JSON。
 */
static const char *parse_fuzzy_object(const char *p, whost_request *request)
{
    p = skip_ws(p + 1);
    if (*p == '}') {
        return p + 1;
    }
    for (;;) {
        char key[64];
        size_t key_length = 0;
        bool value;
        int index;

        p = parse_string(p, key, sizeof(key), &key_length);
        if (p == NULL || key_length >= sizeof(key)) {
            return NULL;
        }
        p = skip_ws(p);
        if (*p != ':') {
            return NULL;
        }
        p = skip_ws(p + 1);
        if (strncmp(p, "true", 4) == 0) {
            value = true;
            p += 4;
        } else if (strncmp(p, "false", 5) == 0) {
            value = false;
            p += 5;
        } else {
            return NULL;
        }
        index = whost_fuzzy_option_index(key);
        if (index >= 0) {
            /* request 的数组按 wsession_fuzzy 枚举下标存，不按表下标。 */
            wsession_fuzzy option = whost_fuzzy_options[index].option;

            request->fuzzy[option] = value;
            request->has_fuzzy[option] = true;
        }
        p = skip_ws(p);
        if (*p == ',') {
            p = skip_ws(p + 1);
            continue;
        }
        if (*p == '}') {
            return p + 1;
        }
        return NULL;
    }
}

static const char *parse_value(const char *p, const char *key,
                               whost_request *request)
{
    p = skip_ws(p);
    if (*p == '{') {
        if (strcmp(key, "fuzzy") == 0) {
            return parse_fuzzy_object(p, request);
        }
        return skip_json_value(p, 0);
    }
    if (*p == '[') {
        return skip_json_value(p, 0);
    }
    if (*p == '"') {
        char *out = NULL;
        size_t capacity = 0;
        size_t length = 0;

        if (strcmp(key, "op") == 0) {
            out = request->op;
            capacity = sizeof(request->op);
        } else if (strcmp(key, "text") == 0) {
            out = request->text;
            capacity = sizeof(request->text);
            request->has_text = true;
        } else if (strcmp(key, "key") == 0) {
            out = request->key;
            capacity = sizeof(request->key);
            request->has_key = true;
        } else if (strcmp(key, "trigger") == 0) {
            out = request->trigger;
            capacity = sizeof(request->trigger);
            request->has_trigger = true;
        }
        p = parse_string(p, out, capacity, &length);
        if (p == NULL) {
            return NULL;
        }
        if (out != NULL && length >= capacity) {
            request->too_large = true;
        }
        return p;
    }
    if (*p == 't' && strncmp(p, "true", 4) == 0) {
        if (strcmp(key, "value") == 0) {
            request->value = 1;
            request->has_value = true;
        } else if (strcmp(key, "phrases") == 0) {
            request->phrases = true;
            request->has_phrases = true;
        } else if (strcmp(key, "clipboard") == 0) {
            request->clipboard = true;
            request->has_clipboard = true;
        }
        return p + 4;
    }
    if (*p == 'f' && strncmp(p, "false", 5) == 0) {
        if (strcmp(key, "value") == 0) {
            request->value = 0;
            request->has_value = true;
        } else if (strcmp(key, "phrases") == 0) {
            request->phrases = false;
            request->has_phrases = true;
        } else if (strcmp(key, "clipboard") == 0) {
            request->clipboard = false;
            request->has_clipboard = true;
        }
        return p + 5;
    }
    if (*p == '-' || (*p >= '0' && *p <= '9')) {
        long number = 0;

        p = parse_number(p, &number);
        if (p == NULL) {
            return NULL;
        }
        if (strcmp(key, "session") == 0) {
            request->session = (uint64_t)number;
            request->has_session = true;
        } else if (strcmp(key, "index") == 0) {
            request->index = number;
            request->has_index = true;
        } else if (strcmp(key, "key") == 0) {
            request->key_int = number;
            request->has_key_int = true;
        } else if (strcmp(key, "value") == 0) {
            request->value = number;
            request->has_value = true;
        } else if (strcmp(key, "limit") == 0) {
            request->limit = number;
            request->has_limit = true;
        } else if (strcmp(key, "page_size") == 0) {
            request->page_size = number;
            request->has_page_size = true;
        }
        return p;
    }
    return NULL;
}

int whost_parse_request(const char *line, whost_request *request)
{
    const char *p;

    if (line == NULL || request == NULL) {
        return -1;
    }
    memset(request, 0, sizeof(*request));
    p = skip_ws(line);
    if (*p != '{') {
        return -1;
    }
    p = skip_ws(p + 1);
    if (*p == '}') {
        return 0;
    }
    for (;;) {
        char key[64];
        size_t key_length = 0;

        p = parse_string(p, key, sizeof(key), &key_length);
        if (p == NULL || key_length >= sizeof(key)) {
            return -1;
        }
        p = skip_ws(p);
        if (*p != ':') {
            return -1;
        }
        p = parse_value(p + 1, key, request);
        if (p == NULL) {
            return -1;
        }
        p = skip_ws(p);
        if (*p == ',') {
            p = skip_ws(p + 1);
            continue;
        }
        if (*p == '}') {
            return 0;
        }
        return -1;
    }
}

void whost_json_escape(const char *input, char *output, size_t capacity)
{
    size_t used = 0;
    const char *p = input != NULL ? input : "";

    while (*p != '\0' && used + 1 < capacity) {
        unsigned char c = (unsigned char)*p;

        if (c == '"' || c == '\\') {
            if (used + 3 >= capacity) {
                break;
            }
            output[used++] = '\\';
            output[used++] = (char)c;
        } else if (c < 0x20) {
            if (used + 7 >= capacity) {
                break;
            }
            used += (size_t)snprintf(output + used, capacity - used,
                                     "\\u%04x", c);
        } else {
            output[used++] = (char)c;
        }
        p++;
    }
    if (capacity > 0) {
        output[used < capacity ? used : capacity - 1] = '\0';
    }
}

void whost_json_write_string(FILE *stream, const char *input)
{
    const unsigned char *p =
        (const unsigned char *)(input != NULL ? input : "");

    fputc('"', stream);
    for (; *p != '\0'; p++) {
        switch (*p) {
        case '"':
            fputs("\\\"", stream);
            break;
        case '\\':
            fputs("\\\\", stream);
            break;
        case '\b':
            fputs("\\b", stream);
            break;
        case '\f':
            fputs("\\f", stream);
            break;
        case '\n':
            fputs("\\n", stream);
            break;
        case '\r':
            fputs("\\r", stream);
            break;
        case '\t':
            fputs("\\t", stream);
            break;
        default:
            if (*p < 0x20) {
                fprintf(stream, "\\u%04x", (unsigned)*p);
            } else {
                fputc((int)*p, stream);
            }
            break;
        }
    }
    fputc('"', stream);
}
