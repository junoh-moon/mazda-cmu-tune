"""Stand-in for the stock BCA on the joined gate's private HMI bus (com.jci.bca, /com/jci/bca).

Same stdin/stdout protocol as aa-dr/tests/collector/fake_bca.c, which the joined gate used before, plus
the device handle in QueryConnectStatus replies: the daemon's activation fallback (adv1 B11) requires the
stock Handsfree service (profile 1) to report the offered phone's btDeviceId, and fake_bca always answers 0.
Replies follow the stock BCA (adv2 fable-b N1, BCA_getServiceConnectStatus 0x73344 and the 2026-11-15 car
log): the service row is returned as stored, with the connection state remapped (3 stays 3, anything else
becomes 6); the result field holds the stack event's status, 100 for a connected service and 104 for a
failed one, never 0; a service missing from BCA's table answers id 0, state 6.
stdin, one command per line:
  state <svc> <connStatus> <btDeviceId> <status> <path|->   QueryConnectStatus(svc) reply
  signal <svc> <connStatus> <btDeviceId> <status> <path|->  ConnectionStatusResp signal
  hold <svc> <ms> [<ms> ...]                               hold the next replies for <svc> that long each
                                                           (a responsive but slow BCA; the row is sampled at entry)
stdout: "ready <unique-name>", then per method call "query <svc> @<entry ms> reply=<id>,<state>,<device>,<result>
at=<reply ms>" (the exact fields returned, sampled at entry and sent at the reply time, so a gate can judge the
answer independently of the caller's own log), and per `state` command "state <svc> @<ms> <connStatus> <device>
<status>" once the new row is in force. Times are CLOCK_MONOTONIC ms.
Usage: /usr/bin/python3 bca_fixture.py <bus-address>"""
import os
import sys
import time

import dbus
import dbus.service
from dbus.mainloop.glib import DBusGMainLoop
from gi.repository import GLib

DBusGMainLoop(set_as_default=True)
bus = dbus.bus.BusConnection(sys.argv[1])
BCA = "com.jci.bca"
replies = {}
holds = {}  # svc -> reply hold times (ms) for the next queries


def path_bytes(path):
    """A C char[] with its NUL, as the stock BCA sends it (fake_bca does the same)."""
    return dbus.Array([dbus.Byte(b) for b in (path.encode() + b"\0" if path else b"")], signature="y")


class Bca(dbus.service.Object):
    @dbus.service.method(BCA, in_signature="u", out_signature="(iiii(ay))")
    def QueryConnectStatus(self, svc):
        at = time.monotonic_ns() // 1000000
        if int(svc) not in replies:
            row = (0, 6, 0, 0, "")
        else:
            cs, dev, st, path = replies[int(svc)]
            row = (int(svc), 3 if cs == 3 else 6, dev, st, path)
        if holds.get(int(svc)):
            time.sleep(holds[int(svc)].pop(0) / 1000)
        done = time.monotonic_ns() // 1000000
        print(f"query {int(svc)} @{at} reply={row[0]},{row[1]},{row[2]},{row[3]} at={done}", flush=True)
        return (dbus.Int32(row[0]), dbus.Int32(row[1]), dbus.Int32(row[2]), dbus.Int32(row[3]), (path_bytes(row[4]),))

    @dbus.service.signal(BCA, signature="uuuu(ay)")
    def ConnectionStatusResp(self, svc, cs, dev, st, path):
        pass


def command(line):
    if line.startswith("hold "):
        _, svc, *ms = line.split()
        holds[int(svc)] = [int(x) for x in ms]
        return
    op, svc, cs, dev, st, path = line.split()
    path = "" if path == "-" else path
    if op == "state":
        replies[int(svc)] = (int(cs), int(dev), int(st), path)
        print(f"state {int(svc)} @{time.monotonic_ns() // 1000000} {cs} {dev} {st}", flush=True)
    elif op == "signal":
        obj.ConnectionStatusResp(dbus.UInt32(int(svc)), dbus.UInt32(int(cs)), dbus.UInt32(int(dev)),
                                 dbus.UInt32(int(st)), (path_bytes(path),))


pending = bytearray()


def readable(source, condition):
    chunk = os.read(sys.stdin.fileno(), 4096)
    if not chunk:
        loop.quit()
        return False
    pending.extend(chunk)
    while b"\n" in pending:
        cut = pending.index(b"\n")
        line = pending[:cut].decode().strip()
        del pending[:cut + 1]
        if line == "quit":
            loop.quit()
            return False
        if line:
            command(line)
    return True


name = dbus.service.BusName(BCA, bus)
obj = Bca(bus, "/com/jci/bca")
print(f"ready {bus.get_unique_name()}", flush=True)
GLib.io_add_watch(sys.stdin.fileno(), GLib.IO_IN | GLib.IO_HUP, readable)
loop = GLib.MainLoop()
loop.run()
