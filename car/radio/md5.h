#ifndef CMUTUNE_RADIO_MD5_H
#define CMUTUNE_RADIO_MD5_H
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

struct md5 {
    uint32_t state[4];
    uint64_t count;
    unsigned char block[64];
};
void md5_start(struct md5 *ctx);
void md5_update(struct md5 *ctx, const void *data, size_t size);
void md5_finish(struct md5 *ctx, char result[33]);
int md5_file(const char *name, char result[33]);
#endif
