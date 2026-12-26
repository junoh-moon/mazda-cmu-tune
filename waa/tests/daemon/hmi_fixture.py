"""Private HMI bus with per-profile device handles and a pairing-result observer."""
import os
import sys
import time

import dbus
import dbus.lowlevel
import dbus.service
from dbus.mainloop.glib import DBusGMainLoop
from gi.repository import GLib

DBusGMainLoop(set_as_default=True)
bus = dbus.bus.BusConnection(sys.argv[1])
bca = "com.jci.bca"
aapa = "com.jci.aapa"
profiles = {1: (3, 7, 100, "")}
if "--hf-idle" in sys.argv:
    profiles[1] = (6, 0, 103, "")


class BCA(dbus.service.Object):
    handsfree_queries = 0
    disconnects = []  # DisconnectRequest calls, read (and cleared) with the "disconnects" command

    @dbus.service.method(bca, in_signature="u", out_signature="(iiii(ay))")
    def QueryConnectStatus(self, service):
        if service == 1:
            self.handsfree_queries += 1
        if service == 1 and "--slow-handsfree" in sys.argv:
            print("handsfree-query", flush=True)
            time.sleep(.35)
        if service not in profiles:
            return (0, 6, 0, 0, (b"",))
        status, device, result, path = profiles[service]
        return (service, status, device, result, (path.encode() + (b"\0" if path else b""),))

    @dbus.service.method(bca, in_signature="uu", out_signature="i")
    def DisconnectRequest(self, service, device):
        self.disconnects.append(f"{int(service)}/{int(device)}")
        return 0

    @dbus.service.signal(bca, signature="uuuu(ay)")
    def ConnectionStatusResp(self, service, status, device, result, path):
        pass


class BtMusic(dbus.service.Object):
    """The stock jciBTMUSIC's player status broadcast (svcjcibtmusic.so: JCIDBUS_signal_create at 0xaa20 on
    /com/jci/btmusic, interface com.jci.btmusic, two ui32 parameters 0xaa5c/0xaa84, no destination from its one
    caller 0x1c01c, on the HMI connection it opens at 0x1a624). Values on the car (upload 72326711): 3 at
    46.682 s (paused), 2 at 79.145 s (A2DP stream playing), 3 at 87.233 s; reason 0 in all 303 seen."""
    @dbus.service.signal("com.jci.btmusic", signature="uu")
    def StreamingPlayerStatus(self, status, reason):
        pass


class Bthf(dbus.service.Object):
    """The stock com.jci.bthf CallStatus signal (svcjcibthf.so introspection); numbers are dummy strings
    to prove the daemon never copies or logs them."""
    @dbus.service.signal("com.jci.bthf", signature="uuu(ay)(ay)")
    def CallStatus(self, state, call1, call2, number1, number2):
        pass


def spoof(status):
    """The same signal from a connection that does not own com.jci.btmusic: broadcast and sent to each peer."""
    other = dbus.bus.BusConnection(sys.argv[1])
    targets = [None] + [n for n in bus.list_names() if n.startswith(":") and n != other.get_unique_name()]
    for target in targets:
        m = dbus.lowlevel.SignalMessage("/com/jci/btmusic", "com.jci.btmusic", "StreamingPlayerStatus")
        if target:
            m.set_destination(target)
        m.append(dbus.UInt32(status), dbus.UInt32(0), signature="uu")
        other.send_message(m)
    other.flush()
    other.close()


class Receiver(dbus.service.Object):
    @dbus.service.method(aapa, in_signature="b", out_signature="")
    def BTPairingResult(self, paired):
        print("pairing", int(paired), flush=True)


def sync(conn):
    """A round trip through the bus daemon: what this connection sent is on its way to every receiver before
    whatever the other connection sends next (the bus daemon handles one connection's messages in order)."""
    conn.call_blocking("org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "GetId", "", [])


def issue(line):
    if line == "handsfree-count":
        print(adapter.handsfree_queries, flush=True)
        return
    if line == "disconnects":
        print("disconnects", *adapter.disconnects, flush=True)
        adapter.disconnects.clear()
        return
    if line.startswith("btmusic "):
        music.StreamingPlayerStatus(dbus.UInt32(int(line.split()[1])), dbus.UInt32(0))
        sync(music_bus)
        return
    if line.startswith("btmusic-spoof "):
        spoof(int(line.split()[1]))
        return
    if line.startswith("bthf "):
        args = list(map(int, line.split()[1:4]))
        bthf.CallStatus(dbus.UInt32(args[0]), dbus.UInt32(args[1]), dbus.UInt32(args[2]),
                        (dbus.ByteArray(b"SECRET-CALL-1"),), (dbus.ByteArray(b"SECRET-CALL-2"),))
        sync(bus)
        return
    if line == "barrier":
        print("barrier", flush=True)
        return
    op, svc, status, device, result, path = line.split()
    args = list(map(int, (svc, status, device, result)))
    path = "" if path == "-" else path
    if op == "state":
        profiles[args[0]] = (*args[1:], path)
    else:
        adapter.ConnectionStatusResp(*args, (path.encode() + (b"\0" if path else b""),))
        sync(bus)


pending = bytearray()


def command(source, condition):
    chunk = os.read(sys.stdin.fileno(), 4096)
    if not chunk:
        loop.quit()
        return False
    pending.extend(chunk)
    while b"\n" in pending:
        cut = pending.index(b"\n")
        issue(pending[:cut].decode())
        del pending[:cut + 1]
    return True


adapter = BCA(dbus.service.BusName(bca, bus), "/com/jci/bca")
# Its own connection, as on the car (another process than BCA): the daemon must ask for this name's owner.
music_bus = dbus.bus.BusConnection(sys.argv[1])
music = BtMusic(dbus.service.BusName("com.jci.btmusic", music_bus), "/com/jci/btmusic")
bthf = Bthf(dbus.service.BusName("com.jci.bthf", bus), "/com/jci/bthf")
receiver = Receiver(dbus.service.BusName(aapa, bus), "/com/jci/aapa")
loop = GLib.MainLoop()
GLib.io_add_watch(sys.stdin, GLib.IO_IN | GLib.IO_HUP, command)
print("ready hmi", flush=True)
loop.run()
