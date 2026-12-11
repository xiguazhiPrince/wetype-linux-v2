#include "host/host.h"
#include "host/protocol.h"

#include "common/log.h"
#include "common/timing.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/prctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define WHOST_MAX_CLIENTS 16
/*
 * 单行请求上限。clip_add 的文本最长 65536 字节，JSON 转义最坏情况下
 * 每个字节变成 6 字节，这里留足余量。
 */
#define WHOST_CLIENT_BUFFER (512u * 1024u)
#define WHOST_CLIENT_SESSIONS 8

typedef struct {
    int fd;
    char buffer[WHOST_CLIENT_BUFFER];
    size_t length;
    uint64_t sessions[WHOST_CLIENT_SESSIONS];
    size_t session_count;
} whost_client;

static volatile sig_atomic_t g_stop;

/* ------------------------------------------------------------------ */
/* S13：空闲时归还词典/模型的文件页                                    */
/*                                                                     */
/* 引擎把 imeData.bundle 下的词典与 NNLM 模型按段 mmap 成只读共享映射  */
/*（/proc/self/maps 里是 r--s）。这些页是干净的、可回收的：空闲时对   */
/* 映射做 MADV_DONTNEED 会把它们从 RSS 里拿掉，下一次访问再从 page     */
/* cache 缺页读回，数据不会丢（MAP_SHARED 只读，也不存在丢写问题）。    */
/* 常驻 RSS 因此从 ~156 MB 降到 ~71 MB；打字过程中（有活动）不做。     */
/* ------------------------------------------------------------------ */
#define WHOST_IDLE_TRIM_DEFAULT_MS 300

static int64_t g_last_activity_us;
static bool g_models_resident;

static int whost_idle_trim_ms(void)
{
    static int cached = -1;

    if (cached < 0) {
        const char *value = getenv("WETYPE_IDLE_TRIM_MS");

        cached = WHOST_IDLE_TRIM_DEFAULT_MS;
        if (value != NULL) {
            long parsed = strtol(value, NULL, 10);

            cached = parsed > 0 ? (int)parsed : 0;
        }
    }
    return cached;
}

static long long whost_rss_kb(void)
{
    FILE *fp = fopen("/proc/self/status", "r");
    char line[256];
    long long value = -1;

    if (fp == NULL) {
        return -1;
    }
    while (fgets(line, sizeof(line), fp) != NULL) {
        if (strncmp(line, "VmRSS:", 6) == 0) {
            value = strtoll(line + 6, NULL, 10);
            break;
        }
    }
    fclose(fp);
    return value;
}

/*
 * 只回收 imeData.bundle 下 .bin 的只读共享映射；可写映射（用户词库的
 * tmp_mmap）一律不碰，避免丢掉未落盘的修改。
 */
static size_t whost_trim_dict_pages(void)
{
    FILE *fp;
    char *line = NULL;
    size_t capacity = 0;
    size_t trimmed = 0;
    long long before;
    long long after;

    fp = fopen("/proc/self/maps", "r");
    if (fp == NULL) {
        return 0;
    }
    before = whost_rss_kb();
    while (getline(&line, &capacity, fp) >= 0) {
        unsigned long long start = 0;
        unsigned long long end = 0;
        char perms[8] = {0};
        char *path = strchr(line, '/');
        size_t length;

        if (sscanf(line, "%llx-%llx %7s", &start, &end, perms) != 3) {
            continue;
        }
        if (path == NULL || strncmp(perms, "r--", 3) != 0
            || (perms[3] != 's' && perms[3] != 'p')) {
            continue;
        }
        path[strcspn(path, "\n")] = '\0';
        length = strlen(path);
        if (strstr(path, "/imeData.bundle/") == NULL || length < 4
            || strcmp(path + length - 4, ".bin") != 0) {
            continue;
        }
        if (end > start
            && madvise((void *)(uintptr_t)start, (size_t)(end - start),
                       MADV_DONTNEED) == 0) {
            trimmed++;
        }
    }
    free(line);
    fclose(fp);
    after = whost_rss_kb();
    if (wtiming_enabled() && trimmed > 0) {
        fprintf(stderr, "TIMING scope=worker step=idle_trim regions=%zu"
                        " rss_before_kb=%lld rss_after_kb=%lld\n",
                trimmed, before, after);
        fflush(stderr);
    }
    wlog_verbose("phase=worker step=idle_trim regions=%zu rss_kb=%lld",
                 trimmed, after);
    return trimmed;
}

/*
 * 满足“所有会话已关闭”或“空闲超过阈值”时回收词典/模型页。
 * poll 超时（没有任何请求）也要走到这里，否则空闲时永远不回收。
 */
static void whost_maybe_trim(const whost_engine *engine)
{
    int trim_ms;
    int64_t idle_us;

    if (!g_models_resident) {
        return;
    }
    trim_ms = whost_idle_trim_ms();
    idle_us = wtiming_now_us() - g_last_activity_us;
    if (!(trim_ms > 0 && idle_us >= (int64_t)trim_ms * 1000)
        && whost_engine_session_count(engine) != 0) {
        return;
    }
    if (whost_trim_dict_pages() == 0) {
        wlog_warn("phase=worker step=idle_trim"
                  " detail=\"没有找到 imeData.bundle 只读映射\"");
    }
    g_models_resident = false;
}

/*
 * S13 请求耗时采样（WETYPE_TIMING=1 时才记录）。每类请求分别累计
 * “解析 / 引擎调用 / 序列化”三段，进程退出时打印分位数，用来判断
 * 优化该落在哪一段，而不是靠猜。
 */
#define WHOST_TIMING_SAMPLES 4096

typedef struct {
    size_t count;
    int64_t engine_us[WHOST_TIMING_SAMPLES];
    int64_t serialize_us[WHOST_TIMING_SAMPLES];
} whost_timing_samples;

static whost_timing_samples g_timing_key;
static whost_timing_samples g_timing_select;

static void timing_record(whost_timing_samples *samples, int64_t engine_us,
                          int64_t serialize_us)
{
    if (!wtiming_enabled() || samples->count >= WHOST_TIMING_SAMPLES) {
        return;
    }
    samples->engine_us[samples->count] = engine_us;
    samples->serialize_us[samples->count] = serialize_us;
    samples->count++;
}

static int compare_i64(const void *left, const void *right)
{
    int64_t a = *(const int64_t *)left;
    int64_t b = *(const int64_t *)right;

    return (a > b) - (a < b);
}

static void timing_report_op(const char *op, whost_timing_samples *samples)
{
    static int64_t sorted[WHOST_TIMING_SAMPLES];
    size_t i;
    int64_t engine_total = 0;
    int64_t serialize_total = 0;
    size_t p50;
    size_t p99;

    if (!wtiming_enabled() || samples->count == 0) {
        return;
    }
    for (i = 0; i < samples->count; i++) {
        engine_total += samples->engine_us[i];
        serialize_total += samples->serialize_us[i];
    }
    p50 = samples->count / 2;
    p99 = samples->count > 1 ? (size_t)((double)samples->count * 0.99) - 1
                             : 0;
    memcpy(sorted, samples->engine_us, samples->count * sizeof(sorted[0]));
    qsort(sorted, samples->count, sizeof(sorted[0]), compare_i64);
    fprintf(stderr, "TIMING scope=worker step=op_%s phase=engine n=%zu"
                    " avg_us=%lld p50_us=%lld p99_us=%lld max_us=%lld\n",
            op, samples->count,
            (long long)(engine_total / (int64_t)samples->count),
            (long long)sorted[p50], (long long)sorted[p99],
            (long long)sorted[samples->count - 1]);
    memcpy(sorted, samples->serialize_us, samples->count * sizeof(sorted[0]));
    qsort(sorted, samples->count, sizeof(sorted[0]), compare_i64);
    fprintf(stderr, "TIMING scope=worker step=op_%s phase=serialize n=%zu"
                    " avg_us=%lld p50_us=%lld p99_us=%lld max_us=%lld\n",
            op, samples->count,
            (long long)(serialize_total / (int64_t)samples->count),
            (long long)sorted[p50], (long long)sorted[p99],
            (long long)sorted[samples->count - 1]);
    fflush(stderr);
}

static void timing_report(void)
{
    timing_report_op("key", &g_timing_key);
    timing_report_op("select", &g_timing_select);
}

static void host_signal_handler(int sig)
{
    (void)sig;
    g_stop = 1;
}

/*
 * health 的每一个数字都来自本进程的真实观测：
 *   pid                 —— 监督进程从宿主 /proc 找到并通过 fd 5 告知的
 *                          宿主命名空间 pid（找不到时回退 getpid()）
 *   uptime_ms           —— CLOCK_MONOTONIC 的进程启动时刻差
 *   restarts            —— 启动参数里监督进程维护的重启计数
 *   netns               —— readlink("/proc/self/ns/net")
 *   sandbox             —— 与监督进程 netns 不同（即真的换了网络命名空间）
 *   inet_probe_errno    —— 首次 health 时真实调用一次
 *                          socket(AF_INET, SOCK_STREAM, 0) 的 errno
 */
typedef struct {
    bool valid;
    pid_t pid;
    long long start_ms;
    long restarts;
    bool sandbox;
    char netns[128];
    bool probed;
    int inet_probe_errno;
} whost_health_state;

static whost_health_state g_health;

static long long host_monotonic_ms(void)
{
    struct timespec ts;

    if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
        return 0;
    }
    return (long long)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static pid_t host_read_pid_fd(int fd)
{
    struct pollfd poll_fd;
    char buffer[64];
    ssize_t bytes;
    char *end = NULL;
    long value;

    if (fd < 0) {
        return getpid();
    }
    poll_fd.fd = fd;
    poll_fd.events = POLLIN;
    poll_fd.revents = 0;
    if (poll(&poll_fd, 1, 2000) <= 0) {
        return getpid();
    }
    bytes = read(fd, buffer, sizeof(buffer) - 1);
    if (bytes <= 0) {
        return getpid();
    }
    buffer[bytes] = '\0';
    value = strtol(buffer, &end, 10);
    if (end == buffer || value <= 0 || value > 0x7fffffffL) {
        return getpid();
    }
    return (pid_t)value;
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

static void write_error(FILE *out, const char *op, const char *error)
{
    fputs("{\"ok\":false,\"op\":", out);
    whost_json_write_string(out, op != NULL ? op : "?");
    fputs(",\"error\":", out);
    whost_json_write_string(out, error);
    fputs("}\n", out);
}

static void write_ok(FILE *out, const char *op)
{
    fputs("{\"ok\":true,\"op\":", out);
    whost_json_write_string(out, op);
    fputs("}\n", out);
}

static void write_phrases(FILE *out, const whost_engine *engine)
{
    size_t i;

    fputs("{\"ok\":true,\"op\":\"phrase_list\",\"phrases\":[", out);
    for (i = 0; i < engine->store.phrase_count; i++) {
        const wstore_phrase *entry = &engine->store.phrases[i];

        if (i > 0) {
            fputc(',', out);
        }
        fputs("{\"trigger\":", out);
        whost_json_write_string(out, entry->trigger);
        fputs(",\"text\":", out);
        whost_json_write_string(out, entry->text);
        fprintf(out, ",\"updated\":%lld}", entry->updated);
    }
    fputs("]}\n", out);
}

static void write_clips(FILE *out, const whost_engine *engine, size_t count)
{
    size_t i;

    fputs("{\"ok\":true,\"op\":\"clip_list\",\"items\":[", out);
    for (i = 0; i < count; i++) {
        const wstore_clip *entry = &engine->store.clips[i];

        if (i > 0) {
            fputc(',', out);
        }
        fprintf(out, "{\"index\":%zu,\"text\":", i + 1);
        whost_json_write_string(out, entry->text);
        fprintf(out, ",\"updated\":%lld}", entry->updated);
    }
    fputs("]}\n", out);
}

/*
 * 处理一行请求，把完整响应写进 open_memstream 分配的内存。
 * 返回的 *out_data 由调用方 free；分配失败时 *out_data 为 NULL。
 */
static void dispatch(whost_engine *engine, whost_client *client,
                     const char *line, char **out_data, size_t *out_length)
{
    whost_request request;
    FILE *out;

    g_last_activity_us = wtiming_now_us();
    *out_data = NULL;
    *out_length = 0;
    out = open_memstream(out_data, out_length);
    if (out == NULL) {
        return;
    }
    if (whost_parse_request(line, &request) != 0) {
        write_error(out, "?", "bad json");
        fclose(out);
        return;
    }
    if (request.too_large) {
        write_error(out, request.op, "field too long");
        fclose(out);
        return;
    }
    if (strcmp(request.op, "ping") == 0) {
        fputs("{\"ok\":true,\"op\":\"ping\",\"engine\":", out);
        whost_json_write_string(out, whost_engine_version(engine));
        fprintf(out, ",\"sessions\":%zu}\n",
                whost_engine_session_count(engine));
        fclose(out);
        return;
    }
    if (strcmp(request.op, "open") == 0) {
        uint64_t session = whost_session_open(engine);

        if (session == 0) {
            write_error(out, "open", "open failed");
        } else {
            client_add_session(client, session);
            fprintf(out, "{\"ok\":true,\"op\":\"open\",\"session\":%llu}\n",
                    (unsigned long long)session);
        }
        fclose(out);
        return;
    }
    if (strcmp(request.op, "key") == 0) {
        whost_session *session;
        size_t i;
        int64_t call_start;
        int64_t call_end;

        if (!request.has_session
            || (session = whost_session_by_id(engine,
                                              request.session)) == NULL) {
            write_error(out, "key", "bad session");
            fclose(out);
            return;
        }
        if (!request.has_key || request.key[1] != '\0'
            || (unsigned char)request.key[0] < 0x20
            || (unsigned char)request.key[0] > 0x7e) {
            write_error(out, "key", "bad key");
            fclose(out);
            return;
        }
        call_start = wtiming_now_us();
        if (whost_key(engine, request.session, request.key[0]) != WERR_OK) {
            write_error(out, "key", "key failed");
            fclose(out);
            return;
        }
        call_end = wtiming_now_us();
        fprintf(out, "{\"ok\":true,\"op\":\"key\",\"session\":%llu,"
                     "\"preedit\":",
                (unsigned long long)request.session);
        whost_json_write_string(out, session->preedit);
        fputs(",\"candidates\":[", out);
        for (i = 0; i < session->candidate_count; i++) {
            if (i > 0) {
                fputc(',', out);
            }
            fprintf(out, "{\"index\":%zu,\"text\":", i + 1);
            whost_json_write_string(out, session->candidates[i].text);
            if (session->candidates[i].from_phrase) {
                fputs(",\"source\":\"phrase\"", out);
            }
            fputc('}', out);
        }
        fputs("]}\n", out);
        timing_record(&g_timing_key, call_end - call_start,
                      wtiming_now_us() - call_end);
        g_models_resident = true;
        fclose(out);
        return;
    }
    if (strcmp(request.op, "select") == 0) {
        whost_session *session;
        int rc;
        int64_t call_start;
        int64_t call_end;

        if (!request.has_session
            || (session = whost_session_by_id(engine,
                                              request.session)) == NULL) {
            write_error(out, "select", "bad session");
            fclose(out);
            return;
        }
        if (!request.has_index && !request.has_text) {
            write_error(out, "select", "bad index");
            fclose(out);
            return;
        }
        call_start = wtiming_now_us();
        rc = whost_select(engine, request.session,
                          (int)(request.has_index ? request.index : 0),
                          request.has_text ? request.text : NULL);
        if (rc != WERR_OK) {
            write_error(out, "select", "select failed");
            fclose(out);
            return;
        }
        call_end = wtiming_now_us();
        fprintf(out, "{\"ok\":true,\"op\":\"select\",\"session\":%llu,"
                     "\"committed\":",
                (unsigned long long)request.session);
        whost_json_write_string(out, session->committed_text);
        fputs("}\n", out);
        timing_record(&g_timing_select, call_end - call_start,
                      wtiming_now_us() - call_end);
        g_models_resident = true;
        fclose(out);
        return;
    }
    if (strcmp(request.op, "reset") == 0) {
        if (!request.has_session
            || whost_reset(engine, request.session) != WERR_OK) {
            write_error(out, "reset", "bad session");
        } else {
            fprintf(out, "{\"ok\":true,\"op\":\"reset\",\"session\":%llu}\n",
                    (unsigned long long)request.session);
        }
        fclose(out);
        return;
    }
    if (strcmp(request.op, "set_option") == 0) {
        if (!request.has_session || !request.has_key_int
            || !request.has_value
            || whost_set_option(engine, request.session,
                                (int)request.key_int,
                                request.value != 0) != WERR_OK) {
            write_error(out, "set_option", "bad option");
        } else {
            fprintf(out, "{\"ok\":true,\"op\":\"set_option\","
                         "\"session\":%llu}\n",
                    (unsigned long long)request.session);
        }
        fclose(out);
        return;
    }
    if (strcmp(request.op, "close") == 0) {
        whost_session *session = whost_session_by_id(engine,
                                                     request.session);

        if (session == NULL) {
            write_error(out, "close", "bad session");
        } else {
            whost_session_close(engine, request.session);
            client_remove_session(client, request.session);
            fprintf(out, "{\"ok\":true,\"op\":\"close\",\"session\":%llu}\n",
                    (unsigned long long)request.session);
        }
        fclose(out);
        return;
    }
    if (strcmp(request.op, "shutdown") == 0) {
        write_ok(out, "shutdown");
        g_stop = 1;
        fclose(out);
        return;
    }
    if (strcmp(request.op, "phrase_add") == 0) {
        int rc;

        if (!request.has_trigger || !request.has_text) {
            write_error(out, "phrase_add", "missing trigger or text");
        } else {
            rc = wstore_phrase_add(&engine->store, request.trigger,
                                   request.text);
            if (rc == WERR_INPUT) {
                write_error(out, "phrase_add", "invalid trigger or text");
            } else if (rc != WERR_OK) {
                write_error(out, "phrase_add", "store write failed");
            } else {
                write_ok(out, "phrase_add");
            }
        }
        fclose(out);
        return;
    }
    if (strcmp(request.op, "phrase_list") == 0) {
        write_phrases(out, engine);
        fclose(out);
        return;
    }
    if (strcmp(request.op, "phrase_remove") == 0) {
        bool removed = false;
        int rc;

        if (!request.has_trigger) {
            write_error(out, "phrase_remove", "missing trigger");
        } else {
            rc = wstore_phrase_remove(&engine->store, request.trigger,
                                      &removed);
            if (rc == WERR_INPUT) {
                write_error(out, "phrase_remove", "invalid trigger");
            } else if (rc != WERR_OK) {
                write_error(out, "phrase_remove", "store write failed");
            } else {
                fprintf(out, "{\"ok\":true,\"op\":\"phrase_remove\","
                             "\"removed\":%s}\n",
                        removed ? "true" : "false");
            }
        }
        fclose(out);
        return;
    }
    if (strcmp(request.op, "clip_add") == 0) {
        int rc;

        if (!engine->config.clipboard) {
            write_error(out, "clip_add", "clipboard disabled");
        } else if (!request.has_text) {
            write_error(out, "clip_add", "missing text");
        } else {
            rc = wstore_clip_add(&engine->store, request.text);
            if (rc == WERR_INPUT) {
                write_error(out, "clip_add", "text too long");
            } else if (rc != WERR_OK) {
                write_error(out, "clip_add", "store write failed");
            } else {
                write_ok(out, "clip_add");
            }
        }
        fclose(out);
        return;
    }
    if (strcmp(request.op, "clip_list") == 0) {
        size_t count = engine->store.clip_count;

        if (request.has_limit) {
            if (request.limit < 1) {
                write_error(out, "clip_list", "bad limit");
                fclose(out);
                return;
            }
            if ((unsigned long)request.limit < count) {
                count = (size_t)request.limit;
            }
        }
        write_clips(out, engine, count);
        fclose(out);
        return;
    }
    if (strcmp(request.op, "clip_get") == 0) {
        if (!request.has_index || request.index < 1
            || (size_t)request.index > engine->store.clip_count) {
            write_error(out, "clip_get", "bad index");
        } else {
            const wstore_clip *entry =
                &engine->store.clips[(size_t)request.index - 1];

            fprintf(out, "{\"ok\":true,\"op\":\"clip_get\",\"index\":%ld,"
                         "\"text\":", request.index);
            whost_json_write_string(out, entry->text);
            fprintf(out, ",\"updated\":%lld}\n", entry->updated);
        }
        fclose(out);
        return;
    }
    if (strcmp(request.op, "clip_clear") == 0) {
        size_t cleared = 0;

        if (wstore_clip_clear(&engine->store, &cleared) != WERR_OK) {
            write_error(out, "clip_clear", "store write failed");
        } else {
            write_ok(out, "clip_clear");
        }
        fclose(out);
        return;
    }
    if (strcmp(request.op, "health") == 0) {
        long long uptime_ms;

        if (!g_health.valid) {
            write_error(out, "health", "health unavailable");
            fclose(out);
            return;
        }
        if (!g_health.probed) {
            int fd = socket(AF_INET, SOCK_STREAM, 0);

            g_health.inet_probe_errno = fd < 0 ? errno : 0;
            if (fd >= 0) {
                close(fd);
            }
            g_health.probed = true;
        }
        uptime_ms = host_monotonic_ms() - g_health.start_ms;
        if (uptime_ms < 0) {
            uptime_ms = 0;
        }
        fprintf(out, "{\"ok\":true,\"op\":\"health\",\"pid\":%ld,"
                     "\"uptime_ms\":%lld,\"restarts\":%ld,\"sandbox\":%s,"
                     "\"netns\":",
                (long)g_health.pid, uptime_ms, g_health.restarts,
                g_health.sandbox ? "true" : "false");
        whost_json_write_string(out, g_health.netns);
        fprintf(out, ",\"inet_probe_errno\":%d}\n",
                g_health.inet_probe_errno);
        fclose(out);
        return;
    }
    if (strcmp(request.op, "config_set") == 0) {
        size_t i;
        bool valid = true;

        for (i = 0; i < WSESSION_FUZZY_COUNT; i++) {
            if (request.has_fuzzy[i]) {
                engine->config.fuzzy[i] = request.fuzzy[i];
            }
        }
        if (request.has_page_size) {
            if (!whost_config_page_size_valid(request.page_size)) {
                valid = false;
            } else {
                engine->config.page_size = (int)request.page_size;
            }
        }
        if (request.has_phrases) {
            engine->config.phrases = request.phrases;
        }
        if (request.has_clipboard) {
            engine->config.clipboard = request.clipboard;
        }
        if (!valid) {
            write_error(out, "config_set", "bad page size");
        } else {
            write_ok(out, "config_set");
        }
        fclose(out);
        return;
    }
    if (strcmp(request.op, "config_get") == 0) {
        wsession_config session_config;
        char hex[WHOST_SESSION_HEX_CAP];
        size_t i;

        /*
         * session_bytes 必须来自「新建会话真正会用的那份 config」：这里
         * 调用的 whost_engine_session_config 与 whost_session_open 用的是
         * 同一个函数，不另算一份。
         */
        whost_engine_session_config(engine, &session_config);
        whost_session_config_bytes(&session_config, hex);
        fputs("{\"ok\":true,\"op\":\"config_get\",\"fuzzy\":{", out);
        for (i = 0; i < WHOST_FUZZY_OPTION_COUNT; i++) {
            const whost_fuzzy_option *option = &whost_fuzzy_options[i];

            fprintf(out, "%s\"%s\":%s", i > 0 ? "," : "", option->name,
                    engine->config.fuzzy[option->option] ? "true" : "false");
        }
        fprintf(out, "},\"page_size\":%d,\"phrases\":%s,\"clipboard\":%s,"
                     "\"session_bytes\":\"%s\"}\n",
                engine->config.page_size,
                engine->config.phrases ? "true" : "false",
                engine->config.clipboard ? "true" : "false", hex);
        fclose(out);
        return;
    }
    write_error(out, request.op, "unknown op");
    fclose(out);
}

static void client_handle_lines(whost_engine *engine, whost_client *client)
{
    for (;;) {
        char *newline = memchr(client->buffer, '\n', client->length);
        size_t line_len;
        char *response = NULL;
        size_t response_len = 0;

        if (newline == NULL) {
            return;
        }
        line_len = (size_t)(newline - client->buffer);
        client->buffer[line_len] = '\0';
        if (line_len > 0 && client->buffer[line_len - 1] == '\r') {
            client->buffer[line_len - 1] = '\0';
        }
        dispatch(engine, client, client->buffer, &response, &response_len);
        if (response == NULL) {
            return;
        }
        if (response_len > 0
            && write_all(client->fd, response, response_len) != 0) {
            free(response);
            return;
        }
        free(response);
        memmove(client->buffer, newline + 1,
                client->length - line_len - 1);
        client->length -= line_len + 1;
    }
}

int whost_worker_run(const char *app, const wmacho *macho,
                     const wsession_api *api,
                     const whost_worker_options *options)
{
    whost_engine *engine;
    struct pollfd fds[WHOST_MAX_CLIENTS + 1];
    whost_client *clients = NULL;
    int listen_fd;
    size_t client_count = 0;
    int rc = WERR_OK;
    struct sigaction action;
    ssize_t netns_bytes;
    int64_t t_all;
    int64_t t_step;

    if (options == NULL || options->listen_fd < 0) {
        return WERR_INPUT;
    }
    t_all = wtiming_now_us();
    t_step = t_all;
    listen_fd = options->listen_fd;
    (void)options->json;
    g_stop = 0;
    memset(&g_health, 0, sizeof(g_health));
    g_health.start_ms = host_monotonic_ms();
    g_health.restarts = options->restarts;
    netns_bytes = readlink("/proc/self/ns/net", g_health.netns,
                           sizeof(g_health.netns) - 1);
    if (netns_bytes > 0) {
        g_health.netns[netns_bytes] = '\0';
    } else {
        snprintf(g_health.netns, sizeof(g_health.netns), "unknown");
    }
    if (options->sandbox_launched && options->host_netns != NULL
        && options->host_netns[0] != '\0'
        && strcmp(g_health.netns, options->host_netns) != 0) {
        g_health.sandbox = true;
    }

    memset(&action, 0, sizeof(action));
    action.sa_handler = host_signal_handler;
    sigemptyset(&action.sa_mask);
    sigaction(SIGTERM, &action, NULL);
    sigaction(SIGINT, &action, NULL);
    signal(SIGPIPE, SIG_IGN);
    /*
     * 监督进程/Sandbox 壳若被杀，worker 不能变成孤儿继续占着监听 fd。
     * 直接模式父进程是监督进程；沙箱模式父进程是 PID 命名空间里的 bwrap。
     */
    prctl(PR_SET_PDEATHSIG, SIGTERM);

    /*
     * 引擎初始化会关闭它不认识的 fd（实测会关掉这条 pid 管道读端），
     * 所以必须在 engine init 之前读监督进程送来的宿主命名空间 pid。
     * 监督进程在子进程 exec 后立即开始扫描 /proc，正常情况下几十毫秒
     * 内写进来；读不到时回退到本进程 getpid()。
     */
    g_health.pid = host_read_pid_fd(options->pid_fd);
    if (options->pid_fd >= 0) {
        close(options->pid_fd);
    }
    wtiming_log("worker", "pid_fd", t_step);
    t_step = wtiming_now_us();
    engine = whost_engine_init(app, macho, api, options->verbose);
    if (engine == NULL) {
        return WERR_CALL;
    }
    wtiming_log("worker", "setup_total", t_all);
    /*
     * S13：不再固定盲等。以“引擎能完整走通一次按键请求”为就绪判据
     * （探针会话 create → process_input → 候选回调 → close），
     * 详见 engine.c:whost_engine_wait_ready。失败按启动失败处理，
     * 由监督进程重启，不会带着半初始化的引擎对外服务。
     */
    rc = whost_engine_wait_ready(engine, 2000);
    if (rc != WERR_OK) {
        wlog_error("phase=worker step=ready rc=%d", rc);
        whost_engine_free(engine);
        return rc;
    }
    g_health.valid = true;
    wtiming_log("worker", "ready_wait", t_step);
    t_step = wtiming_now_us();
    if (options->status_fd >= 0) {
        dprintf(options->status_fd, "ready %s\n",
                whost_engine_version(engine));
        close(options->status_fd);
    }
    wtiming_log("worker", "status_ready", t_step);
    t_step = wtiming_now_us();

    /*
     * 16 个连接 × 512 KiB 请求缓冲，放在堆上而不是主线程栈上。
     */
    clients = calloc(WHOST_MAX_CLIENTS, sizeof(*clients));
    if (clients == NULL) {
        wlog_error("phase=worker step=clients errno=%d", errno);
        close(listen_fd);
        whost_engine_free(engine);
        return WERR_INPUT;
    }
    {
        size_t i;

        for (i = 0; i < WHOST_MAX_CLIENTS; i++) {
            clients[i].fd = -1;
        }
    }
    wtiming_log("worker", "clients", t_step);
    t_step = wtiming_now_us();

    wlog_info("phase=worker ready listen_fd=%d pid=%ld restarts=%ld"
              " sandbox=%s netns=%s", listen_fd, (long)g_health.pid,
              g_health.restarts, g_health.sandbox ? "true" : "false",
              g_health.netns);
    wtiming_log("worker", "start_total", t_all);

    while (!g_stop) {
        nfds_t count = 0;
        int poll_rc;
        int poll_timeout = 200;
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
        /*
         * 空闲回收的截止时间要算进 poll 超时里，否则最后一条请求之后
         * 要等下一次 200 ms 轮询才会去 MADV_DONTNEED。
         */
        if (g_models_resident) {
            int trim_ms = whost_idle_trim_ms();

            if (trim_ms > 0) {
                int64_t idle_ms =
                    (wtiming_now_us() - g_last_activity_us) / 1000;
                long remaining = trim_ms - (long)idle_ms;

                if (remaining <= 0) {
                    poll_timeout = 0;
                } else if (remaining < poll_timeout) {
                    poll_timeout = (int)remaining;
                }
            }
        }
        poll_rc = poll(fds, count, poll_timeout);
        if (poll_rc < 0) {
            if (errno == EINTR) {
                continue;
            }
            wlog_error("phase=worker step=poll errno=%d", errno);
            break;
        }
        if (poll_rc == 0) {
            whost_maybe_trim(engine);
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
            if (client->length + 1 >= sizeof(client->buffer)) {
                static const char too_large[] =
                    "{\"ok\":false,\"op\":\"?\",\"error\":\"request too"
                    " large\"}\n";

                (void)write_all(client->fd, too_large,
                                sizeof(too_large) - 1);
                client_close_sessions(engine, client);
                close(client->fd);
                client->fd = -1;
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
        /*
         * 会话全部关闭（焦点切走）或空闲超过阈值时，把词典/模型页还给
         * 内核；数据仍在 page cache，下次按键缺页读回即可。
         */
        whost_maybe_trim(engine);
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
    free(clients);
    whost_engine_free(engine);
    timing_report();
    wlog_info("phase=worker stopped rc=%d", rc);
    return rc;
}
