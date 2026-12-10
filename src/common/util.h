#ifndef WETYPE_COMMON_UTIL_H
#define WETYPE_COMMON_UTIL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* 小端/大端整数读取；调用方保证 p 至少有对应字节数。 */
uint32_t util_u32le(const uint8_t *p);
uint32_t util_u32be(const uint8_t *p);
uint64_t util_u64le(const uint8_t *p);
uint64_t util_u64be(const uint8_t *p);

/* 溢出安全的整数运算。 */
bool util_u64_add(uint64_t a, uint64_t b, uint64_t *out);
bool util_u64_mul(uint64_t a, uint64_t b, uint64_t *out);
bool util_u64_round_up(uint64_t value, uint64_t alignment, uint64_t *out);

/* 系统页大小；始终返回正数。 */
size_t util_page_size(void);

/*
 * 从 fd 的 offset 处读满 len 字节。成功返回 0；失败返回 -1 并设置 errno。
 * 提前 EOF 视为 EIO，而不是成功。
 */
int util_pread_full(int fd, void *buf, size_t len, uint64_t offset);

/* 读取一段文件内容到 malloc 缓冲区。失败返回 NULL 并设置 errno。 */
uint8_t *util_read_alloc(int fd, uint64_t offset, uint64_t len);

/*
 * 把 --app 归一化成 Mach-O 文件路径：
 *   - 目录：拼上 Contents/MacOS/WeType
 *   - 普通文件：原样使用
 * 支持开头的 "~/"。失败返回 false，已在 stderr 记录原因。
 */
bool util_path_resolve_app(const char *app, char *out, size_t out_size);

#endif /* WETYPE_COMMON_UTIL_H */
