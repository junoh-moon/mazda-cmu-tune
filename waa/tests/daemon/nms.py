#!/usr/bin/python3
"""Private-bus peer for the production AP guard's BLM method."""

import sys
import time
from pathlib import Path

import dbus.service
from dbus.mainloop.glib import DBusGMainLoop
from gi.repository import GLib

DBusGMainLoop(set_as_default=True)
bus = dbus.bus.BusConnection(sys.argv[1])
root = Path(sys.argv[2])
name = dbus.service.BusName("com.jci.blm_nms", bus=bus)


class NMS(dbus.service.Object):
    @dbus.service.method("com.jci.blm_nms", in_signature="i", out_signature="ii")
    def WIFI_GetMode(self, interface):
        assert interface == 100
        with (root / "guard-samples").open("a") as f:
            print(time.monotonic(), file=f)
        if (root / "guard-error").exists():
            raise dbus.exceptions.DBusException("fixture", name="com.jci.Error.Unknown")
        return 0, int((root / "guard-mode").read_text())


peer = NMS(bus, "/com/jci/blm_nms")
print(bus.get_unique_name(), flush=True)
GLib.MainLoop().run()
