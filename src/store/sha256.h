#ifndef WETYPE_STORE_SHA256_H
#define WETYPE_STORE_SHA256_H

#include <stddef.h>
#include <stdint.h>

#define WSHA256_HEX_SIZE 65

/*
 * 最小 SHA-256 实现（只依赖 libc，不引第三方库）。
 * 输出 64 个小写十六进制字符 + NUL；调用方按需截取前 16 位。
 */
void wsha256_hex(const void *data, size_t length, char out[WSHA256_HEX_SIZE]);

#endif /* WETYPE_STORE_SHA256_H */
