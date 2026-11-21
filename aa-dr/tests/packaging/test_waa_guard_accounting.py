"""A wireless boot must not be able to take the product down (adv3 opus-a R1).

The host build of the real guard (test_waa_install.setUpModule) on the
installed fixture tree:
- A1: no TURN ON while the product is in probation; the boot after menu 1
  that is confirmed ends it for this boot already. With the setting on, a
  probation boot (an update) is normal; the next one is wireless again.
- A2: an SM reset in a wireless boot latches the WIRELESS fence and leaves the
  product's counters, recent-reset window and probation alone; the next boot
  is the product. An ordinary boot's reset is counted exactly as before, also
  right after a wireless reset.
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
    def selected(self, n, confirm=True):
        """Boot n: the owned autostart block selects; 90 s later `confirm`."""
        self.boot(n)
        r = self.guard_call('select', '/jci/sm/sm.conf')
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        trial = r.stdout.strip()
        if confirm:
            proc = self.root / 'proc/266'
            proc.mkdir(parents=True, exist_ok=True)
            (proc / 'cmdline').write_bytes(b'\0'.join([b'/jci/sm/sm', b'-f', trial[len(str(self.root)):].encode()]) + b'\0')
            self.assertEqual(self.guard_call('confirm').returncode, 0)
        return Path(trial).read_text()

    def reset_report(self, n):
        (self.root / 'data/dmesg.out').write_text('[ 40.0] reset report %d\n' % n)

    def test_no_wireless_in_probation_until_a_confirmed_boot(self):
        """Round 8 G4: TURN ON is accepted in probation (right after INSTALL);
        the selection keeps every start normal until one was confirmed."""
        self.menu1(probation=True)                     # boot 0: install + enable
        self.assertEqual(self.outcome(self.script('waa_arm.sh')), (0, 'waa_arm_result=armed'))
        canonical = (self.base / 'guard/normal.trial').read_text().replace(w.imu.ARG, '')
        self.assertEqual(self.selected(1, confirm=False), canonical)   # boot 1: probation, not confirmed
        self.assertEqual(self.selected(2), canonical)                  # still probation; confirmed ("2 minutes")
        self.assertEqual(state(self.base)['probation'], 'yes')         # cleared only at the next select
        self.assertEqual(self.selected(3), self.i.candidate())         # the start after it: wireless

    def test_wireless_reset_in_probation_leaves_the_product_running(self):
        # opus-a's sequence, with the procedure A1 now enforces: boot 1 is the
        # confirmed product boot, boot 2 is wireless AND still nominally in
        # probation (evaluate() clears it only at boot 2's own select). Round 9
        # P2 (owner 2026-11-22): the wireless part follows AA DR's own reset
        # rules: one reset (mark W) changes nothing, two without a confirmed
        # start between latch it. AA DR's counters never move for them.
        self.menu1(probation=True)
        self.selected(1)
        self.assertEqual(self.outcome(self.script('waa_arm.sh')), (0, 'waa_arm_result=armed'))
        self.assertEqual(self.selected(2, confirm=False), self.i.candidate())
        before = state(self.base)
        self.reset_report(2)                           # boot 2 ends in an SM board reset
        self.assertEqual(self.selected(3, confirm=False), self.i.candidate())   # one W: wireless again
        after = state(self.base)
        self.assertEqual((after['tripped'], after['previous'], after['fail_count'], after['recent'][-1]),
                         ('no', 'failed_wireless', before['fail_count'], 'W'))
        self.assertEqual(after['recent'].count('R'), before['recent'].count('R'))
        fence = self.root / 'data_persist/waa/disable-next-start'
        self.assertFalse(fence.exists())
        self.reset_report(3)                           # boot 3 (wireless) ends in a reset too
        canonical = (self.base / 'guard/normal.trial').read_text().replace(w.imu.ARG, '')
        self.assertEqual(self.selected(4, confirm=False), canonical)    # W W: the product, not stock
        self.assertRegex(fence.read_text(), r'^reason=reset-in-wireless-boot boot=30000003-1234-4234-8234-0123456789ab\n$')
        latched = state(self.base)
        self.assertEqual((latched['tripped'], latched['fail_count']), ('no', before['fail_count']))
        # wireless stays on (owner 2026-11-21); the latch keeps the boots normal
        self.assertEqual(self.outcome(self.script('waa_arm.sh', '--new')), (0, 'waa_arm_result=already_pending'))
        st = self.guard_call('status').stdout
        self.assertIn('persist=enabled\n', st)
        self.assertIn('waa_state=waa_disabled\n', st)
        # The product at fault resets again in an ordinary boot: that one is
        # counted by the old rules.
        self.reset_report(4)
        self.selected(5, confirm=False)
        again = state(self.base)
        self.assertEqual(again['previous'], 'failed_reset')
        self.assertEqual(int(again['fail_count']), int(latched['fail_count']) + 1)
        self.assertEqual(again['recent'], latched['recent'] + 'R')

    def test_after_a_cleared_reset_latch_wireless_returns_by_itself(self):
        """Owner decision 2026-11-21: wireless stays on. Two resets in wireless
        boots (AA DR's two-reset rule, round 9 P2) latch
        /data_persist/waa/disable-next-start (later boots normal); a verified
        SAVE LOGS removes it (prune_logs.sh); the next boot is wireless again
        without a new TURN ON, and the judged boot is never judged twice."""
        latch = self.root / 'data_persist/waa/disable-next-start'
        self.menu1(probation=True)
        self.selected(1)
        self.assertEqual(self.outcome(self.script('waa_arm.sh')), (0, 'waa_arm_result=armed'))
        self.assertEqual(self.selected(2, confirm=False), self.i.candidate())   # boot 2: wireless
        self.assertEqual(self.outcome(self.script('waa_arm.sh', '--new')), (0, 'waa_arm_result=already_pending'))
        self.reset_report(2)                           # boot 2 ended in a reset
        self.assertEqual(self.selected(3, confirm=False), self.i.candidate())   # one W: wireless
        self.reset_report(3)                           # and boot 3 too
        canonical = (self.base / 'guard/normal.trial').read_text().replace(w.imu.ARG, '')
        self.assertEqual(self.selected(4), canonical)  # boot 4 judges it: latch, normal
        self.assertTrue(latch.exists())
        self.assertEqual(self.selected(5), canonical)  # the latch keeps it normal
        self.assertEqual(state(self.base)['previous'], 'confirmed')
        latch.unlink()                                 # a verified SAVE LOGS
        self.assertEqual(self.selected(6), self.i.candidate())
        self.assertFalse(latch.exists())
        self.assertEqual(self.outcome(self.script('waa_arm.sh', '--cancel')), (0, 'waa_arm_result=canceled'))
        self.assertEqual(self.selected(7), canonical)

    def test_ordinary_reset_accounting_is_unchanged(self):
        # The same sequence without wireless: byte-for-byte the state the
        # guard wrote before adv3 fix A2 (probation trips on an unconfirmed
        # reset; outside probation R counts toward fail_count and recent).
        self.menu1(probation=True)
        self.selected(1, confirm=False)
        self.reset_report(1)
        self.boot(2)
        r = self.guard_call('select', '/jci/sm/sm.conf')
        self.assertEqual((r.returncode, r.stdout), (2, ''))
        self.assertEqual(state(self.base)['tripped'], 'probation')
        self.assertEqual(state(self.base)['previous'], 'failed_reset')
        # Outside probation: menu1() walks the car's order (two confirmed starts, "CC") first.
        other = Accounting('test_ordinary_reset_accounting_is_unchanged')
        other.setUp()
        self.addCleanup(other.doCleanups)
        other.menu1()
        other.selected(1, confirm=False)
        other.reset_report(1)
        other.selected(2, confirm=False)
        s = state(other.base)
        self.assertEqual((s['previous'], s['fail_count'], s['recent'], s['tripped']), ('failed_reset', '1', 'CCR', 'no'))
        self.assertFalse((other.root / 'data_persist/waa/disable-next-start').exists())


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
