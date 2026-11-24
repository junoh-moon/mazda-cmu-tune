#ifndef WAA_CHSW_H
#define WAA_CHSW_H
/* TI's own AP channel switch, beacon first (`--ch-switch-probe`, waa/ap/README.md
   "Channel switch probe"), with raw generic netlink and hostapd's control socket.

   The numbers are those of TI's ol_R5.SP8.01 tree (git.ti.com wl12xx/wl12xx,
   include/linux/nl80211.h and net/wireless/nl80211.c), checked against the car's
   cfg80211.ko (na-74.00.324A): its command table entry for 103 (.data+0xb14: admin
   only, interface up) leads to nl80211_ap_channel_switch (.text+0x8e78), which reads
   attributes 170, 38 and 39 and refuses any channel type but HT20 (1);
   nl80211_ch_switch_notify (.text+0x16674) sends command 88 with attributes 3, 38 and
   39 on the "mlme" group (.data+0x1f4). Stock hostapd 2.6 asks for upstream command
   102 instead, which this kernel does not register.

   Why the beacon comes first (private studies deep-20261124/ch, two of them running
   the stock firmware's own code under emulation): command 103 becomes firmware
   command 20, which only arms the AP switch. At every beacon update the firmware
   (7.3.10.0.142, single role) looks for element 37 (Channel Switch Announcement,
   25 03 <mode> <channel> <count>) in the beacon template; only when it is there does
   it write the command's count into it, count down once a beacon, retune after the
   last and raise the completion event that makes mac80211 wake the transmit queues it
   stopped when it took the request (and send command 88). It expects the element to
   stay while it counts. Without the element the switch stays armed for good. TI's own
   hostapd writes the element first, sends 103, and rebuilds the beacon at the
   completion; this does the same through the stock hostapd's control socket
   (`SET vendor_elements`, `UPDATE_BEACON`; hostapd 2.6 copies vendor_elements, any
   element ID, into the beacon tail and probe responses, not into association
   responses). */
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
    CHSW_BEACON_MS = 103,            /* one beacon interval, 100 TU (102.4 ms), rounded up */
    CHSW_FLUSH_MS = 500,             /* wl1271_tx_flush's bound inside the request */
};

/* The sequencer's I/O, so the tests drive it without a kernel or hostapd.
   recv: one netlink datagram's bytes, 0 when nothing came within timeout_ms, -1 (errno
   set) on an error. ctl: hostapd's answer to cmd (NUL-terminated in reply), its length,
   -1 none within timeout_ms. idle: wait ms. The real recv, ctl and idle keep the
   measurements going while they wait (the pings to the phone, hostapd's station events). */
struct chsw_io {
    void *ctx;
    int (*send)(void *ctx, const void *buf, size_t len);
    ssize_t (*recv)(void *ctx, void *buf, size_t cap, int timeout_ms);
    int (*join)(void *ctx, uint32_t group);
    int64_t (*now)(void *ctx);
    int (*ctl)(void *ctx, const char *cmd, char *reply, size_t cap, int timeout_ms);
    void (*idle)(void *ctx, int ms);
};

struct chsw_plan {
    uint32_t ifindex, freq, count;
    int lead_ms;  /* measured before the element goes in (the pings' baseline) */
    int tail_ms;  /* measured after the completion */
};

/* hostapd's answers: 1 "OK", 0 anything else, -1 none in time, -2 not asked */
struct chsw_result {
    int setup;              /* 0: nl80211 and its "mlme" group joined; errno, -1 no answer */
    int set, update;        /* SET vendor_elements <element>, UPDATE_BEACON */
    int sent;               /* 1 once command 103 went to the kernel */
    int req;                /* 0 acknowledged, errno of the kernel's answer, -1 none in time */
    long long req_ms;       /* the send itself (the kernel's TX flush and firmware command run in it) */
    int event;              /* 1: command 88 for this interface and the requested frequency;
                               2: only for another frequency (or none) */
    long long event_ms;     /* from the request to that event, -1 without one */
    unsigned event_freq;    /* the frequency the event named, 0 without one */
    int clear;              /* the element out again: 1 both answers OK, 0 not, -2 not tried */
    int ht;                 /* ieee80211n after hostapd took the event: 1 as at the start, 2 set back, 0 could
                               not be set back, -1 unknown */
    unsigned hostapd_freq;  /* hostapd's frequency at the end, 0 unknown */
};

/* Message builders: the bytes on the wire (host byte order, as netlink). */
size_t chsw_family_request(uint8_t *buf, size_t cap, uint32_t seq);
size_t chsw_switch_request(uint8_t *buf, size_t cap, uint16_t family, uint32_t seq, uint32_t ifindex,
                           uint32_t freq, uint32_t count);
/* The family id and the "mlme" group id from a CTRL_CMD_NEWFAMILY answer
   to seq; 0 found, a positive errno for the kernel's error, -1 not this answer. */
int chsw_family_answer(const uint8_t *buf, size_t len, uint32_t seq, uint16_t *family, uint32_t *mlme);
/* The control command that puts the announcement for freq with count into the beacon
   (mode 0: the phone may keep transmitting); 0 for a frequency off channels 1-13. */
int chsw_element_command(char *out, size_t cap, uint32_t freq, uint32_t count);
/* The completion deadline after the request is sent: the TX flush the kernel may still
   do, count + 2 beacon intervals, and a second. */
int chsw_deadline_ms(uint32_t count);
/* The whole sequence (README "Channel switch probe"). */
void chsw_run(const struct chsw_io *io, const struct chsw_plan *plan, struct chsw_result *r);

/* ---- the measurements ------------------------------------------------- */
/* The pings: sent and answered at times (ms) from the train's start. */
enum { CHSW_PINGS = 512 };
struct chsw_pings {
    int sent;
    int64_t start, end;              /* the train's window */
    int64_t answered[CHSW_PINGS];    /* time each sequence number came back, -1 not */
};
/* The longest time without an answer in the window (from its start to the first answer,
   between answers, from the last to its end), and the pings never answered. */
void chsw_ping_summary(const struct chsw_pings *p, long long *gap_ms, int *lost);
/* The sequence number of an echo reply with identifier id in an IPv4 datagram, -1 none. */
int chsw_echo_reply(const uint8_t *ip, size_t len, uint16_t id);
size_t chsw_echo_request(uint8_t *buf, size_t cap, uint16_t id, uint16_t seq);

/* The receiver's connection (from the kernel's inet_diag): state (1 established),
   retransmits in a row, backoff, ms since the last data received, total retransmissions. */
struct chsw_tcp {
    int found;
    unsigned state, retransmits, backoff, last_data_recv, total_retrans;
};
/* inet_diag answer (TCPDIAG_GETSOCK, linux 3.0 layout) for local address/port (network order);
   1 found and filled, 0 not in this datagram, -1 the dump's end or an error. */
int chsw_tcp_answer(const uint8_t *buf, size_t len, uint32_t local_ip, uint16_t local_port, struct chsw_tcp *t);
/* The kernel's answer for that address: 0 read (found or not in t), -1 could not ask. */
int chsw_tcp_read(uint32_t local_ip, uint16_t local_port, struct chsw_tcp *t);

int chsw_format(const struct chsw_result *r, char *out, size_t cap);
int ch_switch_probe(int argc, char **argv);
#endif
