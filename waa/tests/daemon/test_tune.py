"""Thin-stream TCP recovery for the length of a wireless session (daemon/tune.c).

fps-20261123 (fable REPORT A1): the CMU's small replies to the phone (the
per-frame video acknowledgements) are a thin stream; a lost one waits for
three duplicate acknowledgements or the retransmission timer (200 ms and
more), and the phone's video window waits with it. The daemon sets
tcp_thin_dupack and tcp_thin_linear_timeouts to 1 once projection is active
and writes back what it read at every end. The fixture's fake /proc root
(WAA_PROC) holds the two files; the note with the original values lives in
WAA_VAR_RUN (on the car /var/run, a tmpfs: /var -> /tmp/var in the stock
rootfs).
"""

import os
from pathlib import Path
import signal
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent))
import test_daemon  # takes the daemon command line from sys.argv

wait_for = test_daemon.wait_for
KNOBS = ("tcp_thin_dupack", "tcp_thin_linear_timeouts")


class Tune(test_daemon.Trial):
    def sysctls(self, dupack="0", linear="1"):
        """The two kernel files with distinct values, so a restore cannot be a guess."""
        d = self.proc.parent / "sys/net/ipv4"
        d.mkdir(parents=True, exist_ok=True)
        for name, value in zip(KNOBS, (dupack, linear)):
            (d / name).write_text(value + "\n")
        return d

    def values(self):
        d = self.proc.parent / "sys/net/ipv4"
        return tuple((d / name).read_text().strip() if (d / name).exists() else None
                     for name in KNOBS)

    def note(self):
        return self.ap / "waa-tcp-tune"  # WAA_VAR_RUN of the fixture

    def session(self):
        self.start()
        master, link = self.connect()
        self.addCleanup(os.close, master)
        tcp = self.happy(link)
        self.logged("projection_activated")
        return tcp

    def rows(self):
        return [row.split(" ", 1)[1] for row in self.log().splitlines() if " tcp_tune " in row]

    def test_applied_at_activation_and_restored_at_session_end(self):
        self.sysctls()
        tcp = self.session()
        self.logged("tcp_tune thin=1/1 was=0/1")
        self.assertEqual(self.values(), ("1", "1"))
        self.assertTrue(self.note().exists())
        # After projection_activated, so a reader knows the tuning covers the session's minutes.
        log = self.log()
        self.assertLess(log.index("projection_activated"), log.index("tcp_tune thin=1/1"))
        tcp.close()
        self.logged("finish reason=disconnected")
        self.logged("tcp_tune restored=0/1 why=disconnected")
        self.assertEqual(self.values(), ("0", "1"))
        self.assertFalse(self.note().exists())
        self.assertEqual(self.rows(), ["tcp_tune thin=1/1 was=0/1",
                                       "tcp_tune restored=0/1 why=disconnected"])

    def test_restored_at_sigterm(self):
        self.sysctls()
        self.session()
        self.logged("tcp_tune thin=1/1 was=0/1")
        self.stop_daemon()
        self.assertEqual(self.daemon.returncode, 0)
        self.assertIn("tcp_tune restored=0/1 why=sigterm", self.log())
        self.assertEqual(self.values(), ("0", "1"))
        self.assertFalse(self.note().exists())

    def test_restored_at_stop_marker(self):
        self.sysctls()
        self.session()
        self.logged("tcp_tune thin=1/1 was=0/1")
        (self.state / "daemon.stop").mkdir()
        self.assertEqual(self.daemon.wait(9), 0)
        self.assertIn("tcp_tune restored=0/1 why=stop-marker", self.log())
        self.assertEqual(self.values(), ("0", "1"))
        self.assertFalse(self.note().exists())

    def test_killed_daemon_is_restored_by_the_next_start(self):
        self.sysctls()
        self.session()
        self.logged("tcp_tune thin=1/1 was=0/1")
        self.daemon.kill()
        self.daemon.wait(5)
        self.assertEqual(self.values(), ("1", "1"))
        self.assertTrue(self.note().exists())
        self.start(bus=False)
        self.logged("tcp_tune restored=0/1 why=previous-daemon")
        self.assertEqual(self.values(), ("0", "1"))
        self.assertFalse(self.note().exists())
        log = self.log()
        self.assertLess(log.rindex("startup boot="), log.index("why=previous-daemon"))

    def test_stop_invocation_restores_a_killed_daemons_values(self):
        # The launcher's stop path runs a fresh daemon with the stop marker in place.
        self.sysctls()
        self.session()
        self.logged("tcp_tune thin=1/1 was=0/1")
        self.daemon.kill()
        self.daemon.wait(5)
        (self.state / "daemon.stop").mkdir()
        self.start(bus=False, ready=False)
        self.daemon.wait(15)
        self.assertIn("tcp_tune restored=0/1 why=previous-daemon", self.log())
        self.assertEqual(self.values(), ("0", "1"))
        self.assertFalse(self.note().exists())

    def test_failed_restore_keeps_the_originals_for_the_next_session(self):
        # adv14 C-1: a daemon killed with the knobs set leaves 1/1 and the note "0 1"; the next
        # daemon's restore fails (here the files are read-only while it starts), so the note
        # stays and the knobs read 1/1. Its session must take the originals from that note, not
        # read 1/1 from /proc as the originals and overwrite the note: the boot's true values
        # would be lost.
        d = self.sysctls("1", "1")
        self.note().write_text("0 1\n")
        for name in KNOBS:
            (d / name).chmod(0o444)
        self.start()
        self.logged("tcp_tune restore=failed want=0/1 why=previous-daemon")
        self.assertEqual(self.note().read_text(), "0 1\n")
        for name in KNOBS:
            (d / name).chmod(0o644)
        master, link = self.connect()
        self.addCleanup(os.close, master)
        tcp = self.happy(link)
        self.logged("tcp_tune thin=1/1 was=0/1 from=note")
        self.assertEqual(self.values(), ("1", "1"))
        self.assertEqual(self.note().read_text(), "0 1\n")
        tcp.close()
        self.logged("tcp_tune restored=0/1 why=disconnected")
        self.assertEqual(self.values(), ("0", "1"))
        self.assertFalse(self.note().exists())

    def test_absent_files_change_nothing(self):
        tcp = self.session()
        self.logged("tcp_tune n/a why=absent")
        self.assertEqual(self.values(), (None, None))
        self.assertFalse(self.note().exists())
        tcp.close()
        self.logged("finish reason=disconnected")
        self.stop_daemon()
        self.assertEqual(self.rows(), ["tcp_tune n/a why=absent"])
        self.assertFalse((self.proc.parent / "sys/net/ipv4").exists())

    def test_one_absent_file_changes_nothing(self):
        d = self.sysctls()
        (d / KNOBS[1]).unlink()
        self.session()
        self.logged("tcp_tune n/a why=absent")
        self.assertEqual(self.values(), ("0", None))
        self.assertFalse(self.note().exists())

    def test_read_only_file_changes_nothing(self):
        d = self.sysctls()
        (d / KNOBS[1]).chmod(0o444)
        self.assertFalse(os.access(d / KNOBS[1], os.W_OK), "the fixture needs a non-root user")
        tcp = self.session()
        self.logged("tcp_tune n/a why=read-only")
        self.assertEqual(self.values(), ("0", "1"))
        self.assertFalse(self.note().exists())
        tcp.close()
        self.logged("finish reason=disconnected")
        self.stop_daemon()
        self.assertEqual(self.rows(), ["tcp_tune n/a why=read-only"])

    def test_no_note_no_change(self):
        # Without a place for the original values nothing is changed: a later
        # start could not know what to write back.
        self.sysctls()
        self.note().mkdir()
        self.session()
        self.logged("tcp_tune n/a why=note")
        self.assertEqual(self.values(), ("0", "1"))


if __name__ == "__main__":
    suite = unittest.TestLoader().loadTestsFromNames(
        [f"{Tune.__name__}.{name}" for name in Tune.__dict__ if name.startswith("test_")],
        sys.modules[__name__])
    ok = unittest.TextTestRunner(verbosity=2).run(suite).wasSuccessful()
    sys.exit(not (ok and test_daemon.no_fixture_leftovers()))
