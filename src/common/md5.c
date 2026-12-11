#include "common/md5.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* RFC 1321 §3.4 的常量表与循环左移位数。 */
static const uint32_t k_md5_k[64] = {
    0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee,
    0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
    0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be,
    0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
    0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa,
    0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
    0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed,
    0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
    0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c,
    0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
    0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05,
    0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
    0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039,
    0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
    0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1,
    0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391,
};

static const unsigned char k_md5_shift[64] = {
    7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
    5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20, 5, 9, 14, 20,
    4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
    6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21,
};

static uint32_t md5_rotl(uint32_t value, unsigned count)
{
    return (value << count) | (value >> (32 - count));
}

static void md5_transform(uint32_t state[4], const uint8_t block[64])
{
    uint32_t m[16];
    uint32_t a = state[0];
    uint32_t b = state[1];
    uint32_t c = state[2];
    uint32_t d = state[3];
    int i;

    for (i = 0; i < 16; i++) {
        m[i] = (uint32_t)block[i * 4]
               | ((uint32_t)block[i * 4 + 1] << 8)
               | ((uint32_t)block[i * 4 + 2] << 16)
               | ((uint32_t)block[i * 4 + 3] << 24);
    }
    for (i = 0; i < 64; i++) {
        uint32_t f;
        unsigned g;
        uint32_t previous_d = d;

        switch (i / 16) {
        case 0:
            f = (b & c) | (~b & d);
            g = (unsigned)i;
            break;
        case 1:
            f = (d & b) | (~d & c);
            g = (unsigned)((5 * i + 1) % 16);
            break;
        case 2:
            f = b ^ c ^ d;
            g = (unsigned)((3 * i + 5) % 16);
            break;
        default:
            f = c ^ (b | ~d);
            g = (unsigned)((7 * i) % 16);
            break;
        }
        d = c;
        c = b;
        b = b + md5_rotl(a + f + k_md5_k[i] + m[g], k_md5_shift[i]);
        a = previous_d;
    }
    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
}

void wmd5_init(wmd5_ctx *ctx)
{
    if (ctx == NULL) {
        return;
    }
    ctx->state[0] = 0x67452301;
    ctx->state[1] = 0xefcdab89;
    ctx->state[2] = 0x98badcfe;
    ctx->state[3] = 0x10325476;
    ctx->bytes = 0;
    memset(ctx->buffer, 0, sizeof(ctx->buffer));
}

void wmd5_update(wmd5_ctx *ctx, const void *data, size_t length)
{
    const uint8_t *p = (const uint8_t *)data;
    size_t used;

    if (ctx == NULL || (data == NULL && length > 0)) {
        return;
    }
    used = (size_t)(ctx->bytes % 64);
    ctx->bytes += (uint64_t)length;
    if (used > 0) {
        size_t free_bytes = 64 - used;

        if (length < free_bytes) {
            memcpy(ctx->buffer + used, p, length);
            return;
        }
        memcpy(ctx->buffer + used, p, free_bytes);
        md5_transform(ctx->state, ctx->buffer);
        p += free_bytes;
        length -= free_bytes;
    }
    while (length >= 64) {
        md5_transform(ctx->state, p);
        p += 64;
        length -= 64;
    }
    if (length > 0) {
        memcpy(ctx->buffer, p, length);
    }
}

void wmd5_final(wmd5_ctx *ctx, uint8_t digest[WMD5_DIGEST_SIZE])
{
    uint64_t bits;
    size_t used;
    size_t pad;
    uint8_t padding[64];
    int i;

    if (ctx == NULL || digest == NULL) {
        return;
    }
    bits = ctx->bytes * 8;
    used = (size_t)(ctx->bytes % 64);
    pad = (used < 56) ? (56 - used) : (120 - used);
    memset(padding, 0, sizeof(padding));
    padding[0] = 0x80;
    /* 补到 56 mod 64；此时 buffer 里正好是 56 字节。 */
    wmd5_update(ctx, padding, pad);
    for (i = 0; i < 8; i++) {
        ctx->buffer[56 + i] = (uint8_t)((bits >> (8 * i)) & 0xff);
    }
    md5_transform(ctx->state, ctx->buffer);

    for (i = 0; i < 4; i++) {
        digest[i * 4] = (uint8_t)(ctx->state[i] & 0xff);
        digest[i * 4 + 1] = (uint8_t)((ctx->state[i] >> 8) & 0xff);
        digest[i * 4 + 2] = (uint8_t)((ctx->state[i] >> 16) & 0xff);
        digest[i * 4 + 3] = (uint8_t)((ctx->state[i] >> 24) & 0xff);
    }
}

void wmd5_hex(const void *data, size_t length, char out[WMD5_HEX_SIZE])
{
    static const char hex[] = "0123456789abcdef";
    wmd5_ctx ctx;
    uint8_t digest[WMD5_DIGEST_SIZE];
    size_t i;

    wmd5_init(&ctx);
    wmd5_update(&ctx, data, length);
    wmd5_final(&ctx, digest);
    for (i = 0; i < WMD5_DIGEST_SIZE; i++) {
        out[i * 2] = hex[digest[i] >> 4];
        out[i * 2 + 1] = hex[digest[i] & 0x0f];
    }
    out[WMD5_HEX_SIZE - 1] = '\0';
}

bool wmd5_file_hex(const char *path, char out[WMD5_HEX_SIZE],
                   uint64_t *size_out, int *err_out)
{
    static const char hex[] = "0123456789abcdef";
    unsigned char *buffer;
    wmd5_ctx ctx;
    uint8_t digest[WMD5_DIGEST_SIZE];
    uint64_t total = 0;
    FILE *file;
    size_t i;

    if (err_out != NULL) {
        *err_out = 0;
    }
    if (path == NULL || out == NULL) {
        if (err_out != NULL) {
            *err_out = EINVAL;
        }
        return false;
    }
    file = fopen(path, "rb");
    if (file == NULL) {
        if (err_out != NULL) {
            *err_out = errno;
        }
        return false;
    }
    buffer = malloc(1u << 16);
    if (buffer == NULL) {
        if (err_out != NULL) {
            *err_out = ENOMEM;
        }
        fclose(file);
        return false;
    }
    wmd5_init(&ctx);
    for (;;) {
        size_t read_size = fread(buffer, 1, 1u << 16, file);

        if (read_size > 0) {
            wmd5_update(&ctx, buffer, read_size);
            total += read_size;
        }
        if (read_size < (1u << 16)) {
            if (ferror(file)) {
                int saved = errno != 0 ? errno : EIO;

                if (err_out != NULL) {
                    *err_out = saved;
                }
                free(buffer);
                fclose(file);
                return false;
            }
            break;
        }
    }
    free(buffer);
    if (fclose(file) != 0) {
        if (err_out != NULL) {
            *err_out = errno;
        }
        return false;
    }
    wmd5_final(&ctx, digest);
    for (i = 0; i < WMD5_DIGEST_SIZE; i++) {
        out[i * 2] = hex[digest[i] >> 4];
        out[i * 2 + 1] = hex[digest[i] & 0x0f];
    }
    out[WMD5_HEX_SIZE - 1] = '\0';
    if (size_out != NULL) {
        *size_out = total;
    }
    return true;
}
