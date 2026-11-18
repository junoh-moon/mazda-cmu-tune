#ifndef WAA_SHA256_H
#define WAA_SHA256_H
#include <stddef.h>
#include <stdint.h>
void waa_sha256_bytes(const void *data, size_t len, char hex[65]);
/* 1 on success. Reads the whole file; call only from the shim's own thread. */
int waa_sha256_file(const char *path, char hex[65]);
#endif
