#ifndef WETYPE_INSTALL_INSTALL_H
#define WETYPE_INSTALL_INSTALL_H

#include <stdbool.h>
#include <stddef.h>

#include "macho/macho.h"

#define WINSTALL_PATH_CAP 4096
#define WINSTALL_VERSION_CAP 128
#define WINSTALL_ERROR_CAP 512
#define WINSTALL_MAX_ENTRIES 128
#define WINSTALL_MAX_NAME 256

/*
 * `<prefix>/share/wetype-linux/config.json` 的内存表示。
 * 字段与磁盘 JSON 一一对应；found=false 表示文件不存在或解析失败。
 */
typedef struct {
    char app_path[WINSTALL_PATH_CAP];
    char prefix[WINSTALL_PATH_CAP];
    char runtime_dir[WINSTALL_PATH_CAP];
    char version[WINSTALL_VERSION_CAP];
    char mode[16];               /* "import" 或 "copy" */
    long installed_at;
    bool plugin;                 /* 安装时是否装了 fcitx5 插件 */
    bool autostart;              /* 安装时是否写了 systemd unit */
    bool found;
} winstall_config;

typedef struct {
    const char *app;             /* NULL：用已安装 config 的 app_path */
    const char *prefix;          /* NULL：用注册的 prefix，否则 ~/.local */
    bool copy;                   /* --copy：把 imeData.bundle 复制到运行时目录 */
    bool no_plugin;
    bool no_autostart;
    bool enable_autostart;       /* 仅显式给出时调用 systemctl --user enable */
    bool json;
} winstall_options;

typedef struct {
    const char *prefix;          /* 已解析的绝对路径；NULL 时自行发现 */
    const char *socket_path;     /* NULL：用宿主默认 socket */
    bool json;
} wdoctor_options;

/*
 * CLI 侧真实调用 wxime_get_version 的结果。doctor 不自己映射 Mach-O，
 * 由 cli/main.c 用与 S04 相同的 prepared_open 流程取版本后传进来。
 */
typedef struct {
    bool probed;
    bool ok;
    char version[WINSTALL_VERSION_CAP];
    char error[WINSTALL_ERROR_CAP];
} wdoctor_probe;

typedef struct {
    const char *prefix;          /* NULL：用注册的 prefix，否则 ~/.local */
    bool keep_config;            /* 保留 config.json 与用户数据 */
    bool json;
} wuninstall_options;

/* ---- 路径与配置 ---- */

/* 默认 prefix：$HOME/.local。HOME 无效时返回 false。 */
bool winstall_prefix_default(char *out, size_t cap);

/* 安装注册表路径：$XDG_CONFIG_HOME/wetype-linux/install-prefix。 */
bool winstall_registry_path(char *out, size_t cap);

/*
 * 发现已安装 prefix：优先读注册表，缺失时回退默认 ~/.local。
 * 结果已展开 ~ 并转成绝对路径。
 */
bool winstall_prefix_discover(char *out, size_t cap);

/* 展开 ~、把相对路径拼成绝对路径（不要求路径已存在）。 */
bool winstall_prefix_absolute(const char *raw, char *out, size_t cap);

bool winstall_config_path(const char *prefix, char *out, size_t cap);

/* 读 config.json；成功返回 WERR_OK 并把 found 置 true。 */
int winstall_config_read(const char *prefix, winstall_config *out);

/* ---- 动作（返回 0 或 WERR_*；失败时已写 JSON/诊断） ---- */

int winstall_run(const winstall_options *options, const char *engine_version);
int wdoctor_run(const wdoctor_options *options, const winstall_config *config,
                const wdoctor_probe *probe);
int wuninstall_run(const wuninstall_options *options);

#endif /* WETYPE_INSTALL_INSTALL_H */
