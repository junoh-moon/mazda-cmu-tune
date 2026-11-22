#ifndef WAA_VIDEO_H
#define WAA_VIDEO_H
#include "daemon.h"
/* Video continuity rows from the aap_service preload's state (video.c, waa/aacfix/vidmon.c): called
   from resource_sample for each transport's session start, minute and end. */
void video_sample(const char *transport, enum sample_point point);
/* MERGE POINT: extra fields for a `video_gap` row at time at_ms ("" for none). video.c has a weak stub;
   a definition elsewhere in the daemon (its per-second ring) replaces it. */
const char *video_gap_context(long long at_ms);
#endif
