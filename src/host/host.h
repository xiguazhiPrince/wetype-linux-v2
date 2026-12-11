#ifndef WETYPE_HOST_H
#define WETYPE_HOST_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "engine/session.h"
#include "host/config.h"
#include "macho/macho.h"
#include "store/store.h"

#define WHOST_MAX_CANDIDATES 32
#define WHOST_TEXT_CAP 256        /* 预编辑串上限 */
/* 候选/上屏文本上限（常用语最长 4096 字节，再留 NUL） */
#define WHOST_CANDIDATE_CAP (WSTORE_PHRASE_TEXT_MAX + 1)
#define WHOST_MAX_SESSIONS 32
/* S13：关掉的会话保留下来复用，避免反复 create/destroy 泄漏引擎资源。 */
#define WHOST_SESSION_POOL_MAX 4

typedef struct whost_engine whost_engine;

typedef struct {
    char text[WHOST_CANDIDATE_CAP];
    /* 候选 id 是引擎内部的不透明串：实测整句候选可到 200+ 字节，
     * 太小会导致 id 被丢弃，select 时传空 id 会让引擎 FATAL 退出。 */
    char id[512];
    uint32_t id_len;
    bool from_phrase;
} whost_candidate;

typedef struct {
    uint64_t handle;
    uint64_t wire_id;          /* 对客户端暴露的 id，与引擎 handle 解耦 */
    uint64_t config_hash;      /* 建会话时用的 config 指纹，复用前比对 */
    char preedit[WHOST_TEXT_CAP];
    size_t preedit_len;
    whost_candidate candidates[WHOST_MAX_CANDIDATES];
    size_t candidate_count;
    /* 选词上屏后为 true，直到下一次按键。期间引擎仍可能推送候选事件，
     * 但那些候选 id 属于新状态，拿它们去 select 会让引擎判定
     * invalid candidate_id 并致命退出（实测会导致输入中断），
     * 因此这段时间必须拒绝 select、忽略候选更新。 */
    bool awaiting_key;
    bool committed;
    char committed_text[WHOST_CANDIDATE_CAP];
} whost_session;

struct whost_engine {
    const wmacho *macho;
    const wsession_api *api;
    char version[64];
    wstore store;
    whost_session sessions[WHOST_MAX_SESSIONS];
    size_t session_count;
    uint64_t next_session_id;
    whost_session *active;
    whost_config config;    /* S11：输入选项，默认值在 engine_init 里设置 */
    /*
     * S13：空闲会话池。引擎的 destroy_session 在我们的补丁下并不归还
     * 全部资源（实测每次 create+destroy 常驻 RSS +550~610 KB），而
     * IBus/fcitx5 每次焦点切换都会关掉再开一个会话。这里把关闭的会话
     * 复位后留在池里，下次 open 直接复用；配置变了就不复用、照旧销毁。
     */
    struct {
        uint64_t handle;
        uint64_t config_hash;
    } pool[WHOST_SESSION_POOL_MAX];
    size_t pool_count;
};

/* host-worker（引擎子进程）启动参数。 */
typedef struct {
    int listen_fd;      /* 监督进程创建好的 AF_UNIX 监听 fd */
    int status_fd;      /* 就绪管道写端；-1 表示不报告 */
    int pid_fd;         /* 监督进程写入宿主命名空间 pid 的管道读端；-1 表示无 */
    long restarts;      /* 本次启动时监督进程累计的重启次数 */
    bool sandbox_launched;  /* 是否经 bwrap 启动 */
    const char *host_netns; /* 监督进程所在 netns，用于核验隔离 */
    bool json;
    bool verbose;
} whost_worker_options;

/* 引擎初始化：initialize → patch/hook → io loop → 词典 → group sync。 */
whost_engine *whost_engine_init(const char *app, const wmacho *macho,
                                const wsession_api *api, bool verbose);
void whost_engine_free(whost_engine *engine);
const char *whost_engine_version(const whost_engine *engine);
size_t whost_engine_session_count(const whost_engine *engine);

/*
 * S13：启动就绪探测。引擎没有公开“用户词库加载完成”的查询接口，
 * 这里用一次完整的探测会话（create → 按键 → 候选回调 → close）证明
 * 真实请求路径已经可用。失败按 1 ms 退避重试，超过 timeout_ms 返回
 * 错误（监督进程按启动失败处理）。
 */
int whost_engine_wait_ready(whost_engine *engine, int timeout_ms);

whost_session *whost_session_find(whost_engine *engine, uint64_t id);

/*
 * 构造「新会话」要用的 config：清零并填官方默认值，再写入当前模糊音设置。
 * 新建会话与 config_get 的 session_bytes 都走这一个函数，保证报出的字节
 * 就是实际交给 wxime_create_session 的那份内容。
 */
void whost_engine_session_config(const whost_engine *engine,
                                 wsession_config *config);

uint64_t whost_session_open(whost_engine *engine);
void whost_session_close(whost_engine *engine, uint64_t session);
int whost_key(whost_engine *engine, uint64_t session, char key);
whost_session *whost_session_by_id(whost_engine *engine, uint64_t id);
int whost_select(whost_engine *engine, uint64_t session, int index,
                 const char *text);
int whost_reset(whost_engine *engine, uint64_t session);
int whost_set_option(whost_engine *engine, uint64_t session, int key,
                     bool value);

/*
 * 引擎子进程主循环：在已监听的 fd 上 accept，处理 ndjson 请求。
 * 就绪后经 status_fd 写一行 "ready <engine-version>"。
 */
int whost_worker_run(const char *app, const wmacho *macho,
                     const wsession_api *api,
                     const whost_worker_options *options);

/*
 * 监督进程：创建并持有监听 socket，fork/exec 引擎子进程（默认在
 * bwrap 沙箱内），子进程异常退出时按退避策略重启，degraded 时由
 * 监督进程自己回应 engine-unavailable。
 */
int whost_supervise(const char *app, const char *socket_path, bool sandbox,
                    bool json, bool verbose);

/* 默认 Unix socket 路径（$XDG_RUNTIME_DIR 或 $HOME 回退）。 */
void whost_default_socket_path(char *out, size_t capacity);

#endif
