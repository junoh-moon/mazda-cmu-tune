/* The stock BDS ReqSniff wire message built by daemon/bdsreq.c, with libdbus connection calls wrapped.
   The expected signature u(ay) and the twelve bytes (27, 12, value) are the stock libjcibdsdbusclient
   message captured under qemu (astra 2026-12-24 busreal.log, busvm.log). */
#define _GNU_SOURCE
#include "../../daemon/daemon.h"
#include <stdio.h>
#include <string.h>

static int passed, failed;
#define CHECK(name, cond) do { if (cond) { passed++; printf("ok   %s\n", name); } \
    else { failed++; printf("FAIL %s (line %d)\n", name, __LINE__); } } while (0)

static int bus_open_ok = 1, connected = 1, reply_mode = 1, guard_result = 1, pending_in, pending_out;
static int guard_calls, send_calls, bad, bus_was_open;
static unsigned want_value;
static int64_t now_ms = 1000;
const char *setting(const char *name, const char *fallback) { (void)name; return fallback; }
int64_t wpp_now_ms(void) { return now_ms; }

DBusConnection *__wrap_bus_open(const char *address)
{
    CHECK("service bus address is the stock socket", !strcmp(address, "unix:path=/tmp/dbus_service_socket"));
    if (!bus_open_ok)
        return NULL;
    bus_was_open = 1;
    return (DBusConnection *)1;
}
void __wrap_bus_close(DBusConnection *c) { if (c != (DBusConnection *)1) bad++; }
int __wrap_dbus_connection_get_is_connected(DBusConnection *c)
{
    if (c != (DBusConnection *)1)
        bad++;
    return connected;
}
DBusDispatchStatus __wrap_dbus_connection_get_dispatch_status(DBusConnection *c)
{
    if (c != (DBusConnection *)1)
        bad++;
    return pending_in ? DBUS_DISPATCH_DATA_REMAINS : DBUS_DISPATCH_COMPLETE;
}
dbus_bool_t __wrap_dbus_connection_has_messages_to_send(DBusConnection *c)
{
    if (c != (DBusConnection *)1)
        bad++;
    return pending_out;
}
static int guard(void *ctx)
{
    guard_calls++;
    if (bus_was_open != 1) /* the guard must run after the bus is open */
        bad++;
    return guard_result && (ctx == (void *)0x1234);
}
DBusMessage *__wrap_dbus_connection_send_with_reply_and_block(DBusConnection *c, DBusMessage *m, int timeout_ms,
                                                              DBusError *err)
{
    (void)c;
    (void)timeout_ms;
    send_calls++;
    if (!m) { bad++; return NULL; }
    if (strcmp(dbus_message_get_destination(m), "com.jci.bds") ||
        strcmp(dbus_message_get_path(m), "/com/jci/bds") ||
        strcmp(dbus_message_get_interface(m), "com.jci.bds") ||
        strcmp(dbus_message_get_member(m), "SendCommand") || dbus_message_get_auto_start(m))
        bad++;
    DBusMessageIter it, st, arr;
    dbus_uint32_t op = 0;
    unsigned char bytes[16] = {0};
    const unsigned char *p = NULL;
    int len = 0;
    if (!dbus_message_iter_init(m, &it) || dbus_message_iter_get_arg_type(&it) != DBUS_TYPE_UINT32) {
        bad++;
        return NULL;
    }
    dbus_message_iter_get_basic(&it, &op);
    if (op != 27 || !dbus_message_iter_next(&it) || dbus_message_iter_get_arg_type(&it) != DBUS_TYPE_STRUCT) {
        bad++;
        return NULL;
    }
    dbus_message_iter_recurse(&it, &st);
    if (dbus_message_iter_get_arg_type(&st) != DBUS_TYPE_ARRAY) {
        bad++;
        return NULL;
    }
    dbus_message_iter_recurse(&st, &arr);
    dbus_message_iter_get_fixed_array(&arr, &p, &len);
    if (!p || len != 12) {
        bad++;
        return NULL;
    }
    memcpy(bytes, p, 12);
    if (bytes[0] != 27 || bytes[4] != 12 || bytes[8] != want_value || bytes[1] || bytes[2] || bytes[3] ||
        bytes[5] || bytes[6] || bytes[7] || bytes[9] || bytes[10] || bytes[11])
        bad++;
    DBusMessage *r = NULL;
    if (reply_mode == 1)
        r = dbus_message_new(DBUS_MESSAGE_TYPE_METHOD_RETURN);
    else if (reply_mode == 2)
        dbus_set_error(err, DBUS_ERROR_NO_REPLY, "timeout");
    else if (reply_mode == 3)
        dbus_set_error(err, DBUS_ERROR_SERVICE_UNKNOWN, "not running");
    return r;
}

static void reset(void)
{
    bus_open_ok = connected = 1;
    reply_mode = 1;
    guard_result = 1;
    pending_in = pending_out = 0;
    guard_calls = send_calls = bad = bus_was_open = 0;
    want_value = 1;
}

int main(void)
{
    void *ctx = (void *)0x1234;
    CHECK("no send timestamp before the first attempt", bds_req_sent_at() == 0);
    reset();
    now_ms = 4321;
    want_value = 1;
    CHECK("on sends one request after the guard",
          bds_req_sniff(1, guard, ctx) == BDS_SNIFF_REPLIED && guard_calls == 1 && send_calls == 1 && bad == 0);
    CHECK("the attempted send time is exposed for the confirmation clock", bds_req_sent_at() == 4321);
    reset();
    want_value = 0;
    CHECK("off sends one request after the guard",
          bds_req_sniff(0, guard, ctx) == BDS_SNIFF_REPLIED && guard_calls == 1 && send_calls == 1 && bad == 0);
    reset();
    now_ms = 5000;
    guard_result = 0;
    CHECK("a failed execution-time guard sends nothing",
          bds_req_sniff(1, guard, ctx) == BDS_SNIFF_NOT_SENT && guard_calls == 1 && send_calls == 0 && bad == 0 &&
          bds_req_sent_at() == 4321);
    reset();
    connected = 0;
    CHECK("a disconnected bus sends nothing",
          bds_req_sniff(1, guard, ctx) == BDS_SNIFF_NOT_SENT && guard_calls == 0 && send_calls == 0 && bad == 0);
    reset();
    reply_mode = 2;
    CHECK("a reply timeout is unknown after sending",
          bds_req_sniff(1, guard, ctx) == BDS_SNIFF_UNKNOWN && guard_calls == 1 && send_calls == 1 && bad == 0);
    reset();
    bus_open_ok = 0;
    CHECK("no bus is a failure without a guard or send",
          bds_req_sniff(1, guard, ctx) == BDS_SNIFF_NOT_SENT && guard_calls == 0 && send_calls == 0 && bad == 0);
    reset();
    reply_mode = 0;
    CHECK("an unknown failure after the send is UNKNOWN, not not-sent",
          bds_req_sniff(1, guard, ctx) == BDS_SNIFF_UNKNOWN && send_calls == 1 && bad == 0);
    reset();
    reply_mode = 3;
    CHECK("a service-unknown error proves non-delivery",
          bds_req_sniff(1, guard, ctx) == BDS_SNIFF_NOT_SENT && send_calls == 1 && bad == 0);
    reset();
    pending_in = 1;
    CHECK("unread service-bus input refuses the send before the guard",
          bds_req_sniff(1, guard, ctx) == BDS_SNIFF_NOT_SENT && guard_calls == 0 && send_calls == 0 && bad == 0);
    reset();
    pending_out = 1;
    CHECK("queued service-bus output refuses the send before the guard",
          bds_req_sniff(1, guard, ctx) == BDS_SNIFF_NOT_SENT && guard_calls == 0 && send_calls == 0 && bad == 0);
    printf("%d passed, %d failed\n", passed, failed);
    return failed ? 1 : 0;
}
