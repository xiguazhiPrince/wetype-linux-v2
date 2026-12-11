#include "client/client.h"

#include "common/log.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

struct wclient {
    int fd;
    int timeout_ms;
    char buffer[WCLIENT_LINE_CAP];
    size_t used;
};

static void set_error(char *error, size_t cap, const char *text)
{
    if (error != NULL && cap > 0) {
        snprintf(error, cap, "%s", text);
    }
}

static int send_all(wclient *client, const char *data, size_t length)
{
    size_t offset = 0;

    while (offset < length) {
        ssize_t written = send(client->fd, data + offset, length - offset,
                               MSG_NOSIGNAL);

        if (written < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        offset += (size_t)written;
    }
    return 0;
}

static int send_request(wclient *client, const char *fmt, ...)
{
    char line[512];
    va_list args;
    int length;

    va_start(args, fmt);
    length = vsnprintf(line, sizeof(line), fmt, args);
    va_end(args);
    if (length < 0 || (size_t)length >= sizeof(line)) {
        return -1;
    }
    line[length++] = '\n';
    return send_all(client, line, (size_t)length);
}

/* 读一行响应；返回指向内部缓冲区的 NUL 结尾字符串，失败返回 NULL。 */
static char *read_line(wclient *client, char *error, size_t error_cap)
{
    for (;;) {
        char *newline = memchr(client->buffer, '\n', client->used);
        size_t line_len;

        if (newline != NULL) {
            line_len = (size_t)(newline - client->buffer);
            client->buffer[line_len] = '\0';
            memmove(client->buffer, newline + 1,
                    client->used - line_len - 1);
            client->used -= line_len + 1;
            return client->buffer;
        }
        if (client->used + 1 >= sizeof(client->buffer)) {
            set_error(error, error_cap, "response too long");
            return NULL;
        }
        {
            ssize_t bytes = recv(client->fd, client->buffer + client->used,
                                 sizeof(client->buffer) - client->used - 1,
                                 0);

            if (bytes < 0) {
                if (errno == EINTR) {
                    continue;
                }
                set_error(error, error_cap, "read failed");
                return NULL;
            }
            if (bytes == 0) {
                set_error(error, error_cap, "host closed connection");
                return NULL;
            }
            client->used += (size_t)bytes;
        }
    }
}

static const char *json_value(const char *json, const char *key)
{
    char pattern[64];
    const char *p;

    snprintf(pattern, sizeof(pattern), "\"%s\"", key);
    p = strstr(json, pattern);
    if (p == NULL) {
        return NULL;
    }
    p += strlen(pattern);
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    if (*p != ':') {
        return NULL;
    }
    p++;
    while (*p == ' ' || *p == '\t') {
        p++;
    }
    return p;
}

static int json_bool(const char *json, const char *key, int *out)
{
    const char *p = json_value(json, key);

    if (p == NULL) {
        return -1;
    }
    if (strncmp(p, "true", 4) == 0) {
        *out = 1;
        return 0;
    }
    if (strncmp(p, "false", 5) == 0) {
        *out = 0;
        return 0;
    }
    return -1;
}

static int json_number(const char *json, const char *key, long long *out)
{
    const char *p = json_value(json, key);
    char *end = NULL;
    long long value;

    if (p == NULL) {
        return -1;
    }
    value = strtoll(p, &end, 10);
    if (end == p) {
        return -1;
    }
    *out = value;
    return 0;
}

static int json_string(const char *json, const char *key, char *out,
                       size_t cap)
{
    const char *p = json_value(json, key);
    size_t used = 0;

    if (p == NULL || *p != '"') {
        return -1;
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
                        return -1;
                    }
                    code = code * 16 + digit;
                }
                p += 4;
                value = code < 0x80 ? (char)code : '?';
                break;
            }
            default:
                return -1;
            }
        }
        if (out != NULL && used + 1 < cap) {
            out[used] = value;
        }
        used++;
        p++;
    }
    if (*p != '"') {
        return -1;
    }
    if (out != NULL && cap > 0) {
        out[used < cap ? used : cap - 1] = '\0';
    }
    return 0;
}

/* 解析 key 响应里的 candidates 数组（只取 text 字段）。 */
static int parse_candidates(const char *json,
                            char candidates[][WCLIENT_TEXT_CAP],
                            size_t max, size_t *count)
{
    const char *p = json_value(json, "candidates");
    const char *array_end;
    size_t used = 0;

    *count = 0;
    if (p == NULL) {
        return 0;
    }
    if (*p != '[') {
        return -1;
    }
    array_end = strchr(p, ']');
    p++;
    while (array_end != NULL && p < array_end && used < max) {
        const char *key = strstr(p, "\"text\"");
        const char *value;

        if (key == NULL || key > array_end) {
            break;
        }
        value = key + 6;
        while (*value == ' ' || *value == '\t' || *value == ':') {
            value++;
        }
        if (*value != '"') {
            break;
        }
        if (json_string(key - 1, "text", candidates[used],
                        WCLIENT_TEXT_CAP) != 0) {
            break;
        }
        used++;
        p = value + 1;
        {
            const char *close = strchr(p, '"');

            if (close == NULL || close > array_end) {
                break;
            }
            p = close + 1;
        }
        {
            const char *comma = strchr(p, ',');

            if (comma == NULL || comma > array_end) {
                break;
            }
            p = comma + 1;
        }
    }
    *count = used;
    return 0;
}

static int response_ok(const char *json, char *error, size_t error_cap)
{
    int ok = 0;

    if (json_bool(json, "ok", &ok) != 0) {
        set_error(error, error_cap, "bad response");
        return -1;
    }
    if (!ok) {
        if (json_string(json, "error", error, error_cap) != 0) {
            set_error(error, error_cap, "host error");
        }
        return -1;
    }
    return 0;
}

wclient *wclient_new(void)
{
    wclient *client = calloc(1, sizeof(*client));

    if (client != NULL) {
        client->fd = -1;
        client->timeout_ms = 20000;
    }
    return client;
}

void wclient_free(wclient *client)
{
    if (client == NULL) {
        return;
    }
    wclient_disconnect(client);
    free(client);
}

int wclient_connect(wclient *client, const char *socket_path, char *error,
                    size_t error_cap)
{
    struct sockaddr_un address;
    struct timeval timeout;

    if (client == NULL || socket_path == NULL) {
        set_error(error, error_cap, "invalid client");
        return -1;
    }
    wclient_disconnect(client);
    client->fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (client->fd < 0) {
        set_error(error, error_cap, "socket failed");
        return -1;
    }
    memset(&address, 0, sizeof(address));
    address.sun_family = AF_UNIX;
    snprintf(address.sun_path, sizeof(address.sun_path), "%s", socket_path);
    if (connect(client->fd, (struct sockaddr *)&address, sizeof(address))
        != 0) {
        set_error(error, error_cap, "connect failed");
        close(client->fd);
        client->fd = -1;
        return -1;
    }
    timeout.tv_sec = client->timeout_ms / 1000;
    timeout.tv_usec = (client->timeout_ms % 1000) * 1000;
    setsockopt(client->fd, SOL_SOCKET, SO_RCVTIMEO, &timeout,
               sizeof(timeout));
    setsockopt(client->fd, SOL_SOCKET, SO_SNDTIMEO, &timeout,
               sizeof(timeout));
    client->used = 0;
    return 0;
}

void wclient_set_timeout(wclient *client, int timeout_ms)
{
    if (client == NULL) {
        return;
    }
    client->timeout_ms = timeout_ms > 0 ? timeout_ms : 20000;
}

int wclient_request(wclient *client, const char *request, char *response,
                    size_t response_cap, char *error, size_t error_cap)
{
    char *line;
    size_t length;

    if (!wclient_connected(client)) {
        set_error(error, error_cap, "not connected");
        return -1;
    }
    if (request == NULL || response == NULL || response_cap == 0) {
        set_error(error, error_cap, "invalid arguments");
        return -1;
    }
    if (send_all(client, request, strlen(request)) != 0
        || send_all(client, "\n", 1) != 0) {
        set_error(error, error_cap, "write failed");
        return -1;
    }
    line = read_line(client, error, error_cap);
    if (line == NULL) {
        return -1;
    }
    length = strlen(line);
    if (length >= response_cap) {
        set_error(error, error_cap, "response too long");
        return -1;
    }
    memcpy(response, line, length + 1);
    return 0;
}

void wclient_disconnect(wclient *client)
{
    if (client == NULL) {
        return;
    }
    if (client->fd >= 0) {
        close(client->fd);
        client->fd = -1;
    }
    client->used = 0;
}

bool wclient_connected(const wclient *client)
{
    return client != NULL && client->fd >= 0;
}

int wclient_ping(wclient *client, char *engine, size_t engine_cap,
                 char *error, size_t error_cap)
{
    char *line;

    if (!wclient_connected(client)) {
        set_error(error, error_cap, "not connected");
        return -1;
    }
    if (send_request(client, "{\"op\":\"ping\"}") != 0) {
        set_error(error, error_cap, "write failed");
        return -1;
    }
    line = read_line(client, error, error_cap);
    if (line == NULL || response_ok(line, error, error_cap) != 0) {
        return -1;
    }
    if (engine != NULL && engine_cap > 0) {
        if (json_string(line, "engine", engine, engine_cap) != 0) {
            snprintf(engine, engine_cap, "unknown");
        }
    }
    return 0;
}

int wclient_open(wclient *client, uint64_t *session, char *error,
                 size_t error_cap)
{
    char *line;
    long long id = 0;

    if (!wclient_connected(client)) {
        set_error(error, error_cap, "not connected");
        return -1;
    }
    if (send_request(client, "{\"op\":\"open\"}") != 0) {
        set_error(error, error_cap, "write failed");
        return -1;
    }
    line = read_line(client, error, error_cap);
    if (line == NULL || response_ok(line, error, error_cap) != 0) {
        return -1;
    }
    if (json_number(line, "session", &id) != 0 || id <= 0) {
        set_error(error, error_cap, "bad session");
        return -1;
    }
    *session = (uint64_t)id;
    return 0;
}

int wclient_key(wclient *client, uint64_t session, char key, char *preedit,
                size_t preedit_cap, char candidates[][WCLIENT_TEXT_CAP],
                size_t max_candidates, size_t *count, char *error,
                size_t error_cap)
{
    char escaped = key;
    char *line;

    if (!wclient_connected(client)) {
        set_error(error, error_cap, "not connected");
        return -1;
    }
    if (key == '"' || key == '\\') {
        if (send_request(client,
                         "{\"op\":\"key\",\"session\":%llu,\"key\":\"\\%c\"}",
                         (unsigned long long)session, escaped) != 0) {
            set_error(error, error_cap, "write failed");
            return -1;
        }
    } else if (send_request(client,
                            "{\"op\":\"key\",\"session\":%llu,\"key\":\"%c\"}",
                            (unsigned long long)session, escaped) != 0) {
        set_error(error, error_cap, "write failed");
        return -1;
    }
    line = read_line(client, error, error_cap);
    if (line == NULL || response_ok(line, error, error_cap) != 0) {
        return -1;
    }
    if (preedit != NULL && preedit_cap > 0) {
        if (json_string(line, "preedit", preedit, preedit_cap) != 0) {
            preedit[0] = '\0';
        }
    }
    if (count != NULL) {
        if (parse_candidates(line, candidates, max_candidates, count) != 0) {
            set_error(error, error_cap, "bad candidates");
            return -1;
        }
    }
    return 0;
}

int wclient_select(wclient *client, uint64_t session, int index,
                   const char *text, char *committed, size_t committed_cap,
                   char *error, size_t error_cap)
{
    char *line;

    if (!wclient_connected(client)) {
        set_error(error, error_cap, "not connected");
        return -1;
    }
    if (text != NULL) {
        if (send_request(client,
                         "{\"op\":\"select\",\"session\":%llu,\"text\":\"%s\"}",
                         (unsigned long long)session, text) != 0) {
            set_error(error, error_cap, "write failed");
            return -1;
        }
    } else if (send_request(client,
                            "{\"op\":\"select\",\"session\":%llu,"
                            "\"index\":%d}",
                            (unsigned long long)session, index) != 0) {
        set_error(error, error_cap, "write failed");
        return -1;
    }
    line = read_line(client, error, error_cap);
    if (line == NULL || response_ok(line, error, error_cap) != 0) {
        return -1;
    }
    if (committed != NULL && committed_cap > 0) {
        if (json_string(line, "committed", committed, committed_cap) != 0) {
            committed[0] = '\0';
        }
    }
    return 0;
}

static int simple_session_op(wclient *client, uint64_t session,
                             const char *op, char *error, size_t error_cap)
{
    char *line;

    if (!wclient_connected(client)) {
        set_error(error, error_cap, "not connected");
        return -1;
    }
    if (send_request(client,
                     "{\"op\":\"%s\",\"session\":%llu}", op,
                     (unsigned long long)session) != 0) {
        set_error(error, error_cap, "write failed");
        return -1;
    }
    line = read_line(client, error, error_cap);
    if (line == NULL || response_ok(line, error, error_cap) != 0) {
        return -1;
    }
    return 0;
}

int wclient_reset(wclient *client, uint64_t session, char *error,
                  size_t error_cap)
{
    return simple_session_op(client, session, "reset", error, error_cap);
}

int wclient_close(wclient *client, uint64_t session, char *error,
                  size_t error_cap)
{
    return simple_session_op(client, session, "close", error, error_cap);
}

int wclient_health(const char *socket_path, bool json_output)
{
    wclient *client;
    char error[256] = "";
    char netns[128] = "";
    long long pid = 0;
    long long uptime_ms = 0;
    long long restarts = 0;
    long long inet_probe_errno = 0;
    int sandbox = 0;
    int ok = 0;
    char *line;

    client = wclient_new();
    if (client == NULL) {
        return -1;
    }
    if (wclient_connect(client, socket_path, error, sizeof(error)) != 0) {
        fprintf(stderr, "health failed: %s\n", error);
        wclient_free(client);
        return -1;
    }
    if (send_request(client, "{\"op\":\"health\"}") != 0) {
        fprintf(stderr, "health failed: write failed\n");
        wclient_free(client);
        return -1;
    }
    line = read_line(client, error, sizeof(error));
    if (line == NULL) {
        fprintf(stderr, "health failed: %s\n", error);
        wclient_free(client);
        return -1;
    }
    if (json_bool(line, "ok", &ok) != 0 || !ok) {
        if (json_string(line, "error", error, sizeof(error)) != 0) {
            snprintf(error, sizeof(error), "health not ok");
        }
        fprintf(stderr, "health failed: %s\n", error);
        if (json_output) {
            printf("%s\n", line);
        }
        wclient_free(client);
        return -1;
    }
    if (json_output) {
        printf("%s\n", line);
        wclient_free(client);
        return 0;
    }
    (void)json_number(line, "pid", &pid);
    (void)json_number(line, "uptime_ms", &uptime_ms);
    (void)json_number(line, "restarts", &restarts);
    (void)json_bool(line, "sandbox", &sandbox);
    (void)json_string(line, "netns", netns, sizeof(netns));
    (void)json_number(line, "inet_probe_errno", &inet_probe_errno);
    printf("health ok pid=%lld uptime_ms=%lld restarts=%lld"
           " sandbox=%s netns=%s inet_probe_errno=%lld\n",
           pid, uptime_ms, restarts, sandbox ? "true" : "false",
           netns[0] != '\0' ? netns : "unknown", inet_probe_errno);
    wclient_free(client);
    return 0;
}

static void wclient_escape(char *out, size_t cap, const char *input)
{
    size_t used = 0;
    const char *p = input != NULL ? input : "";

    while (*p != '\0' && used + 1 < cap) {
        unsigned char c = (unsigned char)*p;

        if (c == '"' || c == '\\') {
            if (used + 3 >= cap) {
                break;
            }
            out[used++] = '\\';
            out[used++] = (char)c;
        } else if (c < 0x20) {
            if (used + 7 >= cap) {
                break;
            }
            used += (size_t)snprintf(out + used, cap - used, "\\u%04x", c);
        } else {
            out[used++] = (char)c;
        }
        p++;
    }
    if (cap > 0) {
        out[used < cap ? used : cap - 1] = '\0';
    }
}

static void print_selftest_json(bool ok, const char *engine,
                                char candidates[][WCLIENT_TEXT_CAP],
                                size_t count, const char *committed,
                                const char *error)
{
    size_t i;

    printf("{\"ok\":%s", ok ? "true" : "false");
    if (engine != NULL) {
        char escaped[512];

        wclient_escape(escaped, sizeof(escaped), engine);
        printf(",\"engine\":\"%s\"", escaped);
    }
    if (committed != NULL && committed[0] != '\0') {
        char escaped[WCLIENT_TEXT_CAP * 2];

        wclient_escape(escaped, sizeof(escaped), committed);
        printf(",\"committed\":\"%s\"", escaped);
    }
    printf(",\"candidates\":[");
    for (i = 0; i < count; i++) {
        char escaped[WCLIENT_TEXT_CAP * 2];

        wclient_escape(escaped, sizeof(escaped), candidates[i]);
        printf("%s\"%s\"", i == 0 ? "" : ",", escaped);
    }
    printf("]");
    if (error != NULL) {
        char escaped[512];

        wclient_escape(escaped, sizeof(escaped), error);
        printf(",\"error\":\"%s\"", escaped);
    }
    printf("}\n");
    fflush(stdout);
}

int wclient_selftest(const char *socket_path, bool json_output)
{
    wclient *client;
    char error[256] = "";
    char engine[128] = "";
    uint64_t session = 0;
    char candidates[WCLIENT_MAX_CANDIDATES][WCLIENT_TEXT_CAP];
    size_t candidate_count = 0;
    char preedit[WCLIENT_TEXT_CAP] = "";
    char committed[WCLIENT_TEXT_CAP] = "";
    const char *text = "nihao";
    size_t i;
    int chosen = -1;

    client = wclient_new();
    if (client == NULL) {
        if (json_output) {
            print_selftest_json(false, NULL, candidates, 0, NULL,
                                "alloc failed");
        }
        return 9;
    }
    if (wclient_connect(client, socket_path, error, sizeof(error)) != 0) {
        goto fail;
    }
    if (wclient_ping(client, engine, sizeof(engine), error,
                     sizeof(error)) != 0) {
        goto fail;
    }
    if (wclient_open(client, &session, error, sizeof(error)) != 0) {
        goto fail;
    }
    for (i = 0; i < strlen(text); i++) {
        if (wclient_key(client, session, text[i], preedit,
                        sizeof(preedit), candidates,
                        WCLIENT_MAX_CANDIDATES, &candidate_count, error,
                        sizeof(error)) != 0) {
            goto fail;
        }
    }
    for (i = 0; i < candidate_count; i++) {
        if (strcmp(candidates[i], "你好") == 0) {
            chosen = (int)i + 1;
            break;
        }
    }
    if (chosen < 0) {
        snprintf(error, sizeof(error), "candidate 你好 not found");
        goto fail;
    }
    if (wclient_select(client, session, chosen, NULL, committed,
                       sizeof(committed), error, sizeof(error)) != 0) {
        goto fail;
    }
    if (strcmp(committed, "你好") != 0) {
        snprintf(error, sizeof(error), "committed mismatch: %s", committed);
        goto fail;
    }
    if (wclient_reset(client, session, error, sizeof(error)) != 0) {
        goto fail;
    }
    if (wclient_close(client, session, error, sizeof(error)) != 0) {
        goto fail;
    }
    if (json_output) {
        print_selftest_json(true, engine, candidates, candidate_count,
                            committed, NULL);
    } else {
        printf("selftest ok: engine=%s candidates=%zu committed=%s\n",
               engine, candidate_count, committed);
    }
    wclient_free(client);
    return 0;

fail:
    if (json_output) {
        print_selftest_json(false, engine[0] ? engine : NULL, candidates,
                            candidate_count, NULL, error);
    } else {
        fprintf(stderr, "selftest failed: %s\n", error);
    }
    wclient_free(client);
    return 9;
}
