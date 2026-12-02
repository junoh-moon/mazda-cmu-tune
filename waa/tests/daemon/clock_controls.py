"""Build private timing faults and require each observer to catch its own."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

waa = Path(__file__).resolve().parents[2]
cases = [
    ("listen.c", "dial_until = now + 45000", "dial_until = now + 30000",
     "listener_fast_until_last_millisecond", "fast listener window ended early"),
    ("main.c", "SAMPLE_MS = 60000", "SAMPLE_MS = 30000",
     "wired_and_wireless_resource_deltas", "early minute sample"),
    ("main.c", "until = now + 60000", "until = now + 40000",
     "stock_radio_observation_window", "missing fast stock-owner probe"),
    ("main.c", "CREDENTIAL_ACCEPT_MS = 80000", "CREDENTIAL_ACCEPT_MS = 68000",
     "pre_active_limit", "'finish reason=tcp-timeout' unexpectedly found"),
    ("main.c", "TCP_CONNECT_MS = 40000", "TCP_CONNECT_MS = 32000",
     "third_tcp_attempt_after_join", "'finish reason=tcp-timeout' unexpectedly found"),
    ("main.c", "d.activation_due = now + 15000", "d.activation_due = now + 22000",
     "activation_fallback", "'finish reason=activation-timeout failures=1' not found"),
    ("main.c", "HANDSFREE_SIGNAL_MS = 200", "HANDSFREE_SIGNAL_MS = 199",
     "handsfree_query_interval", "early Handsfree requery"),
]

# The delay changes when the receipt arrives at the FIFO. Validate the
# product's reaction to it in the lane that enforces the real deadline.
late_listener = (
    "listen.c", 'if (atomic_file("listen.state", row)) {',
    'if (phase == PENDING && l.attempts == 2) usleep(1800000);\n'
    '    if (atomic_file("listen.state", row)) {',
    "boot_listen_ready_then_address_retry", "physical verdict failed: listener retry at shim FIFO seconds",
)


def check_mutations(cases, build):
    sources = sorted({src for src, *_ in cases})
    for src in sources:
        code = (waa / "daemon" / src).read_text()
        for target, original, mutation, _, _ in cases:
            if target == src:
                assert code.count(original) == 1, original
                code = code.replace(original, mutation)
        (build / src).write_text(code)
    originals = " ".join("daemon/" + src for src in sources)
    copies = " ".join(str(build / src) for src in sources)
    subprocess.run(["make", "-C", str(waa), "BUILD=" + str(build),
                    f"DAEMON_SRC=$(filter-out {originals},$(wildcard daemon/*.c)) " +
                    copies + " shim/sha256.c $(CORE) wpp/wpp_pty.c",
                    "DAEMON_FLAGS+=-Idaemon -Iwpp -Os -std=c99 -Wall -Wextra -Werror",
                    str(build / "waa-daemon"), str(build / "radio-fixture.so")], check=True, timeout=120)
    for _, _, _, test, evidence in cases:
        result = subprocess.run([sys.executable, str(waa / "tests/daemon/test_daemon.py"),
                                 str(build / "waa-daemon")], capture_output=True, text=True,
                                env={**os.environ, "WAA_TESTS": "Trial.test_" + test}, timeout=120)
        undecided = next((row for row in result.stderr.splitlines()
                          if row.startswith("AssertionError: physical verdict undecided on all three attempts: ")),
                         None)
        if undecided:
            print(result.stdout, end="", flush=True)
            sys.exit(undecided)
        if result.returncode != 1 or "FAILED (failures=1)" not in result.stderr or evidence not in result.stderr:
            sys.exit(f"{test} missed its mutation or failed unexpectedly\n{result.stderr}")
        print(f"CAUGHT {test}", flush=True)
        if evidence.startswith("physical verdict failed:"):
            print(next(row for row in result.stderr.splitlines()
                       if row.startswith("AssertionError: " + evidence)), flush=True)

with tempfile.TemporaryDirectory(prefix="waa-clock-controls-") as tmp:
    if sys.argv[1:] == ["--physical-only"]:
        assert os.environ.get("MX5_PHYSICAL_LANE") == "1", "listener control needs the physical lane"
        check_mutations([late_listener], Path(tmp))
    else:
        assert not sys.argv[1:], sys.argv[1:]
        check_mutations(cases, Path(tmp))
        # Keep the shipping cutoff and spacing for the one-per-attempt control.
        check_mutations([("main.c", "d.cutoff_query_used = 1;", "d.cutoff_query_used = 0;",
                          "handsfree_signal_at_cutoff_only_once", "extra pre-cutoff query")], Path(tmp))
