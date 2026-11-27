#!/usr/bin/env python3
"""An AP with an externally controlled readiness edge. All effects are in the fixture."""

import fcntl
import os
import signal
import sys
import time
from pathlib import Path

run = Path(os.environ["WAA_AP_RUN"])
action = sys.argv[1]
run.mkdir(mode=0o700, exist_ok=True)  # as ap.sh: every action creates the private run directory
with (run / "calls").open("a") as f:
    print(action, file=f)
if action == "up":
    assert sys.stdin.readline().strip() and sys.stdin.readline().strip()
    signal.signal(signal.SIGTERM, lambda *_: (run / "stop").touch())
    (run / "worker").write_text(str(os.getpid()))
    # the challenger's AP-start parts the daemon passed (daemon/arm.c: b the U-APSD line, c channel 1) and the
    # channel, one a start
    arm = os.environ.get("WAA_AP_ARM", "-")
    with (run / "arms").open("a") as f:
        print(arm, file=f)
    with (run / "channels").open("a") as f:
        print(sys.argv[2], file=f)
    (run / "channel").write_text(sys.argv[2])
    if arm != "a" and (run / "abandon").exists():  # ap.sh's challenger parts fell back to OLD within the start
        (run / "channel").write_text("6")
        print(f"waa-ap: radio_arm abandoned={arm} why=exited", flush=True)
    # ap.sh starts hostapd with this file and reports ready only after ENABLED.
    channel = (run / "channel").read_text()
    enabled = "b" in arm and not (run / "abandon").exists()
    (run / "hostapd.conf").write_text(f"channel={channel}\n" + ("uapsd_advertisement_enabled=1\n" if enabled else ""))
    # as ap.sh: the supervisor holds the session lock for the radio session, including its cleanup
    lock = open(run / "session.lock", "w")
    fcntl.flock(lock, fcntl.LOCK_EX)
    if (run / "ready-on-up").exists():
        (run / "ready-on-up").replace(run / "ready")
    try:
        while not (run / "stop").exists():
            assigned = (run / "ready").exists() or (run / "assigned").exists()
            address = run / "address"
            if assigned != address.exists():
                if assigned:
                    address.touch()
                else:
                    address.unlink()
                print("waa-ap: address changed", flush=True)
            time.sleep(0.03)
        if (run / "teardown-s").exists():  # a teardown still making progress after "down" gave up
            time.sleep(float((run / "teardown-s").read_text()))
            (run / "torn-down").touch()
    finally:
        (run / "worker").unlink(missing_ok=True)
        if (run / "exiting").exists():
            os.close(1)
            os.close(2)
            time.sleep(.35)  # journal released, supervisor still exiting
elif action == "chsw":
    # ap.sh's channel-switch probe: one row on stderr; what the session was when it ran.
    # (the daemon's session marker, which finish() removes: the projection is still up)
    (run / "chsw-saw").write_text("session-up" if (run / "session").exists() else "session-ended")
    if (run / "probe-audio").exists():
        # As on the captured SAVE, the preload closes the gap inside the probe.
        gaps = Path(os.environ["WAA_AAC_DIR"]) / "gaps"
        at = int(time.monotonic() * 1000)
        previous = gaps.read_text().splitlines()[1]
        stamp = gaps.with_name("radio-stop")
        prefix = f" score={int(stamp.read_text())}/0/0/0" if stamp.exists() else ""
        gaps.write_text(f"gaps=1 pid=4242 rseq=2 closed=1 live=0/0\n{previous}\n"
                        f"2 {at} {at+1400} 1400 1 1 1 100 0 1 0 -{prefix}\n")
    if (run / "chsw-row").exists():
        print("waa-ap: " + (run / "chsw-row").read_text().strip(), file=sys.stderr, flush=True)
    assert os.environ.get("WAA_GUARD"), "the sender's path (the daemon itself) is passed to chsw"
elif action == "down":
    if (run / "down-fails").exists():  # ap.sh "down": "timed out waiting for supervisor" (once)
        (run / "down-fails").unlink()
        (run / "stop").touch()
        sys.exit(1)
    if (run / "down-delay").exists():  # ap.sh "down" waiting for a slow supervisor teardown
        time.sleep(float((run / "down-delay").read_text()))
    (run / "ready").unlink(missing_ok=True)
    if (run / "worker").exists():
        if (run / "slow-down").exists():
            time.sleep(3)
        (run / "stop").touch()
        for _ in range(100):
            if not (run / "worker").exists():
                break
            time.sleep(0.03)
    (run / "address").unlink(missing_ok=True)
    (run / "stop").unlink(missing_ok=True)
elif action == "status":
    if (run / "block-status").exists():
        (run / "delay-waitpid").write_text(str(os.getpid()))
        time.sleep(15)
    ready = (run / "ready").exists() and (run / "worker").exists()
    print("ready=" + ("yes" if ready else "no"))
    mac = (
        "02:11:22:33:44:56"
        if (run / "different-bssid").exists()
        else "02:11:22:33:44:55"
    )
    ch = int((run / "channel").read_text()) if (run / "channel").exists() else 6
    print(f"bssid={mac}\nip=192.168.53.1\nchannel={ch}\nfrequency_mhz={2407 + 5 * ch}\ndhcp=up")
    sys.exit(0 if ready else 1)
else:
    sys.exit(64)
