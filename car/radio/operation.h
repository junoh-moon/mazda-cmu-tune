#ifndef CMUTUNE_RADIO_OPERATION_H
#define CMUTUNE_RADIO_OPERATION_H
#include <sys/types.h>
struct actor {
    int fd;
    pid_t pid;
};
#define ACTOR_INIT {-1, 0}
enum operation {
    BODY_HASH,
    FILE_HASH,
    WRITE_BODY,
    APPEND_SUM,
    SYNC,
    RENAME,
    INSERT,
    HANDOFF,
    REPLY
};
struct answer {
    int status;
    char sum[33];
    long finished, handoff_ms, insert_ms;
};
long radio_now(void);
int coordinate(const char *entry, pid_t selector, struct answer *answer);
int issue(struct actor *actor, enum operation op, const char *name, const char *arg,
          const char *point);
struct answer collect(struct actor *actor);
struct answer perform(struct actor *actor, enum operation op, const char *name, const char *arg,
                      const char *point);
void stop_actor(struct actor *actor);
#endif
