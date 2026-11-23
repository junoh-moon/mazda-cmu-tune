/* Test only (gate case LQ; ARM, under qemu-user on the stock rootfs with the STOCK GLib 2.22.1): is a
 * g_main_loop_quit lost when it lands between the loop thread's is_running check and its prepare?
 *
 *   loopquit_race <rounds>
 *
 * Per round: a fresh context and loop, run by its own thread (as the stock player's gst_audio_run_thread runs its
 * loop); an idle source makes the loop iterate once more (as the bus messages of the player's NULL transition do just
 * before the stock quit); then the quit and a 200 ms wait for the thread to return. To make the gap wide and land in
 * it on purpose, the loop thread's context-mutex locks are slowed by 5 ms each from that idle source on (GLib's
 * mutex_lock in g_thread_functions_for_glib_use, the function every LOCK_CONTEXT calls), and the quit comes while
 * the thread waits before its 8th lock: g_main_context_iterate has dropped the context lock after the is_running
 * check and has not yet set poll_waiting in g_main_context_prepare (the 8th and 9th locks, found by a scan in hang26).
 * The stock quit writes the wake byte only while poll_waiting is set: a lost quit leaves the thread in poll on its
 * wake pipe without a timeout. A lost round is ended with one more idle source. Prints
 * "rounds=<n> lost_quits=<k>"; exit 0 when nothing was lost. */
#define _GNU_SOURCE
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

typedef struct _GMainLoop GMainLoop;
typedef struct _GMainContext GMainContext;
extern GMainContext *g_main_context_new(void);
extern void g_main_context_unref(GMainContext *);
extern GMainLoop *g_main_loop_new(GMainContext *, int);
extern void g_main_loop_run(GMainLoop *);
extern void g_main_loop_quit(GMainLoop *);
extern void g_main_loop_unref(GMainLoop *);
extern void *g_idle_source_new(void);
extern void g_source_set_callback(void *, int (*)(void *), void *, void *);
extern unsigned g_source_attach(void *, GMainContext *);
extern void g_source_unref(void *);
extern void g_thread_init(void *);
extern void *g_thread_functions_for_glib_use[]; /* GThreadFunctions; [1] is mutex_lock */

#define QUIT_AT 8 /* the loop thread's lock, counted from the idle source on, before which the quit comes */
static void (*real_lock)(void *);
static pthread_t loop_thread;
static volatile int slow, done, nlock;

static void slow_lock(void *m)
{
    if (slow && pthread_equal(pthread_self(), loop_thread)) {
        __sync_fetch_and_add(&nlock, 1);
        usleep(5000);
    }
    real_lock(m);
}
static int once(void *d)
{
    (void)d;
    return 0;
}
static void *run(void *l)
{
    g_main_loop_run(l);
    done = 1;
    return 0;
}
static void post(GMainContext *c)
{
    void *s = g_idle_source_new();
    g_source_set_callback(s, once, 0, 0);
    g_source_attach(s, c);
    g_source_unref(s);
}

int main(int argc, char **argv)
{
    int rounds = argc > 1 ? atoi(argv[1]) : 20, lost = 0;
    setvbuf(stdout, 0, _IOLBF, 0);
    g_thread_init(0);
    real_lock = (void (*)(void *))g_thread_functions_for_glib_use[1];
    g_thread_functions_for_glib_use[1] = (void *)slow_lock;
    for (int i = 0; i < rounds; i++) {
        GMainContext *c = g_main_context_new();
        GMainLoop *l = g_main_loop_new(c, 0);
        done = 0;
        pthread_create(&loop_thread, 0, run, l);
        usleep(20000);
        nlock = 0;
        slow = 1;
        post(c);
        for (int w = 0; nlock < QUIT_AT && w < 20000; w++) usleep(100); /* bounded: the gate must not hang */
        g_main_loop_quit(l);
        for (int w = 0; w < 50 && !done; w++) usleep(4000);
        slow = 0;
        if (!done) {
            lost++;
            post(c);
        }
        pthread_join(loop_thread, 0);
        g_main_loop_unref(l);
        g_main_context_unref(c);
    }
    printf("rounds=%d lost_quits=%d\n", rounds, lost);
    return lost != 0;
}
