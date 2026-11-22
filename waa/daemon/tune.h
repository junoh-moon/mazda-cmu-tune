#ifndef WAA_TUNE_H
#define WAA_TUNE_H
/* Thin-stream TCP recovery for the length of a wireless session (tune.c). */
void tune_session_start(void);         /* projection active: remember, then set both to 1 */
void tune_session_end(const char *why); /* write back what was remembered; no-op otherwise */
void tune_recover(void);               /* daemon start: undo what a killed daemon left set */
#endif
