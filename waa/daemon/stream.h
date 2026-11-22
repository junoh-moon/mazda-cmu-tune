#ifndef WAA_STREAM_H
#define WAA_STREAM_H
/* Stream mode: the per-session row and the next start's mode (stream.c). */
struct stream_in {
    char xml[16], mode[8];   /* the shim's decision for this start: derived|stock, aac|stock ("-" unknown) */
    char file_mode[8];       /* stream-mode's first line now ("-" absent) */
    unsigned misses;         /* derived sessions in a row accepted but never CONNECTED */
    int accepted, connected; /* this session: TCP accepted / receiver CONNECTED */
    long long starts, wrapped, errors, push_fail, oversize, no_config, bad_config, playing, aac_players,
        pcm_media_players;   /* the adapter's counts during this session (playing: after its AAC start) */
    long long start_ms, playing_ms, now_ms; /* CLOCK_MONOTONIC ms; start_ms 0: no AAC start */
};
struct stream_out { const char *media, *why; char next[8]; unsigned misses; };
void stream_decide(const struct stream_in *in, struct stream_out *out);
void stream_init(void);
void stream_session_end(int accepted, int connected);
#endif
