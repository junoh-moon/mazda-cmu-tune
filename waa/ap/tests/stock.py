"""Stock ash executes the controller and the child-journaling shell under QEMU."""
from pathlib import Path
import re
import resource
import shlex
import subprocess
import sys
import tempfile
import time

from deadline import physical_attempts, physical_deadline
from radio_fixture import probe_clock, radio_fixture

qemu, stock, *options = sys.argv[1:]
assert options in ([], ["--physical-only"]), options
physical_only = bool(options)
busybox = [qemu, "-L", stock, stock + "/bin/busybox"]
shell = busybox + ["sh"]
ap = shell + [str(Path(__file__).resolve().parents[1] / "ap.sh")]
creds = "AA #1\n key $with spaces\n"
PREFLIGHT_CS = 150


def children_cpu():
    usage = resource.getrusage(resource.RUSAGE_CHILDREN)
    return usage.ru_utime + usage.ru_stime

with tempfile.TemporaryDirectory(prefix="waa-ash-") as tmp:
    d = Path(tmp)
    env = radio_fixture(d)
    env.pop("DBUS_SYSTEM_BUS_ADDRESS", None)
    wrapper = d / "bin/sh"
    wrapper.write_text('#!/bin/sh\nexec ' + shlex.join(shell) + ' "$@"\n')
    wrapper.chmod(0o755)
    env["WAA_AP_CHECK_SECONDS"] = "1"
    # The daemon's state directory, as on the car (/data_persist/waa): without a writable one the
    # tuned try mark fails and the start is plain (reason=no-try-record).
    env["WAA_STATE"] = str(d / "state0")
    (d / "state0").mkdir(mode=0o700)

    def call(*args):
        return subprocess.run(ap + list(args), env=env, input=creds, text=True,
                              capture_output=True, timeout=25)

    def up():
        return call("up", "6", "5288")

    if not physical_only:
        with subprocess.Popen(ap + ["up", "6", "5288"], stdin=subprocess.PIPE,
                              env=env, text=True, stderr=subprocess.PIPE) as worker:
            try:
                worker.stdin.write(creds)
                worker.stdin.close()
                deadline = time.monotonic() + 25
                while not (d / "ap/ready").exists():
                    assert worker.poll() is None, worker.stderr.read()
                    assert time.monotonic() < deadline, "AP readiness deadline"
                    time.sleep(0.05)
                r = call("status")
                assert r.returncode == 0 and "ready=yes" in r.stdout and "dhcp=up" in r.stdout, r
                assert (d / "rules").read_text().splitlines() == [
                    "INPUT -p udp -i wlan0 --sport 68 --dport 67 -j ACCEPT",
                    "INPUT -i wlan0 -s 192.168.53.0/24 -d 192.168.53.1 -p tcp --dport 5288 -m state --state NEW -j ACCEPT",
                ]
                assert "wpa_passphrase= key $with spaces\n" in (d / "ap/hostapd.conf").read_text()
                # adv1 C6 (opus-a F7): no child keeps the credentials on fd 0.
                assert (d / "hostapd-stdin").read_text() == "/dev/null", (d / "hostapd-stdin").read_text()
                # The phone still joined at "down": the car's ash drains it first
                # (fractional sleep, uptime arithmetic, the bounded hostapd_cli).
                (d / "station-list").write_text("7a:11:22:33:44:55\n")
            finally:
                r = call("down")
                assert r.returncode == 0, r
                worker.wait(25)
            rows = worker.stderr.read()
            assert worker.returncode == 0, rows
            assert "teardown stations_before=1 deauth=ok stations_after=0 deleted=0 drain_ms=" in rows, rows
            assert "teardown_kernel remove_peer_failed=0 hw_recovery=0" in rows, rows
            assert "waa-ap: tcp_tune rto_min=ok\n" in rows, rows
            assert "7a:11" not in rows, rows
            start = re.search(r"waa-ap: starting radio at uptime ([0-9.]+) pre_ms=\d+ restore_up=([0-9.]+) tuned_mark=0 refused=0\n", rows)
            ready = re.search(r"waa-ap: ready at uptime ([0-9.]+), .* hostapd_up=([0-9.]+) enabled_up=([0-9.]+)\n", rows)
            assert start and ready, "stock ash startup timestamps are missing"
            launch, restore, published, spawned, enabled = map(float, (*start.groups(), *ready.groups()))
            assert restore <= launch <= spawned <= enabled <= published, (start[0], ready[0])
        assert call("status").returncode == 1
        assert not (d / "address").exists() and not (d / "rules").read_text()
        assert (d / "kind").read_text() == "managed"
        assert not list((d / "ap").glob("*.child"))

    applet = shlex.join(busybox) + ' "$@"'
    timeout_wrapper = '#!/bin/sh\nexec ' + applet + '\n'
    stock_bin = d / "stock-bin"
    stock_bin.mkdir()
    stock_timeout = stock_bin / "busybox"
    # Charge the real applet's completed wait only after its kill. The
    # shell's own waits before or after it advance the same uptime device.
    stock_timeout.write_text(f"""#!/bin/sh
if [ "$7" != --ch-switch-probe ]; then exec {applet}; fi
echo "$1 $2 $3 $4 $5" >> "$FIXTURE/sender-timeout"
{applet}
rc=$?
if [ "$rc" = 137 ]; then "$FIXTURE/bin/clock-sleep" charge "$3"; fi
exit "$rc"
""")
    stock_timeout.chmod(0o755)

    # The channel-switch probe ("ap.sh chsw") under the car's ash (its parsing, eval, arithmetic and
    # the car's timeout killing a hung sender), beside the supervisor, then the stop as before.
    (d / "bin/waa-daemon").symlink_to(Path(__file__).with_name("fake-daemon.py"))
    (d / "chsw-state").mkdir(mode=0o700)
    (d / "chsw-state/daemon.stop").touch()
    (d / "net/arp").write_text("IP address       HW type     Flags       HW address            Mask     Device\n"
                               "192.168.53.100   0x1         0x2         7a:11:22:33:44:55     *        wlan0\n")
    owner = dict(env, WAA_GUARD=str(d / "bin/waa-daemon"), WAA_STATE=str(d / "chsw-state"))
    probe_script = probe_clock(d, Path(ap[-1]), drive_sleeps=True)
    for step, want in (("follows", ("chsw_probe set=1 update=1 req=0 req_ms=40 event=1 event_ms=620 from=2437 to=2412 "
                                    "count=5 event_freq=2412 clear=1 ht=1 hostapd_freq=2412 sta_before=1 sta_after=1 "
                                    "inactive_ms=304 signal=-45 sta_events=0/0 ms=",
                                    "chsw_link ping_gap_ms=180 ping_lost=0/131 tcp0=1/0/0/12/0 tcp1=1/0/0/40/0\n")),
                       ("block", ("chsw_probe n/a why=timeout ms=",))):
        if physical_only and step != "block":
            continue
        (d / "chsw").write_text(step)
        for name in ("ap/chsw.done", "ap/chsw.freq", "freq"):
            (d / name).unlink(missing_ok=True)
        with subprocess.Popen(ap + ["up", "6", "5288"], stdin=subprocess.PIPE, env=owner, text=True,
                              stderr=subprocess.PIPE) as worker:
            worker.stdin.write(creds)
            worker.stdin.close()
            deadline = time.monotonic() + 25
            while not (d / "ap/ready").exists():
                assert worker.poll() is None and time.monotonic() < deadline, worker.stderr.read()
                time.sleep(0.05)
            (d / "station-list").write_text("7a:11:22:33:44:55\n")
            probe_env = dict(owner, PATH=f"{stock_bin}:" + owner["PATH"], PROBE_PREFLIGHT_CS=str(PREFLIGHT_CS))
            try:
                def measure(attempt):
                    for name in ("ap/chsw.done", "ap/chsw.freq", "sender-blocked", "sender-timeout"):
                        (d / name).unlink(missing_ok=True)
                    (d / "probe-uptime").write_text("100.00 0.00\n")
                    cpu_before = children_cpu()
                    started = time.monotonic()
                    probe = subprocess.run(shell + [str(probe_script), "chsw"], env=probe_env,
                                           text=True, capture_output=True, timeout=40)
                    wall_s = time.monotonic() - started
                    cpu_s = children_cpu() - cpu_before
                    end_ms = round(float((d / "probe-uptime").read_text().split()[0]) * 1000) - 100000
                    assert probe.returncode == 0, probe
                    for part in want:
                        assert "waa-ap: " + part in probe.stderr, (step, probe.stderr)
                    assert (d / "sender-timeout").read_text().splitlines() == ["timeout -t 6 -s KILL"]
                    assert "7a:11" not in probe.stderr and "53.100" not in probe.stderr, probe.stderr
                    if step != "block":
                        return True
                    assert (d / "sender-blocked").exists(), "stock watchdog expired before the sender blocked"
                    probe_ms = int(re.search(r"chsw_probe n/a why=timeout ms=(\d+)", probe.stderr)[1])
                    # iw phy advances the clock without sleeping. The stock
                    # kill is already in elapsed wall time and in the driven clock.
                    adjusted = wall_s + PREFLIGHT_CS / 100
                    print(f"stock killed sender: row_ms={probe_ms} helper_exit_ms={end_ms} "
                          f"wall_s={wall_s:.3f} adjusted_s={adjusted:.3f}", flush=True)
                    assert wall_s >= 6, f"stock blocked sender returned after {wall_s:.3f} s (minimum 6)"
                    assert 7000 <= probe_ms < 9000 and 6000 <= end_ms < 9000, (
                        f"SAVE LOGS deadline: row={probe_ms} helper exit={end_ms} ms (limit 9000)")
                    assert end_ms + cpu_s * 1000 < 9000, (
                        f"SAVE LOGS product time: waits={end_ms} ms cpu={cpu_s:.3f} s (limit 9000 ms)")
                    return physical_deadline("SAVE LOGS blocked sender", attempt, adjusted,
                                             end_ms / 1000, cpu_s, .150, 9)

                physical_attempts("SAVE LOGS blocked sender", measure)
            finally:
                r = subprocess.run(ap + ["down"], env=owner, text=True, capture_output=True, timeout=40)
                assert r.returncode == 0, r
                rows = worker.stderr.read()
                worker.wait(25)
        assert worker.returncode == 0, rows
        assert "teardown stations_before=1 deauth=ok stations_after=0 deleted=0 drain_ms=" in rows, rows
        assert "session resources released" in rows and "7a:11" not in rows, rows
    if physical_only:
        sys.exit(0)

    for name in ("chsw", "freq", "net/arp", "ap/chsw.done", "ap/chsw.freq"):
        (d / name).unlink(missing_ok=True)

    guard = d / "bin/guard"
    guard.write_text(
        '#!/bin/sh\n'
        'read -r dhcp born < "$WAA_AP_RUN/dhcp.child" || exit 1\n'
        '[ "$#" = 6 ] && [ "$1" = --ap-guard ] && [ "$2" = "$WAA_AP_RUN" ] && '
        '[ "$3" = :1.22 ] && [ "$4" = 02:10:20:30:40:50 ] && [ "$5" = 2437 ] && '
        '[ "$6" = "$dhcp" ] && kill -0 "$dhcp" && exit 17\nexit 1\n'
    )
    guard.chmod(0o755)
    env["WAA_GUARD"] = str(guard)
    (d / "route-change-fails").touch()  # the car's ash ignores a refused rto_min and reaches the guard
    r = up()
    assert r.returncode == 17 and "session resources released" in r.stderr, r
    assert "waa-ap: tcp_tune rto_min=failed rc=2\n" in r.stderr, r
    (d / "route-change-fails").unlink()
    assert not (d / "address").exists() and not (d / "rules").read_text()
    # The car's ash runs the same-start fallback: the tuned hostapd exits, the
    # plain file is restored and started, and the refusal is kept.
    env["WAA_STATE"] = str(d / "state")
    (d / "state").mkdir(mode=0o700)
    (d / "refuse-tuned").write_text("exit")
    (d / "hostapd-configs").unlink(missing_ok=True)
    r = up()
    assert r.returncode == 17 and "session resources released" in r.stderr, r
    assert (d / "hostapd-configs").read_text() == "tuned\nplain\n", r
    for row in ("hostapd_config profile=tuned reason=first-choice", "hostapd_config profile=plain reason=tuned-exited",
                "hostapd_config remembered=plain"):
        assert "waa-ap: " + row + "\n" in r.stderr, (row, r)
    assert (d / "state/ap-tuned-refused").exists()
    (d / "refuse-tuned").unlink()
    env["WAA_STATE"] = str(d / "state0")
    del env["WAA_GUARD"]
    # Advance only the shell's one-second sleeps through its bounded boot grace.
    (d / "bin/sleep").symlink_to("/bin/true")
    # adv1 C8/C10: an adapter that stays unavailable is retried for the whole
    # grace, then refused once with the raw reply and the radio's state.
    (d / "result").write_text("-9997")
    r = up()
    assert r.returncode == 1 and r.stderr.count("adapter unavailable") == 1, r
    assert "after 60 s" in r.stderr and "int32 -9997 int32 0" in r.stderr, r
    assert "iw dev wlan0 info rc=0: Interface wlan0 type managed" in r.stderr and "waa-ap: uptime " in r.stderr, r
    (d / "result").write_text("0")
    # The BLM still starting: no owner, a failed call, -9997, a reply after the
    # 2 s bound, then idle. The worker reaches ready instead of refusing.
    (d / "bin/sleep").unlink()
    (d / "owner-script").write_text("absent\n")
    (d / "blm-script").write_text("fail\n-9997 0\nslow\n0 0\n")
    env["WAA_GUARD"] = str(guard)
    r = up()
    assert r.returncode == 17 and "preflight" not in r.stderr, r
    assert not (d / "blm-script").read_text(), "BLM answers not all consumed"
    # A definite owner of wlan0 is refused at once, with the evidence.
    (d / "blm-script").write_text("0 1\n")
    before = (d / "calls").read_text()
    r = up()
    assert r.returncode == 1 and "NMS is using wlan0" in r.stderr and "after 60 s" not in r.stderr, r
    assert "preflight blm owner=:1.22 reply=method return int32 0 int32 1" in r.stderr, r
    assert [l for l in (d / "calls").read_text()[len(before):].splitlines()
            if l.startswith("dbus-send") and "WIFI_GetMode" in l].__len__() == 1
    del env["WAA_GUARD"]
    (d / "bin/sleep").symlink_to("/bin/true")
    (d / "var/blmnms_bootjdg").unlink()
    before = (d / "calls").read_text()
    r = up()
    assert r.returncode == 1 and r.stderr.count("restore incomplete, missing: blmnms_bootjdg after 60 s") == 1, r
    assert "preflight missing: blmnms_bootjdg" in r.stderr, r
    assert "dbus-send" not in (d / "calls").read_text()[len(before):]

    (d / "result").write_text("0")
    (d / "var/blmnms_bootjdg").touch()
    (d / "bin/sleep").unlink()
    env["WAA_PROC"] = tmp
    (d / "meminfo").write_text("MemFree: 153597 kB\nCached: 1 kB\nBuffers: 1 kB\n")
    # A concurrent free-memory change during the stock boot grace is visible
    # at the radio decision. Force a quick exit if the guard is missing.
    (d / "fail-hostapd").touch()
    r = up()
    assert r.returncode and "memory" in r.stderr and "153599" in r.stderr, r
    # adv1 C5: tmpfs pages (Shmem) are inside Cached but are not available.
    (d / "meminfo").write_text("MemFree: 150000 kB\nBuffers: 0 kB\nCached: 10000 kB\nShmem: 8000 kB\n")
    r = up()
    assert r.returncode and "free_buf_cache_kib=152000" in r.stderr, r
    assert "ip addr add" not in (d / "calls").read_text()[len(before):]
    # The car's own timeout applet (v1.6.0 on the car): it leaves a watcher
    # that inherits the caller's descriptors for up to a second after the
    # command. It must not carry the control lock past a finished "down".
    (d / "bin/busybox").unlink()
    (d / "bin/busybox").write_text(timeout_wrapper)
    (d / "bin/busybox").chmod(0o755)
    before = (d / "calls").read_text()
    for attempt in range(3):
        # A journaled request with an owned rule makes "down" ask the packet filter (bounded).
        (d / "ap/request").write_text("6 5288 192.168.53.1\n")
        (d / "ap/tcp.owned").touch()
        r = call("down")
        assert r.returncode == 0 and "another control request" not in r.stderr, (attempt, r)
    assert (d / "calls").read_text()[len(before):].count("iptables -C") == 6, "down ran no bounded command"
    # The car's ip (/bin/ip -> /sbin/ip.iproute2, iproute2-ss120105: nopath.sh shows "busybox
    # timeout" runs it, not BusyBox's applet) parses the route line ap.sh wrote. Unprivileged, a
    # line it accepts fails only at the netlink call; a keyword it lacks fails while parsing.
    # "dev lo": this host has no wlan0, and the lookup comes after parsing.
    route = [line.split()[1:] for line in (d / "calls").read_text().splitlines()
             if line.startswith("ip route change ")][0]
    route = ["lo" if word == "wlan0" else word for word in route]
    assert route[route.index("rto_min") + 1] == "100ms", route

    def stock_ip(words):
        return subprocess.run([qemu, "-L", stock, "-0", "ip", stock + "/sbin/ip.iproute2", *words],
                              capture_output=True, text=True, timeout=20)
    r = stock_ip(route)
    assert r.returncode == 2 and r.stderr.strip() in (
        "RTNETLINK answers: Operation not permitted",  # a user (the gates)
        "RTNETLINK answers: No such process"), r       # root: no such route on lo, nothing changed
    r = stock_ip(["rto_minx" if word == "rto_min" else word for word in route])
    assert r.returncode == 255 and 'or "rto_minx" is a garbage' in r.stderr, r
    r = stock_ip([word.replace("100ms", "100xs") for word in route])
    assert r.returncode == 255 and '"rto_min" value is invalid' in r.stderr, r
    (d / "fail-hostapd").unlink()
    del env["WAA_PROC"]
    env["WAA_GUARD"] = str(guard)
    # adv13b finding 1 on the car's ash: a stop request that arrives while the
    # tuned try mark is flushed (dd conv=fsync) launches neither hostapd nor DHCP.
    env["WAA_STATE"] = str(d / "state-stop")
    (d / "state-stop").mkdir(mode=0o700)
    (d / "bin/dd").write_text('#!/bin/sh\ncase "$*" in *ap-tuned-try*) touch "$WAA_AP_RUN/stop";; esac\n'
                              'exec /bin/dd "$@"\n')
    (d / "bin/dd").chmod(0o755)
    before = (d / "calls").read_text()
    r = up()
    later = (d / "calls").read_text()[len(before):]
    assert r.returncode == 0 and "waa-ap: starting radio" not in r.stderr, r
    assert "ip addr add" not in later, later
    assert "\nhostapd " not in "\n" + later and "\nudhcpd " not in "\n" + later, later
    # ... and the try mark this worker made goes again (an orderly stop).
    assert not (d / "state-stop/ap-tuned-try").exists() and "try=cleared reason=stopped" in r.stderr, r
    (d / "bin/dd").unlink()
    # adv14 B-3 on the car's ash: a fault exit of the tuned try (DHCP fails) clears the mark this
    # worker made (its EXIT trap ran: the CMU survived) ...
    tried = d / "state-stop/ap-tuned-try"
    (d / "fail-dhcp").touch()
    r = up()
    assert r.returncode == 1 and not tried.exists(), r
    assert "waa-ap: hostapd_config try=cleared reason=exit rc=1\n" in r.stderr, r
    (d / "fail-dhcp").unlink()
    # ... and a mark a dead start left (its count read back, the arithmetic) gives one plain start,
    # then tuned once more.
    tried.write_text("1\n")
    r = up()
    assert r.returncode == 17 and "waa-ap: hostapd_config profile=plain reason=tuned-unfinished\n" in r.stderr, r
    assert "waa-ap: hostapd_config try=retry-next unfinished=1\n" in r.stderr, r
    assert tried.read_text() == "1 retry\n", r
    # adv14c A1 on the car's ash: the retry writes "2" to flash, and once ready it writes the mark
    # once more, cleared, before it unlinks it. The dd stand-in keeps what each flush wrote: a power
    # cut right after ready leaves that content, which the next start reads as no mark (tuned,
    # first choice).
    (d / "bin/dd").write_text('#!/bin/sh\necho "dd $*" >> "$FIXTURE/calls"\n/bin/dd "$@" || exit\n'
                              'for a do case $a in of=*) cp "${a#of=}" "$FIXTURE/flushed.${a##*/}";; esac; done\n')
    (d / "bin/dd").chmod(0o755)
    before = (d / "calls").read_text()
    r = up()
    later = (d / "calls").read_text()[len(before):]
    assert r.returncode == 17 and "waa-ap: hostapd_config profile=tuned reason=tuned-retry\n" in r.stderr, r
    assert not tried.exists(), r
    assert [l for l in later.splitlines() if l.startswith("dd ")] == [f"dd of={tried} conv=fsync"] * 2, later
    tried.write_text((d / "flushed.ap-tuned-try").read_text())
    before = (d / "calls").read_text()
    r = up()
    later = (d / "calls").read_text()[len(before):]
    assert r.returncode == 17 and "waa-ap: hostapd_config profile=tuned reason=first-choice\n" in r.stderr, r
    assert not tried.exists(), r
    assert [l for l in later.splitlines() if l.startswith("dd ")] == [f"dd of={tried} conv=fsync"], later
    (d / "bin/dd").unlink()
    tried.write_text("2\n")
    r = up()
    assert r.returncode == 17 and "waa-ap: hostapd_config try=kept unfinished=2\n" in r.stderr, r
    assert tried.read_text() == "2\n", r
    tried.unlink()
print("PASS stock ash up/status/down, startup timestamps, private bus, owned rules, children, no-adapter refusals, the car's timeout and ip route line")
