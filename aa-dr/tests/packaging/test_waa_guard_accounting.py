"""A wireless boot must not be able to take the product down (adv3 opus-a R1).

The host build of the real guard (test_waa_install.setUpModule) on the
installed fixture tree:
- A1 (owner 2026-11-22): the start after menu 1 is wireless.
- A2: an SM reset in a wireless boot is the wireless part's
  (previous=failed_wireless) only: it leaves the product's count alone, and
  (owner 2026-12-05, wireless on every boot) the next boot is wireless again,
  with no latch file. An ordinary boot's reset is counted by the product's
  one rule (2026-12-06: two in a row trip), also right after wireless resets.
Taken over from adv3/opus-a test_opusa_probation.py, adapted.
"""
import re
import subprocess
import unittest
from pathlib import Path

import test_waa_install as w


def setUpModule():
    w.setUpModule()


def tearDownModule():
    w.tearDownModule()


def state(base):
    text = (base / 'guard/persist-state').read_text()
    return dict(line.split('=', 1) for line in text.splitlines()[1:])


class Accounting(w.WithGuard):
    def selected(self, n):
        """Boot n: the owned autostart block selects (nothing follows since 2026-12-06)."""
        self.boot(n)
        r = self.guard_call('select', '/jci/sm/sm.conf')
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        return Path(r.stdout.strip()).read_text()

    def reset_report(self, n):
        (self.root / 'data/dmesg.out').write_text('[ 40.0] reset report %d\n' % n)

    def test_the_start_after_install_is_wireless(self):
        """Owner 2026-11-22: the start after INSTALL (and its TURN ON) is
        wireless at once."""
        self.menu1(probation=True)                     # boot 0: install, enable, turned on
        self.assertEqual(self.outcome(self.script('waa_arm.sh')), (0, 'waa_arm_result=already_pending'))   # INSTALL turned it on
        self.assertEqual(self.selected(1), self.i.candidate())
        self.assertEqual(self.selected(2), self.i.candidate())
        self.assertEqual((state(self.base)['probation'], state(self.base)['tripped']), ('no', 'no'))

    def test_wireless_resets_leave_the_product_running(self):
        # Boot 1 is the (wireless) start after INSTALL; boots 2 to 4 are
        # wireless and each ends in an SM board reset. Owner 2026-12-05: every
        # next boot is wireless again, no latch is written, AA DR's count
        # never moves for them.
        fence = self.root / 'data_persist/waa/disable-next-start'
        self.menu1(probation=True)                     # INSTALL turns it on
        self.selected(1)
        self.assertEqual(self.selected(2), self.i.candidate())
        before = state(self.base)
        for n in (2, 3, 4):
            self.reset_report(n)                       # boot n ends in an SM board reset
            self.assertEqual(self.selected(n + 1), self.i.candidate())
            after = state(self.base)
            self.assertEqual((after['tripped'], after['previous'], after['fail_count']),
                             ('no', 'failed_wireless', before['fail_count']))
            self.assertFalse(fence.exists())
        st = self.guard_call('status').stdout
        self.assertIn('persist=enabled\n', st)
        self.assertIn('waa_state=ok\n', st)
        # The product at fault resets in an ordinary boot (wireless turned
        # off): that one is counted by the product's rule.
        self.owner_off()
        self.selected(6)                               # boot 5's (wireless) judged: no reset
        plain = state(self.base)
        self.reset_report(6)
        self.selected(7)
        again = state(self.base)
        self.assertEqual(again['previous'], 'failed_reset')
        self.assertEqual(int(again['fail_count']), int(plain['fail_count']) + 1)

    def test_a_latch_an_older_release_left_does_not_stop_wireless(self):
        """v1.6.13 and earlier latched /data_persist/waa/disable-next-start
        after two resets in wireless boots (until a verified SAVE LOGS). Owner
        2026-12-05: such a file no longer stops the next boot; it stays as
        evidence (SAVE LOGS still exports it)."""
        latch = self.root / 'data_persist/waa/disable-next-start'
        self.menu1(probation=True)                     # INSTALL turns it on
        self.selected(1)
        latch.write_text('reason=reset-in-wireless-boot boot=30000003-1234-4234-8234-0123456789ab\n')
        latch.chmod(0o600)
        self.assertEqual(self.selected(2), self.i.candidate())
        self.assertEqual(self.selected(3), self.i.candidate())
        self.assertTrue(latch.exists())
        self.assertEqual(self.outcome(self.script('waa_arm.sh', '--cancel')), (0, 'waa_arm_result=canceled'))
        canonical = (self.base / 'guard/normal.trial').read_text().replace(w.imu.ARG, '')
        self.assertEqual(self.selected(4), canonical)

    def test_ordinary_reset_accounting(self):
        # Without wireless, the product's one rule (2026-12-06): a new SM
        # reset report after the selection in two boots in a row trips, also
        # right after INSTALL; a boot without one resets the count.
        self.menu1(probation=True)
        self.owner_off()                               # without wireless
        self.selected(1)
        self.reset_report(1)
        self.selected(2)
        s = state(self.base)
        self.assertEqual((s['previous'], s['fail_count'], s['tripped']), ('failed_reset', '1', 'no'))
        self.selected(3)                               # boot 2 ended without a report
        s = state(self.base)
        self.assertEqual((s['previous'], s['fail_count'], s['tripped']), ('confirmed', '0', 'no'))
        self.reset_report(3)
        self.selected(4)
        self.reset_report(4)
        self.boot(5)
        r = self.guard_call('select', '/jci/sm/sm.conf')
        self.assertEqual((r.returncode, r.stdout), (2, ''))
        s = state(self.base)
        self.assertEqual((s['previous'], s['fail_count'], s['tripped']), ('failed_reset', '2', 'reset_reports'))
        self.assertFalse((self.root / 'data_persist/waa/disable-next-start').exists())


class Launcher(Accounting):
    def test_declined_authorization_boot_records_nothing(self):
        # adv3 opus-a R2 / fix A3: a boot whose authorization was declined
        # (waa-last committed=no) ran the canonical configuration; the launcher
        # exits without the "wireless configuration selected" record.
        self.menu1()
        self.selected(1)
        (self.base / 'guard/waa-on').write_text('garbage\n')
        (self.base / 'guard/waa-on').chmod(0o600)
        self.boot(2)
        r = self.guard_call('select', '/jci/sm/sm.conf')
        self.assertEqual(r.returncode, 0, r.stderr)
        trial = r.stdout.strip()[len(str(self.root)):]
        self.assertIn('committed=no\nreason=on_invalid\n', (self.base / 'guard/waa-last').read_text())
        before = w.tree(self.root)
        r = subprocess.run(['sh', str(self.base / 'tools/start_waa.sh'), '--worker', trial], env=self.env,
                           capture_output=True, text=True, stdin=subprocess.DEVNULL, timeout=60)
        self.assertEqual(r.returncode, 0, r.stderr)
        after = w.tree(self.root)
        self.assertEqual(sorted(k for k in set(before) | set(after) if before.get(k) != after.get(k)), [])


def load_tests(loader, tests, pattern):
    # Only this file's cases, not the ones Accounting inherits from WithGuard.
    return unittest.TestSuite(cls(n) for cls in (Accounting, Launcher) for n in cls.__dict__ if n.startswith('test_'))


if __name__ == '__main__':
    unittest.main()
