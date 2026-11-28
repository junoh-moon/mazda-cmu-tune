/* Frames between our 48 kHz stereo S16 hand-off and the media ALSA write.
 * The sink inserts zero frames on underrun. A later nonzero frame witnesses
 * delivery of the source zeros before it. Only publish a lead bin when both
 * bounds agree. This meter holds counts, never samples. */
#ifndef WAA_PLAYMETER_H
#define WAA_PLAYMETER_H
#include <stdint.h>
#include <string.h>
struct playmeter {
    uint64_t sent, sound, written, known_zeros, witness, witness_zeros, retry_end;
    int invalid;
};
struct sound_count { unsigned frames, sound, last; };

static inline struct sound_count sound_count(const void *buf, unsigned frames)
{
    struct sound_count s = {frames, 0, 0};
    const unsigned char *p = buf;
    for (unsigned i = 0; i < frames; i++) {
        uint32_t frame;
        memcpy(&frame, p + 4*i, sizeof frame);
        if (frame) { s.sound++; s.last = i + 1; }
    }
    return s;
}

static inline void meter_send(struct playmeter *m, struct sound_count s)
{
    m->sent += s.frames;
    m->sound += s.sound;
    uint64_t zeros = m->sent - m->sound - (s.frames - s.last);
    if (s.sound && !m->witness && zeros > m->known_zeros) {
        m->witness = m->sound;
        m->witness_zeros = zeros;
    }
}

static inline void meter_write(struct playmeter *m, struct sound_count s)
{
    m->written += s.sound;
    if (m->written > m->sound) m->invalid = 1;
    if (m->witness && m->written >= m->witness) {
        m->known_zeros = m->witness_zeros;
        m->witness = 0;
    }
    if (m->written == m->sound && m->written + m->known_zeros >= m->retry_end)
        m->retry_end = 0;
}

/* 0 unknown, 1 empty, 2..62 upper edges in 20 ms steps, 63 over 1220 ms. */
static inline unsigned lead_bin(uint64_t frames)
{
    if (!frames) return 1;
    return frames > 61 * 960 ? 63 : 2 + (unsigned)((frames - 1) / 960);
}

static inline unsigned meter_lead(const struct playmeter *m)
{
    if (m->invalid || m->retry_end) return 0;
    uint64_t low = m->sound - m->written;
    uint64_t high = m->sent - m->written - m->known_zeros;
    /* A few sub-ms trailing zero samples are indistinguishable at the tap. */
    unsigned lo = lead_bin(low / 48 * 48), hi = lead_bin(high / 48 * 48);
    return lo == hi ? hi : 0;
}
#endif
