/* Offline kernel boundaries for the AP guard. The real Unix datagrams and the
 * guard's read-only filtering/counter handling run as the unprivileged tester. */
#define _GNU_SOURCE
#include "../../daemon/daemon.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

const char *setting(const char *name, const char *fallback)
{
    const char *s = getenv(name);
    return s && *s ? s : fallback;
}

dbus_bool_t dbus_connection_get_is_connected(DBusConnection *c)
{
    (void)c;
    return TRUE;
}

DBusConnection *bus_open(const char *address)
{
    (void)address;
    return (DBusConnection *)1;
}
void bus_close(DBusConnection *c)
{
    (void)c;
}
DBusMessage *bus_call(DBusConnection *c, DBusMessage *m)
{
    (void)c;
    if (!dbus_message_is_method_call(m, "com.jci.blm_nms", "WIFI_GetMode"))
        abort();
    dbus_message_unref(m);
    if (!access("unknown", F_OK))
        return NULL;
    DBusMessage *r = dbus_message_new(DBUS_MESSAGE_TYPE_METHOD_RETURN);
    dbus_message_set_sender(r, access("new-owner", F_OK) ? ":1.22" : ":1.8");
    dbus_int32_t zero = 0;
    dbus_message_append_args(r, DBUS_TYPE_INT32, &zero, DBUS_TYPE_INT32, &zero, DBUS_TYPE_INVALID);
    return r;
}
int ap_status(char ip[16], char mac[18], unsigned *freq, int timeout, unsigned expected_mhz)
{
    (void)timeout;
    (void)expected_mhz;
    strcpy(ip, "192.168.53.1");
    strcpy(mac, "02:10:20:30:40:50");
    *freq = 2437;
    return 0;
}
int main(int argc, char **argv)
{
    return ap_guard(argc, argv);
}

/* The real copy is in snapshot.c (tested in test_storage and the daemon
   harness); here the guard's call is observed. */
int keep_oem_archives(const char *why, const char *boot)
{
    (void)boot;
    FILE *f = fopen("archives-kept", "a");
    if (f) {
        fprintf(f, "%s\n", why);
        fclose(f);
    }
    return 0;
}
