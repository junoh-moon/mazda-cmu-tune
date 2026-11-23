/* loopquit: a GLib 2.22.1 main loop quit that is never lost (part of libwaa-aacfix.so).
 *
 * The stock player's deinit (libaap_adplayer.so gst_media_audio_player_stop_quit) calls g_main_loop_quit on the
 * player's loop and then pthread_join on the thread that runs it. GLib 2.22.1's quit clears the loop's is_running
 * and writes the context's wake byte only while that thread sits inside poll (ctx->poll_waiting). The loop thread
 * checks is_running and then drops the context lock before its prepare sets poll_waiting: a quit in that gap clears
 * the flag, writes nothing, and the thread then polls its wake pipe without a timeout for good; the join waits for
 * good (the session thread of aap_service, a reconnect blocked until the car restarts). Seen in the aacfix gate under
 * qemu with and without this library (hang26), and in a GLib-only program (gate case LQ).
 *
 * After the real quit a one-shot 20 ms timeout source is attached to the loop's context. g_source_attach takes the
 * context lock and wakes the context while poll_waiting is set, so either the loop thread's next prepare sees the
 * source (its poll gets a 20 ms timeout) or it is already past prepare and gets the wake byte: in both cases it
 * returns to its is_running check and leaves. For every caller in the process: the race is GLib's, not the player's,
 * and a spare wake-up is harmless to any loop (the callback does nothing and removes the source).
 *
 * Lifetime: the context is taken from the loop BEFORE the real quit and held by a reference of ours across the quit and
 * the attach (Fable N3): the loop is never read after the quit, so a caller that let the loop go as soon as its thread
 * left could not make us touch a freed loop or context (today's callers keep the loop until after their join). Afterwards the source belongs to the context: when the context's last reference goes,
 * GLib destroys its sources with it (no callback after that); a context that is never iterated again just keeps one
 * small source. The callback lives in this library, which is preloaded and never unloaded.
 * GLib is resolved from the global scope at the first quit (no NEEDED of ours); when any symbol is missing, only the
 * real quit runs. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <pthread.h>

#define EXPORT __attribute__((visibility("default")))
#define WAKE_MS 20

static struct {
    int ok; /* every GLib symbol resolved */
    void (*quit)(void *loop);
    void *(*get_context)(void *loop);
    void *(*timeout_new)(unsigned ms);
    void (*set_callback)(void *src, int (*fn)(void *), void *data, void (*notify)(void *));
    unsigned (*attach)(void *src, void *ctx);
    void (*unref)(void *src);
    void *(*ctx_ref)(void *ctx);
    void (*ctx_unref)(void *ctx);
} L;

static int wake_once(void *data)
{
    (void)data;
    return 0; /* FALSE: the source goes */
}

static void resolve(void)
{
    L.quit = (void (*)(void *))dlsym(RTLD_NEXT, "g_main_loop_quit");
    L.get_context = (void *(*)(void *))dlsym(RTLD_DEFAULT, "g_main_loop_get_context");
    L.timeout_new = (void *(*)(unsigned))dlsym(RTLD_DEFAULT, "g_timeout_source_new");
    L.set_callback = (void (*)(void *, int (*)(void *), void *, void (*)(void *)))dlsym(RTLD_DEFAULT,
                                                                                         "g_source_set_callback");
    L.attach = (unsigned (*)(void *, void *))dlsym(RTLD_DEFAULT, "g_source_attach");
    L.unref = (void (*)(void *))dlsym(RTLD_DEFAULT, "g_source_unref");
    L.ctx_ref = (void *(*)(void *))dlsym(RTLD_DEFAULT, "g_main_context_ref");
    L.ctx_unref = (void (*)(void *))dlsym(RTLD_DEFAULT, "g_main_context_unref");
    L.ok = L.get_context && L.timeout_new && L.set_callback && L.attach && L.unref && L.ctx_ref && L.ctx_unref;
}

EXPORT void g_main_loop_quit(void *loop)
{
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, resolve);
    if (!L.quit) return; /* no GLib in the process: nothing can have made a loop */
    void *ctx = L.ok && loop ? L.get_context(loop) : 0; /* before the quit, with a reference of ours */
    if (ctx) L.ctx_ref(ctx);
    L.quit(loop);
    if (!ctx) return;
    void *src = L.timeout_new(WAKE_MS);
    if (src) {
        L.set_callback(src, wake_once, 0, 0);
        L.attach(src, ctx);
        L.unref(src);
    }
    L.ctx_unref(ctx);
}
