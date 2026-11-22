#!/usr/bin/env python3
"""Stand-in for waa-daemon's two helper modes ap.sh calls (WAA_GUARD).

--ap-guard: the arguments the real guard takes (guard.c ap_guard); exits 0
once "stop" appears, 1 (as a guard release) when the test asks for it.
--ch-switch-probe: the arguments and the one result line of chsw.c
(ch_switch_probe / chsw_format; tests/daemon/chsw_test.c pins that line).
Anything else fails loudly, so a changed call in ap.sh breaks the test.
"""
import os
import sys
import time
from pathlib import Path

d = Path(os.environ["FIXTURE"])
args = sys.argv[1:]
with (d / "calls").open("a") as out:
    print("waa-daemon", " ".join(args), file=out)
if args[:1] == ["--ap-guard"]:
    assert len(args) == 6 and args[1] == os.environ["WAA_AP_RUN"] and args[4] == "2437", args
    while not (Path(args[1]) / "stop").exists():
        if (d / "guard-release").exists():
            print("waa-ap: guard releasing AP: hostapd STATUS", file=sys.stderr)
            sys.exit(1)
        time.sleep(0.05)
    sys.exit(0)
if args[:1] != ["--ch-switch-probe"] or (d / "chsw-unknown").exists():
    sys.exit(64)  # main.c: an unknown mode (a build without the probe)
assert len(args) == 5 and args[1] == "wlan0" and args[2] in ("2412", "2437") and args[3] == "5", args
assert args[4].isdigit() and 100 <= int(args[4]) <= 2000, args
step = (d / "chsw").read_text().strip() if (d / "chsw").exists() else "follows"
if step == "hang":  # what "busybox timeout -t 2 -s KILL" leaves (the fake busybox only execs)
    time.sleep(2)
    os.kill(os.getpid(), 9)
elif step == "kernel-hang":  # killed at 2 s, but held in the kernel's request about 3 s more
    time.sleep(5)
    os.kill(os.getpid(), 9)
elif step == "other-freq":  # a command 88 for wlan0 that names another frequency (chsw.c event=2)
    print("chsw sent=1 req=0 event=2 event_ms=200 event_freq=2462")
elif step == "garbage":
    print("chsw sent=1 req=zero")
elif step == "not-sent":  # no nl80211 family: the request is never sent
    print("chsw sent=0 req=2 event=0 event_ms=-1 event_freq=0")
elif step == "refused":  # a kernel without the command
    print("chsw sent=1 req=95 event=0 event_ms=-1 event_freq=0")
elif step == "no-event":  # the firmware never reports completion
    time.sleep(int(args[4]) / 1000)
    print("chsw sent=1 req=0 event=0 event_ms=-1 event_freq=0")
else:  # follows / drops: the switch completes; the phone answers on the new channel or not
    (d / "freq").write_text(args[2])
    if step == "drops":
        (d / "phone-silent").touch()
    print(f"chsw sent=1 req=0 event=1 event_ms=530 event_freq={args[2]}")
