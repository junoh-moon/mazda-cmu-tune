"""Build a private daemon with wrong deadlines and require each clocked test to catch its own."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

waa = Path(__file__).resolve().parents[2]
cases = [
    ("until = now + 60000", "until = now + 40000",
     "stock_radio_observation_window", "missing fast stock-owner probe"),
    ("CREDENTIAL_ACCEPT_MS = 80000", "CREDENTIAL_ACCEPT_MS = 68000",
     "pre_active_limit", "'finish reason=tcp-timeout' unexpectedly found"),
    ("TCP_CONNECT_MS = 40000", "TCP_CONNECT_MS = 32000",
     "third_tcp_attempt_after_join", "'finish reason=tcp-timeout' unexpectedly found"),
    ("d.activation_due = now + 15000", "d.activation_due = now + 22000",
     "activation_fallback", "'finish reason=activation-timeout failures=1' not found"),
]

with tempfile.TemporaryDirectory(prefix="waa-clock-controls-") as tmp:
    build = Path(tmp)
    main = (waa / "daemon/main.c").read_text()
    for original, mutation, _, _ in cases:
        assert main.count(original) == 1, original
        main = main.replace(original, mutation)
    (build / "main.c").write_text(main)
    subprocess.run(["make", "-C", str(waa), "BUILD=" + tmp,
                    "DAEMON_SRC=$(filter-out daemon/main.c,$(wildcard daemon/*.c)) " +
                    tmp + "/main.c shim/sha256.c $(CORE) wpp/wpp_pty.c",
                    "DAEMON_FLAGS+=-Idaemon -Iwpp -Os -std=c99 -Wall -Wextra -Werror",
                    str(build / "waa-daemon"), str(build / "radio-fixture.so")], check=True)
    for _, _, test, evidence in cases:
        result = subprocess.run([sys.executable, str(waa / "tests/daemon/test_daemon.py"),
                                 str(build / "waa-daemon")], capture_output=True, text=True,
                                env={**os.environ, "WAA_TESTS": "Trial.test_" + test}, timeout=45)
        if result.returncode != 1 or "FAILED (failures=1)" not in result.stderr or evidence not in result.stderr:
            sys.exit(f"{test} missed its mutation or failed unexpectedly\n{result.stderr}")
        print(f"CAUGHT {test}", flush=True)
