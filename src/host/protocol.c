#include "host/protocol.h"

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

static const char *parse_string(const char *p, char *out, size_t capacity)
{
    size_t used = 0;

    if (p == NULL || *p != '"') {
        return NULL;
    }
    p++;
    while (*p != '\0' && *p != '"') {
        char value = *p;

        if (value == '\\') {
            p++;
            switch (*p) {
            case '"': value = '"'; break;
            case '\\': value = '\\'; break;
            case '/': value = '/'; break;
            case 'b': value = '\b'; break;
            case 'f': value = '\f'; break;
            case 'n': value = '\n'; break;
            case 'r': value = '\r'; break;
            case 't': value = '\t'; break;
            case 'u': {
                unsigned code = 0;
                int i;

                for (i = 0; i < 4; i++) {
                    char c = p[1 + i];
                    unsigned digit;

                    if (c >= '0' && c <= '9') {
                        digit = (unsigned)(c - '0');
                    } else if (c >= 'a' && c <= 'f') {
                        digit = (unsigned)(c - 'a' + 10);
                    } else if (c >= 'A' && c <= 'F') {
                        digit = (unsigned)(c - 'A' + 10);
                    } else {
                        return NULL;
                    }
                    code = code * 16 + digit;
                }
                p += 4;
                /* 只保留 ASCII，非 ASCII 按 '?' 处理（协议只传 ASCII）。 */
                value = code < 0x80 ? (char)code : '?';
                break;
            }
            default:
                return NULL;
            }
        }
        if (out != NULL && used + 1 < capacity) {
            out[used] = value;
        }
        used++;
        p++;
    }
    if (*p != '"') {
        return NULL;
    }
    if (out != NULL && capacity > 0) {
        out[used < capacity ? used : capacity - 1] = '\0';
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

static const char *parse_value(const char *p, const char *key,
                               whost_request *request)
{
    p = skip_ws(p);
    if (*p == '"') {
        char buffer[WHOST_TEXT_CAP];

        p = parse_string(p, buffer, sizeof(buffer));
        if (p == NULL) {
            return NULL;
        }
        if (strcmp(key, "op") == 0) {
            snprintf(request->op, sizeof(request->op), "%s", buffer);
        } else if (strcmp(key, "text") == 0) {
            snprintf(request->text, sizeof(request->text), "%s", buffer);
            request->has_text = true;
        } else if (strcmp(key, "key") == 0) {
            snprintf(request->key, sizeof(request->key), "%s", buffer);
            request->has_key = true;
        }
        return p;
    }
    if (*p == 't' && strncmp(p, "true", 4) == 0) {
        if (strcmp(key, "value") == 0) {
            request->value = 1;
            request->has_value = true;
        }
        return p + 4;
    }
    if (*p == 'f' && strncmp(p, "false", 5) == 0) {
        if (strcmp(key, "value") == 0) {
            request->value = 0;
            request->has_value = true;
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
        char key[32];

        p = parse_string(p, key, sizeof(key));
        if (p == NULL) {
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
