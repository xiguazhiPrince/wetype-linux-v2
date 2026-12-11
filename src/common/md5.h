#ifndef WETYPE_COMMON_MD5_H
#define WETYPE_COMMON_MD5_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define WMD5_DIGEST_SIZE 16
#define WMD5_HEX_SIZE 33

/*
 * 最小 MD5 实现（RFC 1321，只依赖 libc）。
 *
 * 用途：按官方 imeData.bundle/index.json 里的 md5 校验运行时文件完整性。
 * 这是校验协议，不是安全哈希；选 MD5 是因为清单只提供 MD5。
 */
typedef struct {
    uint32_t state[4];
    uint64_t bytes;
    uint8_t buffer[64];
} wmd5_ctx;

void wmd5_init(wmd5_ctx *ctx);
void wmd5_update(wmd5_ctx *ctx, const void *data, size_t length);
void wmd5_final(wmd5_ctx *ctx, uint8_t digest[WMD5_DIGEST_SIZE]);

/* 一次性计算内存块，输出 32 个小写十六进制字符 + NUL。 */
void wmd5_hex(const void *data, size_t length, char out[WMD5_HEX_SIZE]);

/*
 * 流式计算文件 MD5。成功返回 true，*size_out 为文件字节数；
 * 失败返回 false，*err_out 为 errno（可能为 EIO/ENOMEM）。
 */
bool wmd5_file_hex(const char *path, char out[WMD5_HEX_SIZE],
                   uint64_t *size_out, int *err_out);

#endif /* WETYPE_COMMON_MD5_H */
