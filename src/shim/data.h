#ifndef WETYPE_SHIM_DATA_H
#define WETYPE_SHIM_DATA_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/*
 * 导入符号的两种语义。函数的“地址”就是可调用入口；数据的“地址”必须
 * 是变量自身的地址（官方机器码会再解引用一次，例如
 *   mov <got>(%rip),%rax ; mov (%rax),%rax  ← ___stack_chk_guard
 * ）。把陷阱桩地址当数据用只会读到桩里的机器码，语义是错的。
 */
typedef enum {
    WSHIM_KIND_FUNCTION = 0,
    WSHIM_KIND_DATA = 1
} wshim_kind;

/*
 * 在 Mach-O 原始符号名（保留前导下划线，例如 "___stack_chk_guard"）上
 * 查宿主垫片。命中返回 true，并把宿主地址写入 **address。
 *
 * 命中数据符号时，address 一定是变量地址；命中函数符号时是函数入口。
 * lookup 只匹配 Mach-O 名字，不匹配去下划线后的名字，避免把
 * "___stack_chk_guard" 和 "__stack_chk_guard" 这类相近名字混在一起。
 */
bool shim_lookup(const char *macho_name, void **address, wshim_kind *kind);

/*
 * 弱绑定（BIND_SPECIAL_DYLIB_WEAK_LOOKUP）找不到 dlsym 目标时的最后兜底。
 *
 * 目前只合成 C++ typeinfo 名字对象（Mach-O 名 "__ZTS<mangled>"）：该对象的
 * 内容就是 <mangled>，供 typeid(T).name() / __cxa_demangle 使用。Linux
 * libc++ 把 std::string 的 typeinfo 名字作为隐藏符号，不导出，而 macOS
 * libc++abi 导出；官方 loguru 在打印 std::string 时会 type_name<std::string>()
 * 并 demangle 它，否则会 strdup(NULL)。
 *
 * 命中返回 true，address 指向一个永久有效的 NUL 结尾字符串。
 */
bool shim_weak_lookup(const char *macho_name, void **address);

/*
 * 宿主栈保护 canary。所有 import ___stack_chk_guard 的槽位都指向这里；
 * 官方函数把读到的值压到栈上，返回前再读同一个变量做比较。
 */
extern uintptr_t wshim_stack_chk_guard;

/* ___stack_chk_fail：打印一行后 abort（不返回）。 */
void wshim_stack_chk_fail(void);

#endif /* WETYPE_SHIM_DATA_H */
