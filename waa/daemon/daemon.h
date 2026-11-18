#ifndef WAA_DAEMON_H
#define WAA_DAEMON_H
#include <dbus/dbus.h>
#include <stdint.h>
#include <sys/types.h>
#include "wpp_pty.h"

#define RECEIVER_PORT 5288
#define FAILURE_LIMIT 3

struct record {
    char boot[40], reason[80];
    unsigned failures, stopped;
    long pid;
    unsigned long long born;
};

struct receiver {
    unsigned long seq, cmd_seq, ended;
    char gen[64], state[16], pin[16], serial[64], last_end[64], detail[16], reply[80];
    int wired, teardown;
};

const char *setting(const char *name, const char *fallback);
void note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
int read_text(const char *path, char *buf, size_t cap);
int storage_open(struct record *r);
int save_record(const struct record *r);
int credentials(char ssid[33], char key[64]);
int bds_find(struct record *r);
int bds_same(const struct record *r);
int shim_state(struct receiver *s);
int shim_command(const char *cmd);
const char *shim_blocked(const struct receiver *s);

DBusConnection *bus_open(const char *address);
void bus_close(DBusConnection *c);
DBusMessage *bus_call(DBusConnection *c, DBusMessage *m);
struct bca_event {
    unsigned status, device, result;
    char path[32];
};
/* Returns 1 for a service status, 0 for unhandled, -1 for owner change. */
int bca_message(DBusMessage *m, const char *owner, struct bca_event *e);
int bca_query(DBusConnection *c, const char *owner, struct bca_event *e);
int bca_owner(DBusConnection *c, char owner[256]);
void bca_subscribe(DBusConnection *c);

int ap_start(void);
int ap_status(char ip[16], char mac[18], unsigned *freq);
int ap_down(void);
int ap_worker_alive(void);
void ap_logs(void);
int ap_log_fd(void);
int ap_guard(int argc, char **argv);
#endif
