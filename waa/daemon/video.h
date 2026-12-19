#ifndef WAA_VIDEO_H
#define WAA_VIDEO_H
#include "daemon.h"
/* Video continuity rows from the aap_service preload's state (video.c, waa/aacfix/vidmon.c): called
   from resource_sample for each transport's session start, minute and end. */
void video_sample(const char *transport, enum sample_point point);
/* G10: at the 20 s early sample (main.c): the first picture's stamp once, when the record has it already */
void video_early(const char *transport);
/* Extra fields for a `video_gap` row at time at_ms ("" for none): resources.c, from its per-second ring. */
const char *video_gap_context(long long at_ms);
void video_input_link(long long at, char flags[3]);
/* The session's video for the video window's judgement (vwin.c): video_session_begin when the session
   reaches CONNECTED (main.c), video_session_count at its end, after the end sample (main.c finish). */
struct video_count {
    long long pid;    /* the aap_service of the record */
    long long frames; /* frames that arrived at the stock video push since the begin */
    long long starts; /* stock player plays (the HMI's video focus) since the begin */
};
void video_session_begin(void);
/* The session's video summary (video_session's fields) as `video_hold`, when the phone's Bluetooth link drops
   while the session goes on (main.c hangup); video_session at the end is unchanged */
void video_hold(const char *transport);
/* 0 and *c, or -1 when unknown (no begin, an unreadable state, a record unchanged since the begin or none at
   either end, records skipped, present then gone, an open record with pub=edges, an open play-only record whose
   play was published less than 5 s before) */
int video_session_count(struct video_count *c);
long long video_stall_picture(long long onset, long long recovery);
#endif
