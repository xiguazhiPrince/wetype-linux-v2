#include "host/host.h"
#include "host/protocol.h"

#include "common/log.h"

#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#define WHOST_MAX_CLIENTS 16
#define WHOST_CLIENT_BUFFER 65536
#define WHOST_CLIENT_SESSIONS 8
#define WHOST_RESPONSE_CAP 16384

typedef struct {
    int fd;
    char buffer[WHOST_CLIENT_BUFFER];
    size_t length;
    uint64_t sessions[WHOST_CLIENT_SESSIONS];
    size_t session_count;
} whost_client;

static volatile sig_atomic_t g_stop;

static void host_signal_handler(int sig)
{
    (void)sig;
    g_stop = 1;
}

static int ensure_directory(const char *path)
{
    char buffer[4096];
    char *slash;
    size_t length;

    if (path == NULL || path[0] == '\0') {
        return -1;
    }
    snprintf(buffer, sizeof(buffer), "%s", path);
    length = strlen(buffer);
    if (length == 0) {
        return -1;
    }
    for (slash = buffer + 1; *slash != '\0'; slash++) {
        if (*slash == '/') {
            *slash = '\0';
            if (mkdir(buffer, 0775) != 0 && errno != EEXIST) {
                return -1;
            }
            *slash = '/';
        }
    }
    if (mkdir(buffer, 0775) != 0 && errno != EEXIST) {
        return -1;
    }
    return 0;
}

static void default_socket_path(char *out, size_t cap)
{
    const char *runtime = getenv("XDG_RUNTIME_DIR");
    const char *home = getenv("HOME");

    if (runtime != NULL && runtime[0] == '/') {
        snprintf(out, cap, "%s/wetype-linux/host.sock", runtime);
    } else if (home != NULL && home[0] == '/') {
        snprintf(out, cap, "%s/.local/share/wetype-linux/run/host.sock",
                 home);
    } else {
        snprintf(out, cap, "/tmp/wetype-linux-host.sock");
    }
}

static void client_add_session(whost_client *client, uint64_t session)
{
    if (client->session_count < WHOST_CLIENT_SESSIONS) {
        client->sessions[client->session_count++] = session;
    }
}

static void client_remove_session(whost_client *client, uint64_t session)
{
    size_t i;

    for (i = 0; i < client->session_count; i++) {
        if (client->sessions[i] == session) {
            client->sessions[i] =
                client->sessions[client->session_count - 1];
            client->session_count--;
            return;
        }
    }
}

static void client_close_sessions(whost_engine *engine, whost_client *client)
{
    size_t i;

    for (i = 0; i < client->session_count; i++) {
        whost_session_close(engine, client->sessions[i]);
    }
    client->session_count = 0;
}

static int write_all(int fd, const char *data, size_t length)
{
    size_t offset = 0;

    while (offset < length) {
        ssize_t written = write(fd, data + offset, length - offset);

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

static int append_text(char *buffer, size_t cap, size_t *used,
                       const char *text)
{
    int written = snprintf(buffer + *used, cap - *used, "%s", text);

    if (written < 0 || (size_t)written >= cap - *used) {
        return -1;
    }
    *used += (size_t)written;
    return 0;
}

static int append_candidates(char *buffer, size_t cap, size_t *used,
                             whost_session *session)
{
    size_t i;

    if (append_text(buffer, cap, used, "[") != 0) {
        return -1;
    }
    for (i = 0; i < session->candidate_count; i++) {
        char escaped[WHOST_TEXT_CAP * 2];

        whost_json_escape(session->candidates[i].text, escaped,
                          sizeof(escaped));
        if (i > 0 && append_text(buffer, cap, used, ",") != 0) {
            return -1;
        }
        if (snprintf(buffer + *used, cap - *used,
                     "{\"index\":%zu,\"text\":\"%s\"}", i + 1,
                     escaped) < 0) {
            return -1;
        }
        *used += strlen(buffer + *used);
    }
    return append_text(buffer, cap, used, "]");
}

static void dispatch(whost_engine *engine, whost_client *client,
                     const char *line, char *response, size_t cap,
                     size_t *response_len)
{
    whost_request request;
    size_t used = 0;
    char escaped[WHOST_TEXT_CAP * 2];

    *response_len = 0;
    if (whost_parse_request(line, &request) != 0) {
        snprintf(response, cap,
                 "{\"ok\":false,\"op\":\"?\",\"error\":\"bad json\"}\n");
        *response_len = strlen(response);
        return;
    }
    if (strcmp(request.op, "ping") == 0) {
        snprintf(response, cap,
                 "{\"ok\":true,\"op\":\"ping\",\"engine\":\"%s\","
                 "\"sessions\":%zu}\n",
                 whost_engine_version(engine),
                 whost_engine_session_count(engine));
        *response_len = strlen(response);
        return;
    }
    if (strcmp(request.op, "open") == 0) {
        uint64_t session = whost_session_open(engine);

        if (session == 0) {
            snprintf(response, cap,
                     "{\"ok\":false,\"op\":\"open\",\"error\":\"open"
                     " failed\"}\n");
        } else {
            client_add_session(client, session);
            snprintf(response, cap,
                     "{\"ok\":true,\"op\":\"open\",\"session\":%llu}\n",
                     (unsigned long long)session);
        }
        *response_len = strlen(response);
        return;
    }
    if (strcmp(request.op, "key") == 0) {
        whost_session *session;

        if (!request.has_session
            || (session = whost_session_by_id(engine,
                                              request.session)) == NULL) {
            snprintf(response, cap,
                     "{\"ok\":false,\"op\":\"key\",\"error\":\"bad"
                     " session\"}\n");
            *response_len = strlen(response);
            return;
        }
        if (!request.has_key || request.key[1] != '\0'
            || (unsigned char)request.key[0] < 0x20
            || (unsigned char)request.key[0] > 0x7e) {
            snprintf(response, cap,
                     "{\"ok\":false,\"op\":\"key\",\"error\":\"bad key\"}\n");
            *response_len = strlen(response);
            return;
        }
        if (whost_key(engine, request.session, request.key[0])
            != WERR_OK) {
            snprintf(response, cap,
                     "{\"ok\":false,\"op\":\"key\",\"error\":\"key"
                     " failed\"}\n");
            *response_len = strlen(response);
            return;
        }
        snprintf(response, cap,
                 "{\"ok\":true,\"op\":\"key\",\"session\":%llu,"
                 "\"preedit\":\"",
                 (unsigned long long)request.session);
        used = strlen(response);
        whost_json_escape(session->preedit, escaped, sizeof(escaped));
        if (append_text(response, cap, &used, escaped) != 0
            || append_text(response, cap, &used, "\",\"candidates\":")
                   != 0
            || append_candidates(response, cap, &used, session) != 0) {
            snprintf(response, cap,
                     "{\"ok\":false,\"op\":\"key\",\"error\":\"too"
                     " many candidates\"}\n");
            *response_len = strlen(response);
            return;
        }
        if (append_text(response, cap, &used, "}\n") != 0) {
            *response_len = 0;
            return;
        }
        *response_len = used;
        return;
    }
    if (strcmp(request.op, "select") == 0) {
        whost_session *session;
        int rc;

        if (!request.has_session
            || (session = whost_session_by_id(engine,
                                              request.session)) == NULL) {
            snprintf(response, cap,
                     "{\"ok\":false,\"op\":\"select\",\"error\":\"bad"
                     " session\"}\n");
            *response_len = strlen(response);
            return;
        }
        if (!request.has_index && !request.has_text) {
            snprintf(response, cap,
                     "{\"ok\":false,\"op\":\"select\",\"error\":\"bad"
                     " index\"}\n");
            *response_len = strlen(response);
            return;
        }
        rc = whost_select(engine, request.session,
                          (int)(request.has_index ? request.index : 0),
                          request.has_text ? request.text : NULL);
        if (rc != WERR_OK) {
            snprintf(response, cap,
                     "{\"ok\":false,\"op\":\"select\",\"error\":\"select"
                     " failed\"}\n");
            *response_len = strlen(response);
            return;
        }
        whost_json_escape(session->committed_text, escaped,
                          sizeof(escaped));
        snprintf(response, cap,
                 "{\"ok\":true,\"op\":\"select\",\"session\":%llu,"
                 "\"committed\":\"%s\"}\n",
                 (unsigned long long)request.session, escaped);
        *response_len = strlen(response);
        return;
    }
    if (strcmp(request.op, "reset") == 0) {
        if (whost_reset(engine, request.session) != WERR_OK) {
            snprintf(response, cap,
                     "{\"ok\":false,\"op\":\"reset\",\"error\":\"bad"
                     " session\"}\n");
        } else {
            snprintf(response, cap,
                     "{\"ok\":true,\"op\":\"reset\",\"session\":%llu}\n",
                     (unsigned long long)request.session);
        }
        *response_len = strlen(response);
        return;
    }
    if (strcmp(request.op, "set_option") == 0) {
        if (!request.has_session || !request.has_key_int
            || !request.has_value
            || whost_set_option(engine, request.session,
                                (int)request.key_int,
                                request.value != 0) != WERR_OK) {
            snprintf(response, cap,
                     "{\"ok\":false,\"op\":\"set_option\",\"error\":\"bad"
                     " option\"}\n");
        } else {
            snprintf(response, cap,
                     "{\"ok\":true,\"op\":\"set_option\","
                     "\"session\":%llu}\n",
                     (unsigned long long)request.session);
        }
        *response_len = strlen(response);
        return;
    }
    if (strcmp(request.op, "close") == 0) {
        whost_session *session = whost_session_by_id(engine,
                                                     request.session);

        if (session == NULL) {
            snprintf(response, cap,
                     "{\"ok\":false,\"op\":\"close\",\"error\":\"bad"
                     " session\"}\n");
        } else {
            whost_session_close(engine, request.session);
            client_remove_session(client, request.session);
            snprintf(response, cap,
                     "{\"ok\":true,\"op\":\"close\",\"session\":%llu}\n",
                     (unsigned long long)request.session);
        }
        *response_len = strlen(response);
        return;
    }
    if (strcmp(request.op, "shutdown") == 0) {
        snprintf(response, cap,
                 "{\"ok\":true,\"op\":\"shutdown\"}\n");
        *response_len = strlen(response);
        g_stop = 1;
        return;
    }
    snprintf(response, cap,
             "{\"ok\":false,\"op\":\"%s\",\"error\":\"unknown op\"}\n",
             request.op);
    *response_len = strlen(response);
}

static void client_handle_lines(whost_engine *engine, whost_client *client)
{
    char response[WHOST_RESPONSE_CAP];

    for (;;) {
        char *newline = memchr(client->buffer, '\n', client->length);
        size_t line_len;
        size_t response_len = 0;

        if (newline == NULL) {
            return;
        }
        line_len = (size_t)(newline - client->buffer);
        client->buffer[line_len] = '\0';
        if (line_len > 0 && client->buffer[line_len - 1] == '\r') {
            client->buffer[line_len - 1] = '\0';
        }
        dispatch(engine, client, client->buffer, response, sizeof(response),
                 &response_len);
        if (response_len > 0
            && write_all(client->fd, response, response_len) != 0) {
            return;
        }
        memmove(client->buffer, newline + 1,
                client->length - line_len - 1);
        client->length -= line_len + 1;
    }
}

int whost_run(const char *app, const wmacho *macho, const wsession_api *api,
              const char *socket_path, bool json, bool verbose,
              const char *engine_dir)
{
    whost_engine *engine;
    char path[4096];
    char dir[4096];
    char escaped_path[8192];
    struct sockaddr_un address;
    struct pollfd fds[WHOST_MAX_CLIENTS + 1];
    whost_client clients[WHOST_MAX_CLIENTS];
    int listen_fd = -1;
    size_t client_count = 0;
    int rc = WERR_OK;
    struct sigaction action;

    (void)engine_dir;
    (void)json;
    engine = whost_engine_init(app, macho, api, verbose);
    if (engine == NULL) {
        return WERR_CALL;
    }
    /*
     * 引擎的用户词库/模型是异步加载的；官方 App 会等 "User hot word
     * loaded"。宿主拿不到 loguru 的文本（appender 已被替换），这里做
     * 一个短的固定宽限，避免在加载完成前就开始接请求。
     */
    usleep(200 * 1000);

    if (socket_path != NULL && socket_path[0] != '\0') {
        snprintf(path, sizeof(path), "%s", socket_path);
    } else {
        default_socket_path(path, sizeof(path));
    }
    snprintf(dir, sizeof(dir), "%s", path);
    {
        char *slash = strrchr(dir, '/');

        if (slash != NULL) {
            *slash = '\0';
            if (ensure_directory(dir) != 0) {
                wlog_error("phase=host detail=\"无法创建 socket 目录 %s\"",
                           dir);
                whost_engine_free(engine);
                return WERR_INPUT;
            }
        }
    }
    unlink(path);
    listen_fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (listen_fd < 0) {
        wlog_error("phase=host step=socket errno=%d", errno);
        whost_engine_free(engine);
        return WERR_INPUT;
    }
    memset(&address, 0, sizeof(address));
    address.sun_family = AF_UNIX;
    snprintf(address.sun_path, sizeof(address.sun_path), "%s", path);
    if (bind(listen_fd, (struct sockaddr *)&address, sizeof(address)) != 0
        || listen(listen_fd, 8) != 0) {
        wlog_error("phase=host step=bind errno=%d path=%s", errno, path);
        close(listen_fd);
        unlink(path);
        whost_engine_free(engine);
        return WERR_INPUT;
    }

    memset(&action, 0, sizeof(action));
    action.sa_handler = host_signal_handler;
    sigemptyset(&action.sa_mask);
    sigaction(SIGTERM, &action, NULL);
    sigaction(SIGINT, &action, NULL);

    memset(clients, 0, sizeof(clients));
    {
        size_t i;

        for (i = 0; i < WHOST_MAX_CLIENTS; i++) {
            clients[i].fd = -1;
        }
    }

    whost_json_escape(path, escaped_path, sizeof(escaped_path));
    printf("{\"ready\":true,\"socket\":\"%s\",\"engine\":\"%s\"}\n",
           escaped_path, whost_engine_version(engine));
    fflush(stdout);
    wlog_info("phase=host ready socket=%s engine=%s", path,
              whost_engine_version(engine));

    while (!g_stop) {
        nfds_t count = 0;
        int poll_rc;
        size_t i;

        fds[count].fd = listen_fd;
        fds[count].events = POLLIN;
        fds[count].revents = 0;
        count++;
        for (i = 0; i < client_count; i++) {
            fds[count].fd = clients[i].fd;
            fds[count].events = POLLIN;
            fds[count].revents = 0;
            count++;
        }
        poll_rc = poll(fds, count, 200);
        if (poll_rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            wlog_error("phase=host step=poll errno=%d", errno);
            break;
        }
        if (poll_rc == 0) {
            continue;
        }
        if (fds[0].revents & POLLIN) {
            int fd = accept(listen_fd, NULL, NULL);

            if (fd >= 0 && client_count < WHOST_MAX_CLIENTS) {
                whost_client *client = &clients[client_count];

                memset(client, 0, sizeof(*client));
                client->fd = fd;
                client_count++;
            } else if (fd >= 0) {
                close(fd);
            }
        }
        for (i = 0; i < client_count; i++) {
            whost_client *client = &clients[i];
            ssize_t bytes;

            if (!(fds[i + 1].revents & (POLLIN | POLLHUP | POLLERR))) {
                continue;
            }
            bytes = read(client->fd, client->buffer + client->length,
                         sizeof(client->buffer) - client->length - 1);
            if (bytes <= 0) {
                client_close_sessions(engine, client);
                close(client->fd);
                client->fd = -1;
                continue;
            }
            client->length += (size_t)bytes;
            client->buffer[client->length] = '\0';
            client_handle_lines(engine, client);
        }
        /* 移除已断开的连接（保持剩余顺序）。 */
        {
            size_t write_index = 0;

            for (i = 0; i < client_count; i++) {
                if (clients[i].fd >= 0) {
                    if (write_index != i) {
                        clients[write_index] = clients[i];
                    }
                    write_index++;
                }
            }
            client_count = write_index;
        }
    }

    {
        size_t i;

        for (i = 0; i < client_count; i++) {
            if (clients[i].fd >= 0) {
                client_close_sessions(engine, &clients[i]);
                close(clients[i].fd);
            }
        }
    }
    close(listen_fd);
    unlink(path);
    whost_engine_free(engine);
    wlog_info("phase=host stopped rc=%d", rc);
    return rc;
}
