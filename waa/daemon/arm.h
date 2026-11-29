#ifndef WAA_ARM_H
#define WAA_ARM_H

enum wifi_boot_action { WIFI_BOOT_CHECK, WIFI_BOOT_READY, WIFI_BOOT_TIMEOUT };

int wifi_boot_available(const char *boot);
int wifi_boot_pending(void);
int wifi_boot_send(const char *boot, int fd, enum wifi_boot_action action);
int wifi_boot_take(int *fd);

#endif
