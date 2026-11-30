#ifndef WAA_SHA256_H
#define WAA_SHA256_H
#include <stddef.h>
#include <stdint.h>
void waa_sha256_bytes(const void *data, size_t len, char hex[65]);
/* Hash from the current position. The caller owns fd. */
int waa_sha256_fd(int fd, char hex[65]);
int waa_sha256_file(const char *path, char hex[65]);
#endif
