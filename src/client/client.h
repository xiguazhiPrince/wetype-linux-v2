#ifndef WETYPE_CLIENT_H
#define WETYPE_CLIENT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define WCLIENT_MAX_CANDIDATES 32
#define WCLIENT_TEXT_CAP 256
#define WCLIENT_LINE_CAP 65536

typedef struct wclient wclient;

/* 建立一个到 host 的 Unix socket 连接；成功返回 0。 */
wclient *wclient_new(void);
void wclient_free(wclient *client);
int wclient_connect(wclient *client, const char *socket_path, char *error,
                    size_t error_cap);
void wclient_disconnect(wclient *client);
bool wclient_connected(const wclient *client);

/*
 * 覆盖连接后的收发超时（毫秒）。传入 <=0 时恢复默认的 20 秒。
 * 配置下发这类「失败只告警」的路径用较短超时，避免卡住调用方。
 */
void wclient_set_timeout(wclient *client, int timeout_ms);

/*
 * 发送一行原始 ndjson 请求（不含换行符），读取一行响应。
 * 成功时 response 是不含换行的 NUL 结尾 JSON；容量不足返回 -1。
 */
int wclient_request(wclient *client, const char *request, char *response,
                    size_t response_cap, char *error, size_t error_cap);

int wclient_ping(wclient *client, char *engine, size_t engine_cap,
                 char *error, size_t error_cap);
int wclient_open(wclient *client, uint64_t *session, char *error,
                 size_t error_cap);
int wclient_key(wclient *client, uint64_t session, char key, char *preedit,
                size_t preedit_cap, char candidates[][WCLIENT_TEXT_CAP],
                size_t max_candidates, size_t *count, char *error,
                size_t error_cap);
int wclient_select(wclient *client, uint64_t session, int index,
                   const char *text, char *committed, size_t committed_cap,
                   char *error, size_t error_cap);
int wclient_reset(wclient *client, uint64_t session, char *error,
                  size_t error_cap);
int wclient_close(wclient *client, uint64_t session, char *error,
                  size_t error_cap);

/*
 * 查询宿主 health：连接、发 {"op":"health"}、读一行响应。
 * json_output=true 时原样打印该行 JSON；否则打印可读的 key=value。
 * 返回 0 表示 ok:true，失败返回 -1。
 */
int wclient_health(const char *socket_path, bool json_output);

/*
 * 自检流程：ping → open → 逐键 nihao → 断言候选含「你好」→ select →
 * 断言 committed → reset → close。成功返回 0，失败返回 9。
 */
int wclient_selftest(const char *socket_path, bool json_output);

#ifdef __cplusplus
}
#endif

#endif
