#include "md5.h"
#include <string.h>

/* RFC 1321, little-endian ARM. Use memcpy for unaligned input words. */
static const uint32_t constant[64] = {
    0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a, 0xa8304613, 0xfd469501,
    0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be, 0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821,
    0xf61e2562, 0xc040b340, 0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
    0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8, 0x676f02d9, 0x8d2a4c8a,
    0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c, 0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70,
    0x289b7ec6, 0xeaa127fa, 0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
    0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92, 0xffeff47d, 0x85845dd1,
    0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1, 0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391};

static void transform(uint32_t state[4], const unsigned char block[64])
{
    static const unsigned char rotations[4][4] = {
        {7, 12, 17, 22}, {5, 9, 14, 20}, {4, 11, 16, 23}, {6, 10, 15, 21}};
    uint32_t w[16];
    uint32_t a = state[0], b = state[1], c = state[2], d = state[3];
    memcpy(w, block, sizeof(w));
    for (unsigned i = 0; i < 64; i++) {
        uint32_t f, word;
        switch (i / 16) {
        case 0:
            f = (b & c) | (~b & d);
            word = i;
            break;
        case 1:
            f = (d & b) | (~d & c);
            word = (5 * i + 1) % 16;
            break;
        case 2:
            f = b ^ c ^ d;
            word = (3 * i + 5) % 16;
            break;
        default:
            f = c ^ (b | ~d);
            word = 7 * i % 16;
            break;
        }
        uint32_t v = a + f + constant[i] + w[word];
        unsigned r = rotations[i / 16][i % 4];
        a = d;
        d = c;
        c = b;
        b += (v << r) | (v >> (32 - r));
    }
    state[0] += a;
    state[1] += b;
    state[2] += c;
    state[3] += d;
}

void md5_start(struct md5 *ctx)
{
    *ctx = (struct md5){{0x67452301, 0xefcdab89, 0x98badcfe, 0x10325476}, 0, {0}};
}

void md5_update(struct md5 *ctx, const void *data, size_t size)
{
    const unsigned char *src = data;
    size_t used = ctx->count % 64;
    ctx->count += size;
    while (size) {
        size_t n = size < 64 - used ? size : 64 - used;
        memcpy(ctx->block + used, src, n);
        src += n;
        size -= n;
        used += n;
        if (used == 64) {
            transform(ctx->state, ctx->block);
            used = 0;
        }
    }
}

void md5_finish(struct md5 *ctx, char result[33])
{
    uint64_t bits = ctx->count * 8;
    unsigned char padding[64] = {128};
    md5_update(ctx, padding, 1 + (119 - ctx->count % 64) % 64);
    md5_update(ctx, &bits, sizeof(bits));
    const unsigned char *digest = (const unsigned char *)ctx->state;
    for (size_t i = 0; i < 16; i++)
        sprintf(result + 2 * i, "%02x", digest[i]);
}

int md5_file(const char *name, char result[33])
{
    FILE *f = fopen(name, "rb");
    if (!f)
        return -1;
    struct md5 ctx;
    unsigned char buf[8192];
    size_t n;
    md5_start(&ctx);
    while ((n = fread(buf, 1, sizeof(buf), f)) != 0)
        md5_update(&ctx, buf, n);
    int bad = ferror(f);
    if (fclose(f) || bad)
        return -1;
    md5_finish(&ctx, result);
    return 0;
}
