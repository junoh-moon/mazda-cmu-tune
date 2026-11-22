#ifndef WAA_VWIN_H
#define WAA_VWIN_H
/* Video window (waa/aacfix/vwin.c, README.md "Video window"): the per-session row and the next start's
 * video-window file (vwin.c). */
#include "video.h"
#define VWIN_JUDGE_MS 15000 /* a CONNECTED session this long without one video frame: the window is blamed */
struct vwin_in {
    char state[16];      /* the preload's state, first word: window=<n>|stock|mismatch|error ("-" absent) */
    char file[8];        /* video-window's first line now ("-" absent) */
    unsigned misses;     /* short played CONNECTED sessions without a frame in this daemon life */
    int connected;       /* this session reached CONNECTED */
    long long connected_ms; /* how long it stayed CONNECTED */
    long long frames;    /* video frames the stock player got in this session; -1 unknown */
    long long starts;    /* stock player plays (the HMI gave AA the video focus) in this session; -1 unknown */
    int excused;         /* the session's end says nothing about the window (vwin_excused) */
};
struct vwin_out { const char *why; char next[8]; unsigned misses; };
void vwin_decide(const struct vwin_in *in, struct vwin_out *out);
/* video: this session's count (video.c video_session_count), NULL when unknown */
void vwin_session_end(int connected, long long connected_ms, const struct video_count *video, const char *reason);
/* 1 for a main.c finish reason that says nothing about the window: the owner's stop, a USB takeover, the daemon's
   or the service's own shutdown */
int vwin_excused(const char *reason);
#endif
