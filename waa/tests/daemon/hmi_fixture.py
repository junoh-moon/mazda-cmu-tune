"""Private HMI bus with per-profile device handles and a pairing-result observer."""
import os
import sys
import time

import dbus
import dbus.service
from dbus.mainloop.glib import DBusGMainLoop
from gi.repository import GLib

DBusGMainLoop(set_as_default=True)
bus = dbus.bus.BusConnection(sys.argv[1])
bca = "com.jci.bca"
aapa = "com.jci.aapa"
profiles = {1: (3, 7, 100, "")}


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


class Receiver(dbus.service.Object):
    @dbus.service.method(aapa, in_signature="b", out_signature="")
    def BTPairingResult(self, paired):
        print("pairing", int(paired), flush=True)


def issue(line):
    if line == "handsfree-count":
        print(adapter.handsfree_queries, flush=True)
        return
    if line == "disconnects":
        print("disconnects", *adapter.disconnects, flush=True)
        adapter.disconnects.clear()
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
receiver = Receiver(dbus.service.BusName(aapa, bus), "/com/jci/aapa")
loop = GLib.MainLoop()
GLib.io_add_watch(sys.stdin, GLib.IO_IN | GLib.IO_HUP, command)
print("ready hmi", flush=True)
loop.run()
