#ifndef WETYPE_INSTALL_INTERNAL_H
#define WETYPE_INSTALL_INTERNAL_H

#include "install/install.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/types.h>

/*
 * S12 安装器内部共享的路径与文件工具。所有函数失败时通过 err/err_cap
 * 返回面向用户的错误文本（带 errno 与 strerror）；成功时不动 err。
 */

/* 用户级路径集合（fcitx5 插件、environment.d、systemd user unit）。 */
typedef struct {
    char home[WINSTALL_PATH_CAP];
    char config_home[WINSTALL_PATH_CAP];
    char data_home[WINSTALL_PATH_CAP];    /* $XDG_DATA_HOME 或 ~/.local/share */
    char lib_dir[WINSTALL_PATH_CAP];      /* ~/.local/lib/fcitx5 */
    char addon_dir[WINSTALL_PATH_CAP];    /* ~/.local/share/fcitx5/addon */
    char plugin_so[WINSTALL_PATH_CAP];
    char plugin_conf[WINSTALL_PATH_CAP];
    char ibus_component_dir[WINSTALL_PATH_CAP]; /* <data_home>/ibus/component */
    char ibus_component[WINSTALL_PATH_CAP];     /* .../wetype.xml */
    char ibus_env_file[WINSTALL_PATH_CAP];      /* environment.d/wetype-ibus.conf */
    char env_dir[WINSTALL_PATH_CAP];      /* $XDG_CONFIG_HOME/environment.d */
    char env_file[WINSTALL_PATH_CAP];
    char unit_dir[WINSTALL_PATH_CAP];     /* $XDG_CONFIG_HOME/systemd/user */
    char unit_file[WINSTALL_PATH_CAP];
    char unit_wants[WINSTALL_PATH_CAP];   /* default.target.wants/<unit> */
} winstall_paths;

void wi_set_error(char *err, size_t err_cap, const char *fmt, ...);

bool wi_home(char *out, size_t cap);
bool wi_config_home(char *out, size_t cap);
bool wi_paths_resolve(winstall_paths *paths, char *err, size_t err_cap);

bool wi_join_path(char *out, size_t cap, const char *dir, const char *name);
bool wi_is_dir(const char *path);
bool wi_is_regular(const char *path);
bool wi_is_executable(const char *path);
bool wi_path_exists(const char *path);
bool wi_mkdirs(const char *path, char *err, size_t err_cap);
bool wi_read_file(const char *path, char **data, size_t *size_out);
bool wi_write_atomic(const char *path, const void *data, size_t length,
                     mode_t mode, char *err, size_t err_cap);
bool wi_copy_file(const char *src, const char *dst, mode_t mode, char *err,
                  size_t err_cap);
bool wi_copy_tree(const char *src, const char *dst, char *err, size_t err_cap);
bool wi_remove_file(const char *path, bool *removed, char *err,
                    size_t err_cap);
bool wi_remove_tree(const char *path, bool *removed, char *err,
                    size_t err_cap);

/* 最小 JSON 写/读（配置文件与 index.json 都是扁平对象）。 */
void wi_json_write_string(FILE *stream, const char *value);
const char *wi_json_field(const char *json, const char *key);
bool wi_json_get_string(const char *json, const char *key, char *out,
                        size_t out_cap);
bool wi_json_get_bool(const char *json, const char *key, bool *out);
bool wi_json_get_long(const char *json, const char *key, long *out);

/*
 * 找 fcitx5 插件 .so 与 addon .conf 的源文件：
 *   1. WETYPE_PLUGIN_SO / WETYPE_PLUGIN_CONF
 *   2. 从 /proc/self/exe 推断的构建树（build/fcitx5/wetype.so、data/wetype.conf）
 *   3. 已经安装到 ~/.local 的副本（用已安装的 wetype 重装时）
 */
bool wi_find_plugin_sources(char *so, size_t so_cap, char *conf,
                            size_t conf_cap, char *err, size_t err_cap);

/*
 * 找 IBus 引擎脚本与组件描述模板：
 *   1. WETYPE_IBUS_ENGINE / WETYPE_IBUS_XML
 *   2. 从 /proc/self/exe 推断的构建树（tools/wetype-ibus、data/wetype-ibus.xml）
 *   3. 已安装的副本（<prefix>/lib/wetype/ibus-engine-wetype、
 *      ~/.local/share/ibus/component/wetype.xml，用于重装）
 * 返回的组件模板由调用方把 @WETYPE_IBUS_ENGINE@ 替换成实际路径。
 */
bool wi_find_ibus_sources(const char *prefix, char *engine, size_t engine_cap,
                          char *xml, size_t xml_cap, char *err,
                          size_t err_cap);

/* systemd unit 写入；不执行 enable。 */
bool wi_write_systemd_unit(const char *prefix, const char *app_path,
                           const winstall_paths *paths, char *err,
                           size_t err_cap);

/* 仅在 --enable-autostart 时调用；失败只作为告警返回 false。 */
bool wi_systemctl_enable(char *err, size_t err_cap);

/* AF_UNIX 连接测试；不发送任何数据。 */
bool wi_socket_connectable(const char *path, char *err, size_t err_cap);

#endif /* WETYPE_INSTALL_INTERNAL_H */
