#ifndef CMUTUNE_RADIO_OPERATION_H
#define CMUTUNE_RADIO_OPERATION_H
#include <limits.h>
#include <sys/types.h>
/* No clock reading. A reading before the launcher's entry second is negative. */
#define NO_CLOCK LONG_MIN
struct actor {
    int fd;
    pid_t pid;
    int alone; /* keeps no inherited descriptor above its socket */
};
#define ACTOR_INIT {-1, 0, 0}
enum operation {
    BODY_HASH,
    FILE_HASH,
    WRITE_BODY,
    APPEND_SUM,
    SYNC,
    RENAME,
    INSERT,
    HANDOFF,
    REPLY,
    READ_LINE,  /* a file of exactly one line */
    STOCK_IMAGE /* the firmware digest against its pin */
};
struct answer {
    int status;
    char sum[33];
    long finished, handoff_ms, insert_ms;
    char line[40];
};
long radio_now(void);
int stock_pin(char pin[33]);
int only_line(const char *name, char *line, size_t size);
ssize_t drop_nul(char *line, ssize_t n);
int coordinate(const char *entry, pid_t selector, struct answer *answer);
int issue(struct actor *actor, enum operation op, const char *name, const char *arg,
          const char *point);
struct answer collect(struct actor *actor);
struct answer perform(struct actor *actor, enum operation op, const char *name, const char *arg,
                      const char *point);
void stop_actor(struct actor *actor);
int answered(struct actor *actor);
void abandon(struct actor *actor);
#endif
