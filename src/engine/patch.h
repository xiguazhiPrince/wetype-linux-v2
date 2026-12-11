#ifndef WETYPE_ENGINE_PATCH_H
#define WETYPE_ENGINE_PATCH_H

#include <stddef.h>
#include <stdint.h>

#include "macho/macho.h"

/*
 * 引擎机器码的受控补丁。
 *
 * 每条补丁在写入前校验原始字节；任何一条不匹配（换版本/地址漂移）都
 * 返回 WERR_INPUT，CLI 按“非法输入”退出（exit 3）。
 *
 * 当前只有一条：searcher 工厂收尾时跳过 `unique_ptr<IDict>` 的析构，
 * 避免它把仍被会话使用的 DictManager 提前销毁。这是**受控泄漏**，
 * 只为一次性 CLI 进程验证 create_session/process_input；正式常驻
 * daemon 版本要换成进程级单例/永不析构的生命周期方案。
 */
int wengine_apply_patches(const wmacho *macho);

/*
 * 在 wxime_initialize 之前安装：把 0x10116b974 的
 * `call ConfigLookup` 重定向到一个 14 字节的跳转桩。桩里先调用原查找，
 * 如果 key 是 "wxime_config" 且 GlobalSessionMgr 还没建，就趁 provider
 * （initialize 栈上的 ConfigView）还活着调用创建器 0x100b8f550，
 * 把 gGlobalSessionMgr_ 建出来，再返回原查找结果。
 *
 * 原因：官方 App 在 initialize 期间建这个单例；宿主直接调创建器时
 * provider 已经随栈帧销毁。这里复刻官方时序。
 */
int wengine_install_session_hook(const wmacho *macho);

/*
 * ThrowHelper fatal 诊断：把 0x1008d3a37 的 call 0x10116d370 重定向到
 * 宿主桩，打印异常对象的 func/line/message 后原样转交给引擎 fatal。
 */
int wengine_install_fatal_hook(const wmacho *macho);

/* 诊断：在 visitor 的 cmp %rdx,0xf8(%r13) 处打印 index 与 graph 计数。 */
int wengine_install_visitor_probe(const wmacho *macho);

#endif