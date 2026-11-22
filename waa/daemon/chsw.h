#ifndef WAA_CHSW_H
#define WAA_CHSW_H
/* One request for TI's own AP channel switch (`--ch-switch-probe`), with raw
   generic netlink. The numbers are those of TI's ol_R5.SP8.01 tree
   (git.ti.com wl12xx/wl12xx, include/linux/nl80211.h and net/wireless/nl80211.c),
   checked against the car's cfg80211.ko (na-74.00.324A): its command table
   entry for 103 (.data+0xb14: admin only, interface up) leads to
   nl80211_ap_channel_switch (.text+0x8e78), which reads attributes 170, 38
   and 39 and refuses any channel type but HT20 (1); nl80211_ch_switch_notify
   (.text+0x16674) sends command 88 with attributes 3, 38 and 39 on the "mlme"
   group (.data+0x1f4). Stock hostapd 2.6 asks for upstream command 102 instead,
   which this kernel does not register. */
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

enum {
    CHSW_CMD_AP_CH_SWITCH = 103,     /* NL80211_CMD_AP_CH_SWITCH (TI) */
    CHSW_CMD_CH_SWITCH_NOTIFY = 88,  /* NL80211_CMD_CH_SWITCH_NOTIFY */
    CHSW_ATTR_IFINDEX = 3,           /* NL80211_ATTR_IFINDEX */
    CHSW_ATTR_WIPHY_FREQ = 38,       /* NL80211_ATTR_WIPHY_FREQ */
    CHSW_ATTR_CHANNEL_TYPE = 39,     /* NL80211_ATTR_WIPHY_CHANNEL_TYPE */
    CHSW_ATTR_COUNT = 170,           /* NL80211_ATTR_CH_SWITCH_COUNT (TI), u32, beacon intervals */
    CHSW_CHAN_HT20 = 1,              /* NL80211_CHAN_HT20, the only type the handler takes */
};

/* The sender's I/O, so the tests feed recorded buffers without a kernel.
   recv returns the bytes of one datagram, 0 when nothing came within
   timeout_ms, -1 (errno set) on an error. */
struct chsw_io {
    void *ctx;
    int (*send)(void *ctx, const void *buf, size_t len);
    ssize_t (*recv)(void *ctx, void *buf, size_t cap, int timeout_ms);
    int (*join)(void *ctx, uint32_t group);
    int64_t (*now)(void *ctx);
};

struct chsw_result {
    int sent;               /* 1 once command 103 went to the kernel */
    int req;                /* 0 acknowledged, errno of the kernel's answer, -1 none in time */
    int event;              /* 1: command 88 for this interface and the requested frequency;
                               2: only for another frequency (or none) */
    long long event_ms;     /* from the request to that event, -1 without one */
    unsigned event_freq;    /* the frequency the event named, 0 without one */
};

/* Message builders: the bytes on the wire (host byte order, as netlink). */
size_t chsw_family_request(uint8_t *buf, size_t cap, uint32_t seq);
size_t chsw_switch_request(uint8_t *buf, size_t cap, uint16_t family, uint32_t seq, uint32_t ifindex,
                           uint32_t freq, uint32_t count);
/* The family id and the "mlme" group id from a CTRL_CMD_NEWFAMILY answer
   to seq; 0 found, a positive errno for the kernel's error, -1 not this answer. */
int chsw_family_answer(const uint8_t *buf, size_t len, uint32_t seq, uint16_t *family, uint32_t *mlme);
/* The whole exchange, bounded by wait_ms. Command 103 is sent only when the
   completion event can be seen (family and group resolved and joined). */
void chsw_run(const struct chsw_io *io, uint32_t ifindex, uint32_t freq, uint32_t count, int wait_ms,
              struct chsw_result *r);
int chsw_format(const struct chsw_result *r, char *out, size_t cap);
int ch_switch_probe(int argc, char **argv);
#endif
