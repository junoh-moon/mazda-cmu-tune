"""radio_reg and radio_scan: rows once per radio start, before hostapd, that never stop or change it.

The scan is the only new radio action (channel-20261122/SYNTHESIS.md): one
"iw dev wlan0 scan" while wlan0 is up, managed and idle, bounded to 3 s. Its
row says what a channel choice among 1/6/11 WOULD pick; the AP still starts on
the requested channel. A scan that fails, times out, is aborted or hears nothing
writes "radio_scan n/a why=..." and the start goes on as before.
"""

import os
import re
import signal
import subprocess
import tempfile
from pathlib import Path
from radio_fixture import radio_fixture, wait_worker

ap = Path(__file__).resolve().parents[1] / "ap.sh"
CREDS = "AA scan\nscan-secret-1\n"


def rows_of(text):
    return [line[len("waa-ap: "):] for line in text.splitlines() if line.startswith("waa-ap: ")]


def session(d, env):
    """One "up" to ready, then "down"; the worker's rows."""
    with subprocess.Popen([ap, "up", "6", "5288"], env=env, stdin=subprocess.PIPE,
                          stderr=subprocess.PIPE, text=True) as p:
        p.stdin.write(CREDS)
        p.stdin.close()
        wait_worker(p, (d / "ap/ready").exists, "AP ready", timeout=60)
        assert "channel=6\n" in (d / "ap/hostapd.conf").read_text()
        r = subprocess.run([ap, "down"], env=env, capture_output=True, text=True, timeout=30)
        rows = p.stderr.read()
        assert p.wait(30) == 0, rows
    assert r.returncode == 0, (r.stderr, rows)
    return rows_of(rows)


def radio_rows(rows):
    """The two rows, checked to come once each, in order, before the radio starts.
    radio_reg's own time is cut off (checked here): the rest of the row is the summary."""
    names = [r.split(" ", 1)[0] for r in rows]
    assert names.count("radio_reg") == 1 and names.count("radio_scan") == 1, rows
    reg, scan = names.index("radio_reg"), names.index("radio_scan")
    start = next(i for i, r in enumerate(rows) if r.startswith("starting radio"))
    assert reg < scan < start, rows
    m = re.fullmatch(r"(radio_reg .*) ms=\d+", rows[reg])
    assert m, rows[reg]
    return m[1], rows[scan]


def times(rows):
    """The start's two durations: from the worker's first step to "starting radio" (pre_ms, the
    preflight and the rows above) and from "starting radio" to ready (start_ms)."""
    start = [r for r in rows if r.startswith("starting radio at uptime ")]
    ready = [r for r in rows if r.startswith("ready at uptime ")]
    assert len(start) == 1 and len(ready) == 1, rows
    pre = re.fullmatch(r"starting radio at uptime [0-9.]+ pre_ms=(\d+) tuned_mark=[01] refused=[01]", start[0])
    took = re.search(r" start_ms=(\d+) ", ready[0])
    assert pre and took, (start, ready)
    return int(pre[1]), int(took[1])


with tempfile.TemporaryDirectory(prefix="waa-ap-scan-") as tmp:
    d = Path(tmp)
    env = radio_fixture(d)
    env["WAA_STATE"] = str(d / "state")
    (d / "state").mkdir(mode=0o700)
    TRY = d / "state/ap-tuned-try"
    # Every durable write of a start is a dd conv=fsync (a volume commit on the car's flash):
    # this stand-in records each one in the call log, runs the real dd and keeps what it wrote
    # (flushed.<name>): what a power cut right after leaves of that file, whatever came later
    # without a flush (an unlink, a plain rewrite).
    (d / "bin/dd").write_text('#!/bin/sh\necho "dd $*" >> "$FIXTURE/calls"\n/bin/dd "$@" || exit\n'
                              'for a do case $a in of=*) cp "${a#of=}" "$FIXTURE/flushed.${a##*/}";; esac; done\n')
    (d / "bin/dd").chmod(0o755)

    def calllog():
        return (d / "calls").read_text()

    def durable(text):
        return [line for line in text.splitlines() if line.startswith("dd ") and "conv=fsync" in line]

    # The fixture's neighbours: the summary, the shadow pick, nothing identifying.
    rows = session(d, env)
    reg, scan = radio_rows(rows)
    assert reg == "radio_reg alpha2=00 ch12=passive+noibss ch13=passive+noibss", reg
    assert re.fullmatch(r"radio_scan n=9 aps=1,0,1,0,0,4,0,0,1,0,1,0,1 top=-62,-,-55,-,-,-48,-,-,-66,-,-75,-,-85 "
                        r"score=-56/-48/-67 would=11 ms=\d+", scan), scan
    text = "\n".join(rows)
    for secret in ("FIXTURE-SSID", "0a:1b:2c", "freq: 2412", "primary channel", "00:50:f2", "02 01 01"):
        assert secret not in text, (secret, text)
    calls = (d / "calls").read_text()
    assert "iw dev wlan0 scan\n" in calls and calls.index("iw dev wlan0 scan") < calls.index("\nhostapd "), calls
    # The scan's own bound: 3 s on the car's timeout applet (the fake checks the form).
    assert "busybox timeout -t 3 -s KILL iw dev wlan0 scan\n" in calls, calls
    assert (d / "kind").read_text() == "managed"

    # The time before the radio start is in the start row (pre_ms), not in start_ms: a slow scan
    # (2.5 s, inside its bound) makes pre_ms longer and leaves start_ms as it was (start_ms
    # varies by one readiness round, 1 s; counting the scan would add 2.5 s).
    pre, took = times(rows)
    (d / "scan-sleep").write_text("2.5")
    slow_rows = session(d, env)
    (d / "scan-sleep").unlink()
    slow_pre, slow_took = times(slow_rows)
    assert int(re.search(r" ms=(\d+)$", radio_rows(slow_rows)[1])[1]) >= 2500, slow_rows
    assert slow_pre - pre >= 2000 and slow_took - took < 2000, (pre, took, slow_pre, slow_took)

    # Each way the scan can fail: one n/a row, the start goes on.
    for setup, why in ((lambda: (d / "scan-fails").touch(), "exit"),
                       (lambda: (d / "scan-hangs").touch(), "timeout"),
                       (lambda: (d / "scan-output").write_text(""), "empty"),
                       (lambda: (d / "scan-output").write_text("scan aborted!\n"), "aborted")):
        setup()
        _, scan = radio_rows(session(d, env))
        assert re.fullmatch(rf"radio_scan n/a why={why} ms=\d+", scan), (why, scan)
        for f in ("scan-fails", "scan-hangs", "scan-output"):
            (d / f).unlink(missing_ok=True)

    # radio_reg's commands fail: n/a fields, the scan and the start go on.
    (d / "reg-fails").touch()
    reg, scan = radio_rows(session(d, env))
    assert reg == "radio_reg alpha2=n/a ch12=passive+noibss ch13=passive+noibss", reg
    assert scan.startswith("radio_scan n=9 "), scan
    (d / "reg-fails").unlink()

    # A stop during the scan ends the start before the radio changes (as one
    # during preflight): no address, no hostapd, the rows up to the scan. The try mark
    # written before the scan goes with the orderly stop (the worker's trap ran).
    (d / "scan-waits-stop").touch()
    (d / "scan-started").unlink(missing_ok=True)
    calls_before = len((d / "calls").read_text())
    with subprocess.Popen([ap, "up", "6", "5288"], env=env, stdin=subprocess.PIPE,
                          stderr=subprocess.PIPE, text=True) as p:
        p.stdin.write(CREDS)
        p.stdin.close()
        wait_worker(p, (d / "scan-started").exists, "the scan")
        r = subprocess.run([ap, "down"], env=env, capture_output=True, text=True, timeout=30)
        rows = rows_of(p.stderr.read())
        assert p.wait(30) == 0, rows
    assert r.returncode == 0, r.stderr
    later = (d / "calls").read_text()[calls_before:]
    assert "\nhostapd " not in later and "ip addr add" not in later, later
    assert [x.split(" ", 1)[0] for x in rows if x.startswith("radio_")] == ["radio_reg", "radio_scan"], rows
    assert not any(x.startswith("starting radio") for x in rows), rows
    assert "hostapd_config try=cleared reason=stopped" in rows and not TRY.exists(), rows
    (d / "scan-waits-stop").unlink()
    # A stop that arrives before the scan (here while radio_reg reads the phy): no scan at all.
    (d / "stop-at-phy").touch()
    calls_before = len((d / "calls").read_text())
    r = subprocess.run([ap, "up", "6", "5288"], env=env, input=CREDS, text=True, capture_output=True, timeout=60)
    assert r.returncode == 0 and "session resources released" in r.stderr, r.stderr
    later = (d / "calls").read_text()[calls_before:]
    assert "iw dev wlan0 phy" not in later and "iw phy" in later and "wlan0 scan" not in later, later
    assert [x.split(" ", 1)[0] for x in rows_of(r.stderr) if x.startswith("radio_")] == ["radio_reg"], r.stderr
    (d / "stop-at-phy").unlink()
    # The stock side takes wlan0 while the scan runs (its NMS as a station or for CarPlay, or one
    # of the networking daemons starts): preflight's checks are minutes old by then for the scan
    # window. The worker re-reads the owner facts after the scan and refuses as preflight would,
    # before it records ownership or changes networking: no address, rule or hostapd.
    for owner, refusal in (("nms", "NMS is using wlan0"),
                           ("daemon", "an AP, station or DHCP daemon already owns networking")):
        (d / "scan-takes-owner").write_text(owner)
        calls_before = len((d / "calls").read_text())
        r = subprocess.run([ap, "up", "6", "5288"], env=env, input=CREDS, text=True, capture_output=True,
                           timeout=60)
        assert r.returncode == 1 and f"waa-ap: {refusal}\n" in r.stderr, (owner, r.stderr)
        later = (d / "calls").read_text()[calls_before:]
        assert "wlan0 scan" in later, later
        for call in ("ip addr add", "iptables -A", "\nhostapd ", "\nudhcpd "):
            assert call not in "\n" + later, (owner, call, later)
        assert not (d / "ap/address.owned").exists() and not (d / "ap/station.mac").exists()
        assert not any(x.startswith("starting radio") for x in rows_of(r.stderr)), r.stderr
        (d / "scan-takes-owner").unlink()
        (d / "mode").write_text("0")
        (d / "other-daemon").unlink(missing_ok=True)
    # The scan is a measurement: it must never be the reason a start fails twice (adv14 codex), and
    # it must not cost a flash commit of its own (adv14b2 O2-O4, hy4 F5). The tuned start's try mark
    # goes to flash before radio_reg and the scan: one durable write covers the scan, the ownership
    # recheck, the address and rules and the tuned hostapd. No record of the scan's own.
    def tuned_start_in_order(writes=1):
        """A tuned start: its try mark on flash first (one durable write), then radio_reg and the
        scan. A retry that reaches ready writes the mark once more, cleared (writes=2)."""
        (d / "scan-mark-seen").unlink(missing_ok=True)
        n = len(calllog())
        rows = session(d, env)
        later = calllog()[n:]
        assert "hostapd_config profile=tuned reason=" in "\n".join(rows), rows
        assert durable(later) == [f"dd of={TRY} conv=fsync"] * writes, later
        scan_at = later.index("iw dev wlan0 scan")
        recheck_at = later.index("WIFI_GetMode", scan_at)
        assert (later.index("dd of=") < later.index("iw reg get") < scan_at < recheck_at
                < later.index("ip addr add") < later.index("\nhostapd ")), later
        assert (d / "scan-mark-seen").exists() and not TRY.exists(), rows
        return rows

    rows = tuned_start_in_order()
    assert re.fullmatch(r"radio_scan n=9 .* ms=\d+", radio_rows(rows)[1]), rows

    def plain_start(scan_row, config):
        n = len(calllog())
        rows = session(d, env)
        later = calllog()[n:]
        assert radio_rows(rows)[1] == scan_row, rows
        assert "wlan0 scan" not in later and durable(later) == [], later
        assert [r for r in rows if r.startswith("hostapd_config ")] == config, rows

    def killed_in_scan():
        """The CMU dies while the scan runs (an ignition-off, a hang): the worker's whole group is
        killed, no trap runs; the mark the start wrote before the scan stays."""
        (d / "scan-sleep").write_text("20")
        (d / "scan-started").unlink(missing_ok=True)
        p = subprocess.Popen([ap, "up", "6", "5288"], env=env, stdin=subprocess.PIPE,
                             stderr=subprocess.DEVNULL, text=True, start_new_session=True)
        p.stdin.write(CREDS)
        p.stdin.close()
        wait_worker(p, (d / "scan-started").exists, "the scan")
        os.killpg(p.pid, signal.SIGKILL)
        p.wait(10)
        (d / "scan-sleep").unlink()
        r = subprocess.run([ap, "down"], env=env, capture_output=True, text=True, timeout=30)
        assert r.returncode == 0, r.stderr

    # A death in the scan: the next start is the plain recovery start, without a scan; the start
    # after it tries tuned once more, with the mark and the scan.
    killed_in_scan()
    assert TRY.read_text() == "1\n"
    plain_start("radio_scan n/a why=skipped-after-unfinished ms=-",
                ["hostapd_config profile=plain reason=tuned-unfinished", "hostapd_config try=retry-next unfinished=1"])
    assert TRY.read_text() == "1 retry\n"
    rows = tuned_start_in_order(writes=2)
    assert "hostapd_config profile=tuned reason=tuned-retry" in rows, rows
    # adv14c A1: the retry wrote "2" to flash before its scan. It reached ready: its unlink must
    # not be the only thing between that "2" and a power cut (the next flash commit can be up to
    # a minute away; an owner who moves the car in a garage cuts power then). A cut right after
    # ready leaves the last flushed content: it must read as no mark, so the next start is the
    # tuned first choice with the scan, not plain and no scan until INSTALL.
    TRY.write_text((d / "flushed.ap-tuned-try").read_text())
    rows = tuned_start_in_order()
    assert "hostapd_config profile=tuned reason=first-choice" in rows, rows
    assert re.fullmatch(r"radio_scan n=9 .* ms=\d+", radio_rows(rows)[1]), rows
    assert any(r.endswith(" tuned_mark=0 refused=0") for r in rows if r.startswith("starting radio")), rows
    # Two deaths in a row: plain and no scan from then on, until INSTALL forgets the mark (the row
    # says it is for good).
    killed_in_scan()
    plain_start("radio_scan n/a why=skipped-after-unfinished ms=-",
                ["hostapd_config profile=plain reason=tuned-unfinished", "hostapd_config try=retry-next unfinished=1"])
    killed_in_scan()
    assert TRY.read_text() == "2\n"
    for _ in range(2):
        plain_start("radio_scan n/a why=skipped-unfinished-twice ms=-",
                    ["hostapd_config profile=plain reason=tuned-unfinished", "hostapd_config try=kept unfinished=2"])
        assert TRY.read_text() == "2\n"
    TRY.unlink()
    # Plain for a stable reason (the radio refused the tuned file once): no mark, and the scan runs
    # (unprotected by a mark, as before 7a5cdf1: the guard's start accounting is the protection).
    (d / "state/ap-tuned-refused").write_text("tuned-exited\n")
    n = len(calllog())
    rows = session(d, env)
    later = calllog()[n:]
    assert re.fullmatch(r"radio_scan n=9 .* ms=\d+", radio_rows(rows)[1]), rows
    assert "iw dev wlan0 scan" in later and durable(later) == [], later
    assert [r for r in rows if r.startswith("hostapd_config ")] == ["hostapd_config profile=plain reason=remembered"]
    (d / "state/ap-tuned-refused").unlink()
    # The scan's own record of 7a5cdf1 is gone: never written, never read.
    assert "ap-scan-try" not in calllog() and not (d / "state/ap-scan-try").exists()
print("PASS radio_reg and radio_scan rows before the radio start, failures as n/a rows, nothing identifying")
