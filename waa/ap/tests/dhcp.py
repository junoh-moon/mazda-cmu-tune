"""Exercise the controller's DHCP child and same-start fallback."""
import os
import re
import signal
import shlex
import socket
import subprocess
import tempfile
from sys import argv
from pathlib import Path

from radio_fixture import radio_fixture, wait_worker


AP = Path(__file__).resolve().parents[1] / "ap.sh"
CREDS = "AA startup fixture\nstartup-fixture-secret\n"

for scenario in ("refuse", "kill", "forced", "lostid", "foreign"):
    with tempfile.TemporaryDirectory(prefix="waa-dhcp-") as temp:
        d = Path(temp)
        env = radio_fixture(d)
        ap = [AP]
        if len(argv) == 3:
            qemu, stock = argv[1:]
            shell = [qemu, "-L", stock, stock + "/bin/busybox", "sh"]
            wrapper = d / "bin/sh"
            wrapper.write_text('#!/bin/sh\nexec ' + shlex.join(shell) + ' "$@"\n')
            wrapper.chmod(0o755)
            controller = d / "ap.sh"
            # Same /proc task-stat substitution as stock.py for QEMU-user.
            controller.write_text(AP.read_text().replace('"/proc/$1/stat"', '"/proc/$1/task/$1/stat"'))
            (d / "lib.sh").symlink_to(AP.with_name("lib.sh"))
            ap = shell + [controller]
        stock_dhcp = d / "bin/stock/udhcpd"
        stock_dhcp.parent.mkdir()
        (d / "bin/udhcpd").rename(stock_dhcp)
        command = d / "bin/udhcpd"
        command.write_text("""#!/bin/sh
echo 'Sending ACK to 192.168.53.100 for 02:11:22:33:44:55 client_id=deadbeef' >&2
exec "$FIXTURE/bin/stock/udhcpd" "$@"
""")
        command.chmod(0o755)
        # The stand-in for UDP 67: one fixed port the native child and the
        # stock replacement contend for (the serving stand-in refuses a taken
        # port with "bind: Address already in use" and exits 1, so the
        # replacement serves only once the first child's process is gone).
        # The probe closes before the child binds; a squatter taking the port
        # in between would turn the scenario into a refusal, not a hang. The
        # foreign scenario has no contended port: its server is the foreign
        # pid the fallback must spare, and it keeps an ephemeral socket.
        if scenario != "foreign":
            probe = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
            probe.bind(("127.0.0.1", 0))
            (d / "dhcp-port").write_text(f"{probe.getsockname()[1]}\n")
            probe.close()
        state = d / "flash"
        state.mkdir()
        fast = d / "bin/fast-dhcp"
        fast.write_text("""#!/bin/sh
[ "$#" = 3 ] && [ "$1" = --ap-dhcp ] && [ "$2" = "$WAA_AP_RUN/dhcp.conf" ] &&
[ "$3" = 192.168.53.1 ] || exit 64
printf '%s\n' "$$" > "$FIXTURE/fast-tried"
# The run-directory refusal (dhcp.c exit 65), as on a car whose /var/run is
# not RAM-backed: the child refuses before it ever holds the lifetime FIFO.
[ ! -f "$FIXTURE/refuse-fast" ] || exit 65
# The foreign scenario: the journal comes to name a live process whose
# parent is another process — the child's own stand-in server (the model of
# a pid the shell no longer owns, read back into dhcp_pid when the guard
# starts). The server holds the socket, so identity and dhcp_live pass; the
# child itself stays alive without a socket (the readiness rounds ask its
# pid with kill -0) until the fixture releases it.
if [ -f "$FIXTURE/dhcp-foreign" ]; then
    "$FIXTURE/bin/stock/udhcpd" -f "$2" &
    holder=$!
    born=$(awk '{print $22}' "/proc/$holder/stat") || exit 65
    printf '%s %s\\n' "$holder" "$born" > "$WAA_AP_RUN/dhcp.child.tmp" &&
        mv "$WAA_AP_RUN/dhcp.child.tmp" "$WAA_AP_RUN/dhcp.child" || exit 65
    exec 7<>"$WAA_AP_RUN/dhcp.life"
    n=0
    while [ ! -f "$FIXTURE/dhcp-release" ] && [ "$n" -lt 600 ]; do sleep 0.05; n=$((n+1)); done
    exit 0
fi
exec 7<>"$WAA_AP_RUN/dhcp.life"
exec "$FIXTURE/bin/stock/udhcpd" -f "$2"
""")
        fast.chmod(0o755)
        guard = d / "bin/guard"
        guard.write_text("""#!/usr/bin/env python3
import os, select, sys, time
from pathlib import Path
run = Path(os.environ["WAA_AP_RUN"])
assert len(sys.argv) == 7 and sys.argv[1:3] == ["--ap-guard", str(run)]
if os.environ.get("WAA_DHCP_FAST") == "yes":
    life = os.open(run / "dhcp.life", os.O_RDONLY | os.O_NONBLOCK)
    wait = select.poll()
    wait.register(life, 0)
    (run / "guard-watching").touch()
    while not (run / "stop").exists():
        if (Path(os.environ["FIXTURE"]) / "force-fallback").exists():
            # The stand-in guard's old line: no reason word.
            print("fallback", flush=True)
            break
        if wait.poll(20):
            # Like the real guard on the lifetime FIFO's hang-up.
            print("fallback hup", flush=True)
            break
    os.close(life)
    old = sys.argv[-1]
    while not (run / "stop").exists():
        try:
            child = (run / "dhcp.child").read_text().split()[0]
            table = (run.parent / "net/udp").read_text().split()
            fds = [fd.readlink().name for fd in Path(f"/proc/{child}/fd").iterdir()]
        except (FileNotFoundError, ProcessLookupError, IndexError):
            fds = []
        if fds and child != old and table and f"socket:[{table[-1]}]" in fds:
            print("ready", flush=True)
            break
        time.sleep(0.025)
while not (run / "stop").exists():
    time.sleep(0.05)
""")
        guard.chmod(0o755)
        env.update(WAA_DHCP=str(fast), WAA_GUARD=str(guard), WAA_STATE=str(state))
        if scenario == "refuse":
            (d / "refuse-fast").touch()
        if scenario == "foreign":
            # The child must run the foreign variant from its start, before
            # the worker is up: it journals its serving stand-in (whose
            # parent is the child, another process) in place of itself.
            (d / "dhcp-foreign").touch()
        run_dir = d / "ap"
        decoy = None
        decoy_after_down = None

        with subprocess.Popen(ap + ["up", "6", "5288"], env=env, stdin=subprocess.PIPE,
                              stderr=subprocess.PIPE, text=True) as worker:
            try:
                worker.stdin.write(CREDS)
                worker.stdin.close()
                ready = run_dir / "ready"
                wait_worker(worker, ready.exists, "initial AP proof")
                assert (d / "fast-tried").exists(), "AP never attempted the fast DHCP child"
                fast_pid = int((d / "fast-tried").read_text())
                original_hostapd = (run_dir / "hostapd.child").read_text()
                original_proof = ready.read_text().splitlines()[0]
                if scenario == "kill":
                    assert int((run_dir / "dhcp.child").read_text().split()[0]) == fast_pid
                    wait_worker(worker, (run_dir / "guard-watching").exists, "guard watching the FIFO")
                    os.kill(fast_pid, signal.SIGKILL)
                elif scenario == "forced":
                    # The guard requests a replacement while the child is
                    # alive and still identified: stop_child's TERM is what
                    # ends it, and the worker reports that status.
                    wait_worker(worker, (run_dir / "guard-watching").exists, "guard watching the FIFO")
                    (d / "force-fallback").touch()
                elif scenario == "lostid":
                    # The guard requests a fallback while the child is alive
                    # and its identity is unreadable: a damaged journal (as
                    # when a /proc read fails on the car) leaves stop_child
                    # with nothing to stop.
                    wait_worker(worker, (run_dir / "guard-watching").exists, "guard watching the FIFO")
                    (run_dir / "dhcp.child").write_text("999999 1\n")
                    (d / "force-fallback").touch()
                elif scenario == "foreign":
                    # The journal names a live process whose parent is
                    # another process: the stand-in server that the child
                    # started, journaled in place of the child, and read back
                    # into dhcp_pid when the guard started. Damaging the
                    # journal now leaves stop_child with nothing to stop, and
                    # the fallback must leave the foreign pid alone.
                    decoy = (run_dir / "dhcp.child").read_text().split()[0]
                    wait_worker(worker, (run_dir / "guard-watching").exists, "guard watching the FIFO")
                    (run_dir / "dhcp.child").write_text("999999 1\n")
                    (d / "force-fallback").touch()
                def replacement_ready():
                    try:
                        proof = ready.read_text().splitlines()
                        child = (run_dir / "dhcp.child").read_text().split()
                    except FileNotFoundError:
                        return False
                    return (len(proof) == 2 and len(child) == 2 and child[0] != str(fast_pid)
                            and proof[1].split()[-2:] == child)

                try:
                    wait_worker(worker, replacement_ready, "stock DHCP in the same ready AP", 8)
                except AssertionError:
                    if scenario != "lostid" or worker.poll() is not None:
                        raise
                    # The replacement never took the port: with the first
                    # child alive the stand-in's bind fails ("bind: Address
                    # already in use"), as the stock applet beside the
                    # unstopped native child. Name what the fallback left
                    # behind and end the worker so the suite never hangs.
                    alive = Path(f"/proc/{fast_pid}").exists()
                    print(f"RED lostid: the first child {fast_pid} is "
                          f"{'still alive, holding the fixture port' if alive else 'gone'}, "
                          "and the stock replacement did not take over")
                    if alive:
                        os.kill(fast_pid, signal.SIGKILL)
                    (run_dir / "stop").touch()
                    worker.kill()
                    worker.wait(10)
                    raise AssertionError(
                        f"the first DHCP child {fast_pid} is "
                        + ("still alive after the fallback: it holds the fixture port "
                           "and nothing stopped it" if alive
                           else "gone, yet the stock replacement never served")
                    ) from None
                if scenario == "lostid":
                    # The unconfirmed branch ended this shell's own child and
                    # reaped it before the replacement started: the port is
                    # free (the stand-in's bind succeeded, which is how the
                    # stand-in tells the port free) and no orphan is left.
                    assert not Path(f"/proc/{fast_pid}").exists(), (
                        f"the first DHCP child {fast_pid} still holds the fixture port after the fallback")
                if scenario == "foreign":
                    # The parent check: the pid in dhcp_pid is not this
                    # shell's child, so the unconfirmed branch left it
                    # running; an unconditional kill would have ended it.
                    assert Path(f"/proc/{decoy}").exists(), (
                        f"the worker killed the pid {decoy} in dhcp_pid whose parent is another process")
                assert (run_dir / "hostapd.child").read_text() == original_hostapd
                assert ready.read_text().splitlines()[0] == original_proof
                status = subprocess.run(ap + ["status"], env=env, capture_output=True, text=True, timeout=8)
                assert status.returncode == 0 and "dhcp=up" in status.stdout, status
                stock_pid = int((run_dir / "dhcp.child").read_text().split()[0])
            except AssertionError as exc:
                observed = {name: (run_dir / name).read_text() for name in ("dhcp.child", "ready")
                            if (run_dir / name).exists()}
                worker_error = (exc, worker.pid, observed)
            else:
                worker_error = None
            finally:
                if decoy is not None:
                    # Release the child that has been waiting since it
                    # journaled the foreign pid; down and the post-down checks
                    # follow while it exits.
                    (d / "dhcp-release").touch()
                down = subprocess.run(ap + ["down"], env=env, capture_output=True, text=True, timeout=20)
                if decoy is not None:
                    decoy_after_down = Path(f"/proc/{decoy}").exists()
                    try:
                        os.kill(int(decoy), signal.SIGKILL)
                    except (ProcessLookupError, PermissionError):
                        pass
            rows = worker.stderr.read()
            assert worker.wait(15) == down.returncode == 0, (rows, down)
            assert worker_error is None, (worker_error, rows)
        assert rows.count("dhcp_fallback ") == 1, rows
        assert not Path(f"/proc/{stock_pid}").exists()
        assert not Path(f"/proc/{fast_pid}").exists(), (
            f"the first DHCP child {fast_pid} was left behind as an orphan after down")
        if decoy is not None:
            assert decoy_after_down, (
                f"the pid {decoy} in dhcp_pid whose parent is another process was not left alone")
        assert all(not p.is_file() for p in state.iterdir())
        assert not (run_dir / "leases").exists()
        assert not (run_dir / "leases.tmp").exists()
        log = (run_dir / "dhcp.log").read_text() + rows
        for private in ("192.168.53.100", "02:11:22:33:44:55", "deadbeef", *CREDS.splitlines()):
            assert private not in log, log
        path = "stock" if scenario == "refuse" else "native"
        assert re.findall(r"^waa-ap: ready at uptime .*\bdhcp=(\S+)", rows, re.M) == [path], (
            f"ready row must identify dhcp={path}", rows
        )
        if scenario == "refuse":
            assert "dhcp exited status=65" in rows, rows
            # The child exited before ready: the startup row says why=exit.
            assert "dhcp_fallback phase=startup why=exit" in rows, rows
        if scenario == "lostid":
            # The child was alive and unidentified: stop_child killed nothing,
            # the status stayed unknown, and the stock replacement still
            # started without waiting for the child.
            assert "dhcp exit unconfirmed" in rows, rows
            assert "dhcp_fallback phase=running why=unknown" in rows, rows
        if scenario == "foreign":
            # The journal's pid was alive with another parent: the row still
            # says the exit stayed unknown, and no exit status of the foreign
            # pid was waited for or reported.
            assert "dhcp exit unconfirmed" in rows, rows
            assert "dhcp_fallback phase=running why=unknown" in rows, rows
            assert "dhcp exited" not in rows, rows
        if scenario == "forced":
            # The guard asked while the child was alive and identified: the
            # TERM from stop_child is what ended it, and the worker reports
            # that status (143) on the row this round's wait produces.
            assert "dhcp exited status=143" in rows, rows
            # The request came without a reason word (an old guard line):
            # still handled, logged as unknown.
            assert "dhcp_fallback phase=running why=unknown" in rows, rows
        if scenario == "kill":
            # The FIFO hung up when the child died: the row carries it.
            assert "dhcp_fallback phase=running why=hup" in rows, rows
        print(f"PASS {scenario}: DHCP fallback preserves the AP generation and down stops it")
