#ifndef WAA_VWIN_H
#define WAA_VWIN_H
/* Video window (waa/aacfix/vwin.c, README.md "Video window"): the per-session row and the next start's
 * video-window file (vwin.c). */
#define VWIN_JUDGE_MS 15000 /* a CONNECTED session this long without one video frame: the window is blamed */
struct vwin_in {
    char state[16];      /* the preload's state, first word: window=<n>|stock|mismatch|error ("-" absent) */
    char file[8];        /* video-window's first line now ("-" absent) */
    unsigned misses;     /* short CONNECTED patched sessions in a row without a video frame */
    int connected;       /* this session reached CONNECTED */
    long long connected_ms; /* how long it stayed CONNECTED */
    long long frames;    /* video frames the stock player got in this session; -1 unknown */
};
struct vwin_out { const char *why; char next[8]; unsigned misses; };
void vwin_decide(const struct vwin_in *in, struct vwin_out *out);
void vwin_session_end(int connected, long long connected_ms, long long frames);
#endif
