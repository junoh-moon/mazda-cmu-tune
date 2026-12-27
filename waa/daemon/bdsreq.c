/* One stock BDS ReqSniff request on the service bus: com.jci.bds SendCommand(u(ay)).
   opcode 27, payload (27, 12, on) as the stock libjcibdsdbusclient message showed under qemu
   (astra 2026-12-24 busreal/busvm). Auto-start stays off: only the service already running answers.
   The caller's guard runs after the bus is open (authentication may take seconds) and immediately
   before the one message send. bds_req_sent_at() gives the monotonic send time so the caller's mode
   confirmation clock starts after a slow bus open. A timeout after sending is reported as unknown so
   the caller never resends a command that may already have reached the controller. */
#define _GNU_SOURCE
#include "daemon.h"
#include <string.h>

static long long last_sent_at;

long long bds_req_sent_at(void)
{
    return last_sent_at;
}

static int service_bus_pending(DBusConnection *c)
{
    return dbus_connection_get_dispatch_status(c) == DBUS_DISPATCH_DATA_REMAINS ||
           dbus_connection_has_messages_to_send(c);
}

int bds_req_sniff(int on, int (*guard)(void *), void *ctx)
{
    DBusConnection *c = bus_open(setting("WAA_SERVICE_BUS", "unix:path=/tmp/dbus_service_socket"));
    if (!c)
        return BDS_SNIFF_NOT_SENT;
    if (!dbus_connection_get_is_connected(c) || service_bus_pending(c) || !guard || !guard(ctx) ||
        !dbus_connection_get_is_connected(c) || service_bus_pending(c)) {
        bus_close(c);
        return BDS_SNIFF_NOT_SENT;
    }
    DBusMessage *m = dbus_message_new_method_call("com.jci.bds", "/com/jci/bds", "com.jci.bds", "SendCommand");
    if (!m) {
        bus_close(c);
        return BDS_SNIFF_NOT_SENT;
    }
    dbus_message_set_auto_start(m, FALSE);
    DBusMessageIter it, st, arr;
    dbus_uint32_t opcode = 27;
    unsigned char payload[12] = {27, 0, 0, 0, 12, 0, 0, 0, (unsigned char)(on ? 1 : 0), 0, 0, 0};
    dbus_message_iter_init_append(m, &it);
    int ok = dbus_message_iter_append_basic(&it, DBUS_TYPE_UINT32, &opcode) &&
             dbus_message_iter_open_container(&it, DBUS_TYPE_STRUCT, NULL, &st) &&
             dbus_message_iter_open_container(&st, DBUS_TYPE_ARRAY, "y", &arr);
    for (unsigned i = 0; ok && i < sizeof payload; i++)
        ok = dbus_message_iter_append_basic(&arr, DBUS_TYPE_BYTE, &payload[i]);
    ok = ok && dbus_message_iter_close_container(&st, &arr) && dbus_message_iter_close_container(&it, &st);
    if (!ok) {
        dbus_message_unref(m);
        bus_close(c);
        return BDS_SNIFF_NOT_SENT;
    }
    DBusError err = DBUS_ERROR_INIT;
    last_sent_at = wpp_now_ms();
    DBusMessage *r = dbus_connection_send_with_reply_and_block(c, m, 500, &err);
    dbus_message_unref(m);
    int rc = BDS_SNIFF_UNKNOWN; /* the send was attempted: only an error proving non-delivery is NOT_SENT */
    if (r && dbus_message_get_type(r) == DBUS_MESSAGE_TYPE_METHOD_RETURN)
        rc = BDS_SNIFF_REPLIED;
    else if (r)
        rc = BDS_SNIFF_NOT_SENT; /* an error reply from the bus/service before controller delivery */
    else if (err.name && (!strcmp(err.name, DBUS_ERROR_SERVICE_UNKNOWN) || !strcmp(err.name, DBUS_ERROR_NAME_HAS_NO_OWNER) ||
                          !strcmp(err.name, DBUS_ERROR_UNKNOWN_METHOD) || !strcmp(err.name, DBUS_ERROR_INVALID_ARGS) ||
                          !strcmp(err.name, DBUS_ERROR_ACCESS_DENIED) || !strcmp(err.name, DBUS_ERROR_NOT_SUPPORTED)))
        rc = BDS_SNIFF_NOT_SENT;
    if (r)
        dbus_message_unref(r);
    dbus_error_free(&err);
    bus_close(c);
    return rc;
}
