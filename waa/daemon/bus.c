#define _GNU_SOURCE
#include "daemon.h"
#include "service.h"
#include <poll.h>
#include <stdio.h>
#include <string.h>

#define BCA "com.jci.bca"
#define BCA_PATH "/com/jci/bca"
#define BTMUSIC "com.jci.btmusic" /* name, path /com/jci/btmusic and interface of the stock jciBTMUSIC */

static DBusConnection *hmi_bus;
void hmi_bus_register(DBusConnection *c) { hmi_bus = c; }
int hmi_bus_pending(void)
{
    if (!hmi_bus)
        return 1;
    if (dbus_connection_get_dispatch_status(hmi_bus) == DBUS_DISPATCH_DATA_REMAINS)
        return 1;
    int fd;
    if (!dbus_connection_get_unix_fd(hmi_bus, &fd) || fd < 0)
        return 1;
    struct pollfd p = {fd, POLLIN, 0};
    int rc = poll(&p, 1, 0);
    return rc != 0;
}

DBusMessage *bus_call(DBusConnection *c, DBusMessage *m)
{
    if (!m)
        return NULL;
    dbus_message_set_auto_start(m, FALSE);
    DBusMessage *r = dbus_connection_send_with_reply_and_block(c, m, 500, NULL);
    dbus_message_unref(m);
    return r;
}

void bus_close(DBusConnection *c)
{
    if (c) {
        dbus_connection_close(c);
        dbus_connection_unref(c);
    }
}

DBusConnection *bus_open(const char *address)
{
    DBusConnection *c = dbus_connection_open_private(address, NULL);
    if (!c)
        return NULL;
    dbus_connection_set_exit_on_disconnect(c, FALSE);
    dbus_connection_set_max_message_size(c, 64 * 1024);
    dbus_connection_set_max_received_size(c, 128 * 1024);
    /* dbus_bus_register can wait indefinitely for SASL on a stalled CMU bus. */
    int64_t deadline = wpp_now_ms() + 2000;
    while (!dbus_connection_get_is_authenticated(c)) {
        if (wpp_now_ms() >= deadline || !dbus_connection_read_write(c, 50))
            goto fail;
    }
    DBusMessage *r = bus_call(c, dbus_message_new_method_call(DBUS_SERVICE_DBUS, DBUS_PATH_DBUS,
                                                              DBUS_INTERFACE_DBUS, "Hello"));
    const char *name;
    int ok = r && dbus_message_get_args(r, NULL, DBUS_TYPE_STRING, &name, DBUS_TYPE_INVALID) &&
             dbus_bus_set_unique_name(c, name);
    if (r)
        dbus_message_unref(r);
    if (ok)
        return c;
fail:
    bus_close(c);
    return NULL;
}

void bca_subscribe(DBusConnection *c)
{
    dbus_bus_add_match(c,
                       "type='signal',sender='" BCA "',path='" BCA_PATH "',"
                       "interface='" BCA "',member='ConnectionStatusResp'",
                       NULL);
    dbus_bus_add_match(c,
                       "type='signal',sender='org.freedesktop.DBus',"
                       "interface='org.freedesktop.DBus',member='NameOwnerChanged',arg0='" BCA "'",
                       NULL);
    /* The phone's music player state, broadcast on this HMI bus (svcjcibtmusic.so 0xa9d0/0x1c01c). */
    dbus_bus_add_match(c,
                       "type='signal',sender='" BTMUSIC "',path='/com/jci/btmusic',"
                       "interface='" BTMUSIC "',member='StreamingPlayerStatus'",
                       NULL);
    /* The stock BTHF service's call-state signal: (u state, u call1, u call2, (ay) number1, (ay) number2). */
    dbus_bus_add_match(c,
                       "type='signal',interface='com.jci.bthf',member='CallStatus'",
                       NULL);
    dbus_bus_add_match(c,
                       "type='signal',sender='org.freedesktop.DBus',interface='org.freedesktop.DBus',"
                       "member='NameOwnerChanged',arg0='com.jci.bthf'",
                       NULL);
}

/* CallStatus from the stock BTHF service: only the first three integers are read; the two call-number
   arrays are counted in the signature and never read, logged or stored. A BTHF owner change or malformed
   signal clears the call state only; BCA service state is handled by HMI/BCA loss separately. */
int bthf_message(DBusMessage *m)
{
    if (dbus_message_has_sender(m, DBUS_SERVICE_DBUS) &&
        dbus_message_is_signal(m, DBUS_INTERFACE_DBUS, "NameOwnerChanged")) {
        const char *name, *old, *next;
        if (dbus_message_get_args(m, NULL, DBUS_TYPE_STRING, &name, DBUS_TYPE_STRING, &old,
                                  DBUS_TYPE_STRING, &next, DBUS_TYPE_INVALID) &&
            !strcmp(name, "com.jci.bthf")) {
            btsniff_call_lost();
            return 1;
        }
        return 0;
    }
    if (!dbus_message_is_signal(m, "com.jci.bthf", "CallStatus"))
        return 0;
    if (dbus_message_has_signature(m, "uuu(ay)(ay)")) {
        DBusMessageIter it;
        dbus_uint32_t v[3];
        if (!dbus_message_iter_init(m, &it)) {
            btsniff_call_lost();
            return 1;
        }
        for (int i = 0; i < 3; i++) {
            if (dbus_message_iter_get_arg_type(&it) != DBUS_TYPE_UINT32) {
                btsniff_call_lost();
                return 1;
            }
            dbus_message_iter_get_basic(&it, &v[i]);
            if (i < 2)
                dbus_message_iter_next(&it);
        }
        btsniff_bthf(wpp_now_ms(), v[0], v[1], v[2]);
        return 1;
    }
    btsniff_call_lost();
    note("bthf_call_bad_signal");
    return 1;
}

static int bus_owner(DBusConnection *c, const char *svc, char owner[256])
{
    const char *name;
    owner[0] = 0;
    DBusMessage *m = dbus_message_new_method_call(DBUS_SERVICE_DBUS, DBUS_PATH_DBUS,
                                                  DBUS_INTERFACE_DBUS, "GetNameOwner");
    if (!m)
        return 0;
    dbus_message_append_args(m, DBUS_TYPE_STRING, &svc, DBUS_TYPE_INVALID);
    DBusMessage *r = bus_call(c, m);
    if (r && dbus_message_get_args(r, NULL, DBUS_TYPE_STRING, &name, DBUS_TYPE_INVALID) &&
        name[0] == ':' && strlen(name) < 256)
        strcpy(owner, name);
    if (r)
        dbus_message_unref(r);
    return owner[0] != 0;
}

int bca_owner(DBusConnection *c, char owner[256])
{
    return bus_owner(c, BCA, owner);
}

/* StreamingPlayerStatus(u player, u reason) from com.jci.btmusic's owner: 1 stopped, 2 playing, 3 paused
   (car logs: AVRCP play status + 1). The owner is asked again only when another sender speaks. */
static char music_owner[256];
int btmusic_message(DBusConnection *c, DBusMessage *m)
{
    dbus_uint32_t player, reason;
    if (!dbus_message_is_signal(m, BTMUSIC, "StreamingPlayerStatus") ||
        !dbus_message_has_path(m, "/com/jci/btmusic"))
        return 0;
    if (dbus_message_has_signature(m, "uu") &&
        (dbus_message_has_sender(m, music_owner) ||
         (bus_owner(c, BTMUSIC, music_owner) && dbus_message_has_sender(m, music_owner))) &&
        dbus_message_get_args(m, NULL, DBUS_TYPE_UINT32, &player, DBUS_TYPE_UINT32, &reason, DBUS_TYPE_INVALID))
        a2dp_player(player);
    return 1;
}

/* Confirm NMS returned (success, idle) for wlan0 on the stock service bus.
   The normal AP preflight repeats its ownership checks before mutation. */
int nms_radio_idle(void)
{
    DBusConnection *c = bus_open(setting("WAA_SERVICE_BUS", "unix:path=/tmp/dbus_service_socket"));
    if (!c)
        return 0;
    char owner[256];
    int idle = 0;
    if (bus_owner(c, "com.jci.blm_nms", owner)) {
        DBusMessage *m = dbus_message_new_method_call(owner, "/com/jci/blm_nms", "com.jci.blm_nms",
                                                      "WIFI_GetMode");
        dbus_int32_t iface = 100, rc, mode;
        if (m && dbus_message_append_args(m, DBUS_TYPE_INT32, &iface, DBUS_TYPE_INVALID)) {
            DBusMessage *r = bus_call(c, m);
            idle = r && dbus_message_has_sender(r, owner) && dbus_message_has_signature(r, "ii") &&
                   dbus_message_get_args(r, NULL, DBUS_TYPE_INT32, &rc, DBUS_TYPE_INT32, &mode,
                                         DBUS_TYPE_INVALID) && !rc && !mode;
            if (r)
                dbus_message_unref(r);
        } else if (m)
            dbus_message_unref(m);
    }
    bus_close(c);
    return idle;
}

/* What BCA last showed: the Handsfree tuple and the service-16 rows. */
static dbus_int32_t last[4];
static int handsfree_seen;
static unsigned tried16;
static long last16 = -1;
static struct { dbus_uint32_t v[4]; } seen[24]; /* the latest row of each service */
static unsigned used;

/* After an HMI disconnect or BCA owner change the change-only caches must not hide identical rows
   from a new owner/bus. */
void hmi_state_reset(void)
{
    memset(last, 0, sizeof last);
    handsfree_seen = 0;
    tried16 = 0;
    last16 = -1;
    memset(seen, 0, sizeof seen);
    used = 0;
    music_owner[0] = 0;
}

/* Keep the readiness sample, activation queries and signals on one baseline. */
void bca_handsfree_row(const dbus_int32_t v[4], int query, int baseline)
{
    if (!baseline && !memcmp(last, v, sizeof last))
        return;
    handsfree_seen = 1;
    memcpy(last, v, sizeof last);
    if (v[0] == 1) {
        bca_state(1, (unsigned)v[1]);
        note("bca service=1 status=%u device=%u result=%u source=%s", (unsigned)v[1],
             (unsigned)v[2], (unsigned)v[3], query ? "query" : "signal");
    } else
        note("bca service=1 status=unknown reason=%s source=query",
             v[0] < 0 ? "query-failed" : "service-absent");
}

/* Every service's status, change-only: "never dialed", "dial failed" and
   "phone not on Bluetooth at all" must look different (opus-b F3). */
static int aa_drops(const dbus_uint32_t v[4])
{
    return (v[0] == 4 || v[0] == 6) && v[1] == 3;
}
void bca_aa_drop_connected(void)
{
    for (unsigned i = 0; i < used; i++)
        if (aa_drops(seen[i].v))
            bca_aa_drop(seen[i].v[0], seen[i].v[2]);
}
static void status_row(const dbus_uint32_t v[4], int query)
{
    unsigned i;
    for (i = 0; i < used && seen[i].v[0] != v[0]; i++) {}
    if (i < used && !memcmp(seen[i].v, v, sizeof seen[i].v))
        return;
    if (i == used && used < sizeof seen / sizeof *seen)
        used++;
    if (i < used)
        memcpy(seen[i].v, v, sizeof seen[i].v);
    bca_state(v[0], v[1]);
    note("bca service=%u status=%u device=%u result=%u source=%s", (unsigned)v[0], (unsigned)v[1],
         (unsigned)v[2], (unsigned)v[3], query ? "query" : "signal");
    if (aa_drops(v))
        bca_aa_drop(v[0], v[2]);
    if (v[0] == 2)
        a2dp_row(v[1], v[2]);
    if (v[0] == WAA_SERVICE_ID) {
        int idle = !v[2] && (v[1] == 0 || v[1] == 6) && (v[3] == 0 || v[3] == 103);
        tried16 += !idle;
        last16 = v[1];
        if (query && idle)
            note("bca_idle service=%u status=%u device=0", (unsigned)v[0], (unsigned)v[1]);
    }
}

/* The no-dial row says what BCA did show (adv5 opus-b (b)): the
   service-16 rows that are not the idle shape, the last row's status, the
   Handsfree state and device; so "no dial" cannot contradict the rows
   around it. Before any dial the car shows "bca16_tried=0 last16=6": the
   first idle query writes one row, service 16 status 6 device 0, once our
   service is in BCA's table (the wireless build registers it at boot); the
   host fixture BCA answers "service absent" (0,6) instead, hence "none"
   in rehearsals (adv6 fable-b (c) / opus-b). Query and signal rows both
   count, change-only like the rows themselves.
   Two shapes share status 6 and device 0 (stock BCA, adv6c): never tried
   in this boot has result 103 (BCA's start event resets every row to 6 and
   103; 0 only before that, from the zeroed table), and a failed connect
   has the failure code (104) that BCA stores whether or not it signals.
   Idle is therefore device 0, status 0/6 and result 0/103; any other row
   says the phone tried. */
void bca_seen(char *out, size_t cap)
{
    char hf[40] = "unknown", s16[24] = "none";
    if (handsfree_seen && last[0] == 1)
        snprintf(hf, sizeof hf, "%u/%u", (unsigned)last[1], (unsigned)last[2]);
    else if (handsfree_seen)
        snprintf(hf, sizeof hf, "%s", last[0] < 0 ? "query-failed" : "service-absent");
    if (last16 >= 0)
        snprintf(s16, sizeof s16, "%ld", last16);
    snprintf(out, cap, "bca16_tried=%u last16=%s handsfree=%s", tried16, s16, hf);
}

/* The validated signature fixes the iterator types, including the terminalPath struct. */
static int decode(DBusMessage *m, int query, struct bca_event *e)
{
    if (!dbus_message_has_signature(m, query ? "(iiii(ay))" : "uuuu(ay)"))
        return -1;
    DBusMessageIter top, it, st, arr;
    dbus_message_iter_init(m, &top);
    if (query)
        dbus_message_iter_recurse(&top, &it);
    else
        it = top;
    dbus_uint32_t v[4];
    for (int i = 0; i < 4; i++) {
        dbus_message_iter_get_basic(&it, &v[i]);
        dbus_message_iter_next(&it);
    }
    if (v[0] == 1) {
        bca_handsfree_row((const dbus_int32_t *)v, query, 0);
        if (!query)
            activation_handsfree_signal((const dbus_int32_t *)v);
    } else
        status_row(v, query);
    if (v[0] != WAA_SERVICE_ID)
        return 0;
    dbus_message_iter_recurse(&it, &st);
    dbus_message_iter_recurse(&st, &arr);
    unsigned char *bytes;
    int len;
    dbus_message_iter_get_fixed_array(&arr, &bytes, &len);
    if (len < 0 || (size_t)len >= sizeof e->path)
        return -1;
    if (len)
        memcpy(e->path, bytes, (size_t)len);
    e->path[len] = 0;
    e->status = v[1];
    e->device = v[2];
    e->result = v[3];
    return 1;
}

int bca_message(DBusMessage *m, const char *owner, struct bca_event *e)
{
    if (dbus_message_has_sender(m, DBUS_SERVICE_DBUS) &&
        dbus_message_is_signal(m, DBUS_INTERFACE_DBUS, "NameOwnerChanged")) {
        const char *name, *old, *next;
        if (dbus_message_get_args(m, NULL, DBUS_TYPE_STRING, &name, DBUS_TYPE_STRING, &old,
                                  DBUS_TYPE_STRING, &next, DBUS_TYPE_INVALID) &&
            !strcmp(name, BCA))
            return -1;
    }
    if (!*owner || !dbus_message_has_sender(m, owner) || !dbus_message_has_path(m, BCA_PATH) ||
        !dbus_message_is_signal(m, BCA, "ConnectionStatusResp"))
        return 0;
    int rc = decode(m, 0, e);
    if (rc < 0)
        note("bca_bad_signal");
    return rc > 0;
}

int bca_query(DBusConnection *c, const char *owner, struct bca_event *e)
{
    DBusMessage *m = dbus_message_new_method_call(owner, BCA_PATH, BCA, "QueryConnectStatus");
    if (!m)
        return -1;
    dbus_uint32_t id = WAA_SERVICE_ID;
    dbus_message_append_args(m, DBUS_TYPE_UINT32, &id, DBUS_TYPE_INVALID);
    DBusError err = DBUS_ERROR_INIT;
    dbus_message_set_auto_start(m, FALSE);
    DBusMessage *r = dbus_connection_send_with_reply_and_block(c, m, 500, &err);
    dbus_message_unref(m);
    int rc = r && dbus_message_has_sender(r, owner) ? decode(r, 1, e) : -1;
    static char last[128];
    const char *why = err.name  ? err.name
                      : rc < 0  ? "invalid-reply"
                      : rc == 0 ? "service-absent"
                                : "";
    if (strcmp(why, last)) {
        snprintf(last, sizeof last, "%.127s", why);
        if (last[0])
            note("bca_query_failed reason=%s", last);
    }
    dbus_error_free(&err);
    if (r)
        dbus_message_unref(r);
    return rc;
}
