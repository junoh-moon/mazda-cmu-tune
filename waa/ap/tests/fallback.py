"""The tuned AP configuration and its same-start fallback to the plain one.

"plain" is what every car session so far ran (c69c81f); "tuned" adds three
lines (lib.sh tuned_config). A radio that refuses them is modelled two ways:
hostapd exits (the car's hostapd 2.6 under qemu-user exits 1 with no output
when a start fails after reading its configuration), or hostapd keeps running
and never reports ENABLED.
"""

import os
import re
import signal
import subprocess
import tempfile
from pathlib import Path
from radio_fixture import radio_fixture, wait_worker

ap = Path(__file__).resolve().parents[1] / "ap.sh"
CREDS = "AA fallback\nfallback-secret-1\n"
MARK = "state/ap-tuned-refused"
TRY = "state/ap-tuned-try"   # written before a tuned radio start, removed once the AP is ready


def rows_of(text):
    return [line[len("waa-ap: "):] for line in text.splitlines() if line.startswith("waa-ap: ")]


def config_rows(text):
    return [row for row in rows_of(text) if row.startswith("hostapd_config ")]


def start_row(rows):
    """The once-per-start row; it says whether the try mark and the refusal record exist
    when the start chose its file, so a SAVE LOGS shows why a start is plain."""
    starts = [r for r in rows_of(rows) if r.startswith("starting radio at uptime ")]
    assert len(starts) == 1, rows
    return starts[0]


def stopped_start(d, env):
    """One "up" that a stop request ends by itself (the hook in place creates the stop file);
    returns its rows. The worker exits 0 after an orderly cleanup."""
    (d / "hostapd-configs").unlink(missing_ok=True)
    r = subprocess.run([ap, "up", "6", "5288"], env=env, input=CREDS, text=True,
                       capture_output=True, timeout=90)
    assert r.returncode == 0, r.stderr
    assert "session resources released" in r.stderr, r.stderr
    return r.stderr


def session(d, env, channel="6"):
    """One "up" to ready, then "down"; returns the worker's rows and the config in force."""
    (d / "hostapd-configs").unlink(missing_ok=True)
    with subprocess.Popen([ap, "up", channel, "5288"], env=env, stdin=subprocess.PIPE,
                          stderr=subprocess.PIPE, text=True) as p:
        p.stdin.write(CREDS)
        p.stdin.close()
        wait_worker(p, (d / "ap/ready").exists, "AP ready", timeout=60)
        status = subprocess.run([ap, "status"], env=env, capture_output=True, text=True, timeout=25)
        assert status.returncode == 0 and "ready=yes" in status.stdout, status
        session.status = status.stdout
        config = (d / "ap/hostapd.conf").read_text()
        r = subprocess.run([ap, "down"], env=env, capture_output=True, text=True, timeout=30)
        rows = p.stderr.read()
        assert p.wait(30) == 0, rows
    assert r.returncode == 0, (r.stderr, rows)
    assert "fallback-secret-1" not in rows and "AA fallback" not in rows, rows
    assert "session resources released" in rows, rows
    return rows, config


with tempfile.TemporaryDirectory(prefix="waa-ap-fallback-") as tmp:
    d = Path(tmp)
    env = radio_fixture(d)
    env["WAA_STATE"] = str(d / "state")
    (d / "state").mkdir(mode=0o700)
    env["WAA_AP_READY_ROUNDS"] = "3"
    tuned_lines = ["dtim_period=1", "supported_rates=60 90 120 180 240 360 480 540", "basic_rates=60 120 240",
                   "wmm_ac_be_txop_limit=94"]

    # No global sync anywhere in a start (car, v1.6.3: the AP start took 12.1 s
    # against 6.5 s, with two whole-system syncs while the stock boot still wrote):
    # a "sync" stand-in records every call.
    (d / "bin/sync").write_text('#!/bin/sh\necho sync >> "$FIXTURE/calls"\n')
    (d / "bin/sync").chmod(0o755)
    # A unit that takes the tuned lines: one row, tuned in force, nothing remembered.
    rows, config = session(d, env)
    assert "\nsync\n" not in "\n" + (d / "calls").read_text(), "a global sync in the start path"
    # The once-per-start ready row: the start's own duration, the mark's write and the
    # transmit opportunity the AP advertised for the phone's best-effort traffic (32 us units).
    assert re.search(r"waa-ap: ready at uptime [0-9.]+, .* start_ms=\d+ mark_ms=\d+ txop_be=94 low_ack=0 uapsd=0\n", rows), rows
    assert (d / TRY).exists() is False
    assert config_rows(rows) == ["hostapd_config profile=tuned reason=first-choice"], rows
    assert start_row(rows).endswith(" tuned_mark=0 refused=0"), rows
    assert config.splitlines()[-4:] == tuned_lines, config
    assert (d / "hostapd-configs").read_text() == "tuned\n"
    assert not (d / MARK).exists() and not (d / TRY).exists()
    plain = "\n".join(config.splitlines()[:-4]) + "\n"

    # An earlier start did not survive its tuned radio start (the CMU died there: the mark it wrote
    # before the start is still on flash): this start uses plain and does not try tuned again.
    # (An empty mark, as an older build or a power cut can leave it, counts as one unfinished try.)
    (d / TRY).write_text("")
    rows, config = session(d, env)
    assert (d / "hostapd-configs").read_text() == "plain\n"
    assert config == plain, config
    assert config_rows(rows) == ["hostapd_config profile=plain reason=tuned-unfinished",
                                 "hostapd_config try=retry-next unfinished=1"], rows
    # That plain start reached ready: the next start tries tuned once more (adv14 B-3: one
    # SIGKILL or ignition-off inside a tuned start must not turn tuned off until INSTALL).
    assert (d / TRY).read_text() == "1 retry\n"
    rows, config = session(d, env)
    assert config_rows(rows) == ["hostapd_config profile=tuned reason=tuned-retry"], rows
    assert config.splitlines()[-4:] == tuned_lines, config
    assert not (d / TRY).exists(), rows   # it finished: the count starts again
    # adv14c A1: a retry that reaches ready flushes the mark as cleared ("0") before the unlink.
    # When that write fails, the row says the 2 on flash can come back with a power cut; the
    # unlink still runs.
    (d / TRY).write_text("1 retry\n")
    (d / "bin/dd").write_text('#!/bin/sh\nin=$(cat)\n[ "$in" != 0 ] || exit 1\n'
                              'printf "%s\\n" "$in" | /bin/dd "$@"\n')
    (d / "bin/dd").chmod(0o755)
    rows, config = session(d, env)
    assert config_rows(rows) == ["hostapd_config profile=tuned reason=tuned-retry",
                                 "hostapd_config try=clear-unflushed unfinished=2"], rows
    assert not (d / TRY).exists(), rows
    (d / "bin/dd").unlink()

    # A CMU that really dies in a tuned start (here the worker's whole group is killed while the
    # tuned hostapd waits for ENABLED, as an ignition-off or a hang would leave it): no trap runs.
    def killed_tuned_start():
        (d / "refuse-tuned").write_text("HT_SCAN")
        (d / "hostapd-configs").unlink(missing_ok=True)
        p = subprocess.Popen([ap, "up", "6", "5288"], env=dict(env, WAA_AP_READY_ROUNDS="30"),
                             stdin=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True, start_new_session=True)
        p.stdin.write(CREDS)
        p.stdin.close()
        wait_worker(p, (d / "hostapd-configs").exists, "the tuned hostapd")
        os.killpg(p.pid, signal.SIGKILL)
        p.wait(10)
        r = subprocess.run([ap, "down"], env=env, capture_output=True, text=True, timeout=30)
        assert r.returncode == 0, r.stderr
        (d / "refuse-tuned").unlink()
        assert (d / "hostapd-configs").read_text() == "tuned\n"

    killed_tuned_start()
    assert (d / TRY).read_text() == "1\n"
    rows, config = session(d, env)
    assert config_rows(rows) == ["hostapd_config profile=plain reason=tuned-unfinished",
                                 "hostapd_config try=retry-next unfinished=1"], rows
    killed_tuned_start()   # the retry dies too: the second unfinished try
    assert (d / TRY).read_text() == "2\n"
    # From here plain for good (until INSTALL removes the mark): no start loops on a unit that
    # dies on tuned, at most two such starts in all.
    for _ in range(2):
        rows, config = session(d, env)
        assert (d / "hostapd-configs").read_text() == "plain\n"
        assert config_rows(rows) == ["hostapd_config profile=plain reason=tuned-unfinished",
                                     "hostapd_config try=kept unfinished=2"], rows
        assert (d / TRY).read_text() == "2\n"
    (d / TRY).unlink()

    # The mark cannot be written (a directory in its place): tuned is not tried at all.
    (d / TRY).mkdir()
    rows, config = session(d, env)
    assert (d / "hostapd-configs").read_text() == "plain\n"
    assert config == plain, config
    assert config_rows(rows) == ["hostapd_config profile=plain reason=no-try-record"], rows
    # ... and the scan, which the mark would have covered, is not run without it (adv14b2 codex A2).
    assert "waa-ap: radio_scan n/a why=no-mark ms=-\n" in rows, rows
    (d / TRY).rmdir()
    # adv14c O1: the write fails but leaves a file behind (an fsync error after the text was
    # written; ENOSPC after the truncation). The start is plain (no-try-record) and removes what
    # it left, so a leftover 2 cannot keep every later start plain without a scan until INSTALL.
    hook = d / "bin/dd"
    for entry, leaves in (("1 retry\n", '/bin/dd "$@"'), ("", 'for a do case $a in of=*) : > "${a#of=}";; esac; done')):
        if entry:
            (d / TRY).write_text(entry)
        hook.write_text(f'#!/bin/sh\n{leaves}\nexit 1\n')
        hook.chmod(0o755)
        rows, config = session(d, env)
        assert config == plain, config
        assert config_rows(rows) == ["hostapd_config try=cleared reason=write-failed",
                                     "hostapd_config profile=plain reason=no-try-record"], rows
        assert "waa-ap: radio_scan n/a why=no-mark ms=-\n" in rows, rows
        assert not (d / TRY).exists(), rows
        hook.unlink()
        rows, config = session(d, env)
        assert config_rows(rows) == ["hostapd_config profile=tuned reason=first-choice"], rows
    # ... and when that removal fails too (here the directory turns read-only), the row says so.
    hook.write_text('#!/bin/sh\n/bin/dd "$@"\nchmod 500 "$WAA_STATE"\nexit 1\n')
    hook.chmod(0o755)
    rows, config = session(d, env)
    (d / "state").chmod(0o700)
    assert config_rows(rows) == ["hostapd_config try=left reason=write-failed",
                                 "hostapd_config profile=plain reason=no-try-record"], rows
    hook.unlink()
    (d / TRY).unlink()

    # hostapd exits with the tuned lines: the same start runs the plain file,
    # byte for byte, and the unit remembers it.
    (d / "refuse-tuned").write_text("exit")
    rows, config = session(d, env)
    assert (d / "hostapd-configs").read_text() == "tuned\nplain\n"
    assert config == plain, config
    assert config_rows(rows) == ["hostapd_config profile=tuned reason=first-choice",
                                 "hostapd_config profile=plain reason=tuned-exited",
                                 "hostapd_config remembered=plain"], rows
    assert "hostapd exited status=1" in rows, rows
    # The tuned try leaves its evidence before the plain one starts.
    assert rows.index("hostapd raw_state=") < rows.index("profile=plain"), rows
    assert (d / MARK).exists() and oct((d / MARK).stat().st_mode & 0o777) == "0o600"
    assert not (d / TRY).exists()
    assert "fallback-secret-1" not in (d / MARK).read_text()

    # The next start goes straight to plain and says why.
    rows, config = session(d, env)
    assert (d / "hostapd-configs").read_text() == "plain\n"
    assert config == plain, config
    assert config_rows(rows) == ["hostapd_config profile=plain reason=remembered"], rows
    assert start_row(rows).endswith(" tuned_mark=0 refused=1"), rows
    assert re.search(r"waa-ap: ready at uptime [0-9.]+, .* start_ms=\d+ mark_ms=- txop_be=0 low_ack=0 uapsd=0\n", rows), rows

    # hostapd runs with the tuned lines but never reports ENABLED: after the
    # readiness rounds the tuned hostapd is stopped and plain starts.
    (d / MARK).unlink()
    (d / "refuse-tuned").write_text("HT_SCAN")
    rows, config = session(d, env)
    assert (d / "hostapd-configs").read_text() == "tuned\nplain\n"
    assert config == plain, config
    assert config_rows(rows) == ["hostapd_config profile=tuned reason=first-choice",
                                 "hostapd_config profile=plain reason=tuned-not-enabled state=HT_SCAN",
                                 "hostapd_config remembered=plain"], rows
    assert (d / MARK).exists()

    # The record cannot be written (here a directory in its place, which also
    # holds for root): the AP still comes up plain and says so.
    (d / MARK).unlink()
    (d / MARK).mkdir()
    rows, config = session(d, env)
    assert config == plain, config
    assert config_rows(rows)[-1] == "hostapd_config remembered=no", rows
    # The try mark is then the only record of the refusal: it stays (adv13b
    # finding 2: it was removed, and the next start tried the refused file again).
    assert (d / TRY).exists(), rows
    # It says "given up" (2), so no later start tries the refused file as a retry either.
    assert (d / TRY).read_text() == "2\n", rows
    (d / MARK).rmdir()
    rows, config = session(d, env)
    assert (d / "hostapd-configs").read_text() == "plain\n"
    assert config_rows(rows) == ["hostapd_config profile=plain reason=tuned-unfinished",
                                 "hostapd_config try=kept unfinished=2"], rows
    assert start_row(rows).endswith(" tuned_mark=1 refused=0"), rows
    (d / TRY).unlink()

    # Remembered plain that fails too: no second fallback, the old failure path.
    (d / "refuse-tuned").unlink()
    (d / MARK).write_text("")
    (d / "fail-hostapd").touch()
    (d / "hostapd-configs").unlink()
    r = subprocess.run([ap, "up", "6", "5288"], env=env, input=CREDS, text=True,
                       capture_output=True, timeout=60)
    assert r.returncode and "hostapd exited during readiness" in r.stderr, r.stderr
    assert (d / "hostapd-configs").read_text() == "plain\n"
    assert config_rows(r.stderr) == ["hostapd_config profile=plain reason=remembered"], r.stderr
    (d / "fail-hostapd").unlink()
    assert not (d / "ap/hostapd.conf").exists() and not (d / "ap/hostapd.plain").exists()
    # Stop requests around the tuned try (TURN OFF, SAVE LOGS, an INSTALL's stop:
    # the owner can press INSTALL at 45-51 s, the radio starts at about 50 s).
    (d / MARK).unlink(missing_ok=True)
    # The mark is written and flushed by dd conv=fsync (the car's BusyBox 1.19.2 dd has it).
    hook = d / "bin/dd"
    # (only at the try mark's write, the start's one durable write)
    hook.write_text('#!/bin/sh\ncase "$*" in *ap-tuned-try*) [ ! -f "$FIXTURE/stop-at-sync" ] || '
                    'touch "$WAA_AP_RUN/stop";; esac\nexec /bin/dd "$@"\n')
    hook.chmod(0o755)
    # (adv13b finding 1) A stop that arrives while the try mark is flushed (now before the scan):
    # no scan, nothing on wlan0, no child launched at all.
    (d / "stop-at-sync").touch()
    before = (d / "calls").read_text()
    rows = stopped_start(d, env)
    assert "waa-ap: starting radio" not in rows, rows
    later = (d / "calls").read_text()[len(before):]
    assert "wlan0 scan" not in later and "ip addr add" not in later, later
    assert not (d / "hostapd-configs").exists() and "\nhostapd " not in "\n" + later, later
    assert "\nudhcpd " not in "\n" + later, later
    # The mark this worker made goes again: an orderly stop proves the CMU
    # survived (the start never even launched tuned).
    assert not (d / TRY).exists(), rows
    assert "waa-ap: hostapd_config try=cleared reason=stopped\n" in rows, rows
    (d / "stop-at-sync").unlink()
    # A stop while the tuned AP waits for ENABLED (the INSTALL case: the owner
    # presses INSTALL at 45-51 s, the radio starts at about 50 s): the mark goes,
    # tuned stays the first choice.
    env["WAA_AP_READY_ROUNDS"] = "30"
    (d / "refuse-tuned").write_text("HT_SCAN")
    (d / "stop-on-status").touch()
    rows = stopped_start(d, env)
    assert (d / "hostapd-configs").read_text() == "tuned\n", rows
    assert "stopped while waiting for the AP" in rows, rows
    assert not (d / TRY).exists() and "try=cleared reason=stopped" in rows, rows
    (d / "stop-on-status").unlink()
    (d / "refuse-tuned").unlink()
    rows, config = session(d, env)
    assert config_rows(rows) == ["hostapd_config profile=tuned reason=first-choice"], rows
    # The same stop on a start that found an earlier mark: that mark is evidence, it stays.
    (d / TRY).write_text("")
    (d / "stop-on-status").touch()
    rows = stopped_start(d, env)
    assert (d / "hostapd-configs").read_text() == "plain\n", rows
    assert (d / TRY).exists() and "try=cleared" not in rows, rows
    (d / "stop-on-status").unlink()
    (d / TRY).unlink()
    # A stop that comes once the tuned try has failed (while the tuned hostapd is
    # stopped for the fallback): the plain file is not launched.
    env["WAA_AP_READY_ROUNDS"] = "3"
    (d / "refuse-tuned").write_text("HT_SCAN")
    (d / "stop-on-term").touch()
    rows = stopped_start(d, env)
    assert (d / "hostapd-configs").read_text() == "tuned\n", rows
    assert "waa-ap: stopped before the radio start profile=plain\n" in rows, rows
    # Tuned already failed on this start: the mark stays (the refusal was not recorded).
    assert (d / TRY).exists() and "try=cleared" not in rows, rows
    (d / "stop-on-term").unlink()
    (d / "refuse-tuned").unlink()
    (d / TRY).unlink()
    # A stop request that arrives once hostapd has journalled itself, before DHCP: no DHCP is
    # launched (the same check as before hostapd), the release is orderly, the mark goes.
    (d / "stop-at-hostapd").touch()
    before = (d / "calls").read_text()
    rows = stopped_start(d, env)
    later = (d / "calls").read_text()[len(before):]
    assert "waa-ap: stopped before the DHCP start profile=tuned\n" in rows, rows
    assert "\nhostapd " in "\n" + later and "\nudhcpd " not in "\n" + later, later
    assert not (d / TRY).exists() and "try=cleared reason=stopped" in rows, rows
    (d / "stop-at-hostapd").unlink()
    # A fault exit during the tuned try that is not the tuned file's (DHCP fails): the worker's
    # EXIT trap ran, so the CMU survived the tuned start: the mark goes (adv14 B-3; before, it
    # stayed and every later start was plain until the next INSTALL).
    (d / "fail-dhcp").touch()
    r = subprocess.run([ap, "up", "6", "5288"], env=env, input=CREDS, text=True, capture_output=True, timeout=60)
    assert r.returncode == 1 and "DHCP exited during readiness" in r.stderr, r.stderr
    assert not (d / TRY).exists() and "waa-ap: hostapd_config try=cleared reason=exit rc=1\n" in r.stderr, r.stderr
    (d / "fail-dhcp").unlink()
    hook.unlink()
    assert "\nsync\n" not in "\n" + (d / "calls").read_text(), "a global sync in the start path"

    # The U-APSD arm (README "U-APSD arm"): the daemon passes the boot's arm (daemon/arm.c). B is the same
    # file and one line more; the ready row says which is in force.
    benv = dict(env, WAA_AP_ARM="b")
    uapsd = "uapsd_advertisement_enabled=1"
    rows, config = session(d, benv)
    assert config.splitlines()[-5:] == tuned_lines + [uapsd], config
    assert (d / "hostapd-configs").read_text() == "tuned+uapsd\n"
    assert re.search(r"waa-ap: ready at uptime [0-9.]+, .* txop_be=94 low_ack=0 uapsd=1\n", rows), rows
    assert "radio_arm" not in rows and config_rows(rows) == ["hostapd_config profile=tuned reason=first-choice"], rows
    # an arm word ap.sh does not know is A
    rows, config = session(d, dict(env, WAA_AP_ARM="x"))
    assert uapsd not in config and "uapsd=0\n" in rows, rows
    # B refused (hostapd exits with the line, or never reports ENABLED): the same start runs A, the same
    # profile without the line; one row tells the daemon, which retires B. Tuned is not blamed: no refusal
    # record, no mark left.
    for refusal, why in (("exit", "exited"), ("HT_SCAN", "not-enabled state=HT_SCAN")):
        (d / "refuse-uapsd").write_text(refusal)
        rows, config = session(d, benv)
        assert (d / "hostapd-configs").read_text() == "tuned+uapsd\ntuned\n", rows
        assert config.splitlines()[-4:] == tuned_lines and uapsd not in config, config
        assert f"waa-ap: radio_arm abandoned=b why={why}\n" in rows, rows
        assert config_rows(rows) == ["hostapd_config profile=tuned reason=first-choice"], rows
        assert "uapsd=0\n" in rows and not (d / MARK).exists() and not (d / TRY).exists(), rows
        # B's evidence comes before A starts
        assert rows.index("hostapd raw_state=") < rows.index("radio_arm abandoned=b"), rows
    # B on a unit that remembers plain: plain plus the line; refused, plain without it
    (d / MARK).write_text("tuned-exited\n")
    (d / "refuse-uapsd").write_text("exit")
    rows, config = session(d, benv)
    assert (d / "hostapd-configs").read_text() == "plain+uapsd\nplain\n", rows
    assert config == plain and "waa-ap: radio_arm abandoned=b why=exited\n" in rows, (config, rows)
    (d / "refuse-uapsd").unlink()
    rows, config = session(d, benv)
    assert config == plain + uapsd + "\n" and "uapsd=1\n" in rows, config
    (d / MARK).unlink()
    # A recovery start (the last tuned start did not finish; or its mark cannot be written) runs the file
    # the car has run, without the line, and says so; the daemon counts it as A.
    (d / TRY).write_text("")
    rows, config = session(d, benv)
    assert config == plain and "waa-ap: radio_arm applied=a why=recovery\n" in rows, (config, rows)
    assert (d / "hostapd-configs").read_text() == "plain\n"
    (d / TRY).unlink()
    (d / TRY).mkdir()
    rows, config = session(d, benv)
    assert config == plain and "waa-ap: radio_arm applied=a why=no-try-record\n" in rows, (config, rows)
    (d / TRY).rmdir()
    # B whose A fails too: the tuned->plain fallback as before (here the tuned lines are refused as well)
    (d / "refuse-uapsd").write_text("exit")
    (d / "refuse-tuned").write_text("exit")
    rows, config = session(d, benv)
    assert (d / "hostapd-configs").read_text() == "tuned+uapsd\ntuned\nplain\n", rows
    assert config == plain, config
    assert config_rows(rows) == ["hostapd_config profile=tuned reason=first-choice",
                                 "hostapd_config profile=plain reason=tuned-exited",
                                 "hostapd_config remembered=plain"], rows
    (d / "refuse-uapsd").unlink()
    (d / "refuse-tuned").unlink()
    (d / MARK).unlink()

    # Challenger N1's channel part (README "Challenger parts in the AP start"): "up 1" with c in WAA_AP_ARM starts
    # on channel 1; "status" says so.
    cenv = dict(env, WAA_AP_ARM="c")
    rows, config = session(d, cenv, "1")
    assert "\nchannel=1\n" in config and "radio_arm" not in rows, (config, rows)
    assert "channel=1\nfrequency_mhz=2412\n" in session.status, session.status
    assert (d / "hostapd-configs").read_text() == "tuned+ch1\n"
    # refused on channel 1: the same start runs channel 6 (and the request journal follows); one row
    for refusal, why in (("exit", "exited"), ("HT_SCAN", "not-enabled state=HT_SCAN")):
        (d / "refuse-ch1").write_text(refusal)
        rows, config = session(d, cenv, "1")
        assert (d / "hostapd-configs").read_text() == "tuned+ch1\ntuned\n", rows
        assert "\nchannel=6\n" in config and f"waa-ap: radio_arm abandoned=c why={why}\n" in rows, (config, rows)
        assert "channel=6\nfrequency_mhz=2437\n" in session.status, session.status
        assert config_rows(rows) == ["hostapd_config profile=tuned reason=first-choice"], rows
        assert not (d / MARK).exists(), rows
    (d / "refuse-ch1").unlink()
    # without c, channel 1 is the owner's own request: no fallback, the old failure path
    (d / "refuse-ch1").write_text("exit")
    r = subprocess.run([ap, "up", "1", "5288"], env=env, input=CREDS, text=True, capture_output=True, timeout=90)
    assert r.returncode and "radio_arm" not in r.stderr, r.stderr
    (d / "refuse-ch1").unlink()
    (d / MARK).unlink(missing_ok=True)
    (d / TRY).unlink(missing_ok=True)   # (that failed tuned try keeps its mark: the next start would be a recovery)
    # both parts (b and c) fall back together: abandoned=bc
    (d / "refuse-ch1").write_text("exit")
    rows, config = session(d, dict(env, WAA_AP_ARM="bc"), "1")
    assert "waa-ap: radio_arm abandoned=bc why=exited\n" in rows and uapsd not in config and "\nchannel=6\n" in config, rows
    (d / "refuse-ch1").unlink()
    # a recovery start runs OLD: channel 6, no line
    (d / TRY).write_text("")
    rows, config = session(d, cenv, "1")
    assert "\nchannel=6\n" in config and "waa-ap: radio_arm applied=a why=recovery\n" in rows, (config, rows)
    (d / TRY).unlink(missing_ok=True)
print("PASS tuned AP configuration, same-start fallback to the plain one, remembered refusal, stops around the tuned try, the U-APSD and channel-1 parts and their same-start fallback to OLD")
