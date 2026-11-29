#!/usr/bin/env python3
"""Stand-in for waa-daemon's two helper modes ap.sh calls (WAA_GUARD).

--ap-guard: the arguments the real guard takes (guard.c ap_guard); exits 0
once "stop" appears, 1 (as a guard release) when the test asks for it.
--ch-switch-probe: the arguments and the one result line of chsw.c
(ch_switch_probe / chsw_format; tests/daemon/chsw_test.c pins that line, tests/hostapd_csa.py runs
the real one against the car's hostapd).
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
# chsw.c ch_switch_probe: IFNAME FREQ COUNT CONTROL PEER|- ADDR:PORT|-, one line (chsw_format and the
# measurements; tests/daemon/chsw_test.c pins the sequence, tests/hostapd_csa.py runs it for real).
run = Path(os.environ["WAA_AP_RUN"])
assert len(args) == 7 and args[1] == "wlan0" and args[2] in ("2412", "2437") and args[3] == "5", args
assert args[4] == str(run / "control/wlan0") and args[6] == "192.168.53.1:5288", args
assert args[5] == "-" or args[5].startswith("192.168.53."), args
# ap.sh spent the try and told the guard before anything changes
assert (run / "chsw.done").exists() and (run / "chsw.freq").read_text() == args[2] + "\n", args
step = (d / "chsw").read_text().strip() if (d / "chsw").exists() else "follows"
done = "setup=0 set=1 update=1 sent=1 req=0 req_ms=40"
if step in ("hang", "block"):
    # Fake busybox only execs, so it needs a self-killing sender. With the
    # stock applet, the sender stays blocked past the timeout.
    time.sleep(6 if step == "hang" else 30)
    os.kill(os.getpid(), 9)
elif step == "garbage":
    print("chsw setup=0 req=zero!")
elif step == "short":
    print("chsw setup=0 set=1")
elif step == "not-sent":  # no nl80211 family: nothing changed, nothing sent
    print("chsw setup=2 set=-2 update=-2 sent=0 req=-1 req_ms=-1 event=0 event_ms=-1 event_freq=0 clear=-2 ht=-1 "
          "hostapd_freq=0 sta_events=- ping_gap_ms=- ping_lost=- tcp0=- tcp1=-")
elif step == "set-fails":  # hostapd refused the element: beacon restored, no request
    print("chsw setup=0 set=0 update=-2 sent=0 req=-1 req_ms=-1 event=0 event_ms=-1 event_freq=0 clear=1 ht=-1 "
          "hostapd_freq=0 sta_events=0/0 ping_gap_ms=520 ping_lost=0/27 tcp0=1/0/0/12/0 tcp1=1/0/0/8/0")
elif step == "refused":  # EBUSY: a switch already pending; the element out at once
    print(f"chsw {done} event=0 event_ms=-1 event_freq=0 clear=1 ht=-1 hostapd_freq=0 sta_events=0/0 "
          "ping_gap_ms=40 ping_lost=0/30 tcp0=1/0/0/12/0 tcp1=1/0/0/30/0".replace("req=0 ", "req=16 "))
elif step == "no-event":  # the firmware never completes: the element stays, nothing more sent
    time.sleep(0.3)
    print(f"chsw {done} event=0 event_ms=-1 event_freq=0 clear=-2 ht=-1 hostapd_freq=0 sta_events=0/0 "
          "ping_gap_ms=2250 ping_lost=110/138 tcp0=1/0/0/12/0 tcp1=1/1/1/2240/1")
elif step == "no-session":  # no projection: the receiver's connection is not there
    (d / "freq").write_text(args[2])
    print(f"chsw {done} event=1 event_ms=620 event_freq={args[2]} clear=1 ht=1 hostapd_freq={args[2]} "
          "sta_events=0/0 ping_gap_ms=- ping_lost=- tcp0=- tcp1=-")
else:  # follows / drops: the switch completes; the phone answers on the new channel or not
    (d / "freq").write_text(args[2])
    if step == "drops":
        print(f"chsw {done} event=1 event_ms=620 event_freq={args[2]} clear=1 ht=1 hostapd_freq={args[2]} "
              "sta_events=1/0 ping_gap_ms=2620 ping_lost=106/131 tcp0=1/0/0/12/0 tcp1=1/2/2/2610/2")
    else:
        print(f"chsw {done} event=1 event_ms=620 event_freq={args[2]} clear=1 ht=1 hostapd_freq={args[2]} "
              "sta_events=0/0 ping_gap_ms=180 ping_lost=0/131 tcp0=1/0/0/12/0 tcp1=1/0/0/40/0")
