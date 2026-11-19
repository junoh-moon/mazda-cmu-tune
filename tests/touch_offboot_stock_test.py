#!/usr/bin/env python3
"""The off-boot remainder of REMOVE with the REAL AA DR helpers on the stock firmware's ash and
applets (aa-dr/tests/gates/emu.py replica, PRoot + qemu-arm): car/touch.sh finishes a removal
that left only the wireless sibling /data_persist/waa (codex21 RECHECK_TOUCH.md, U4).

  (a) the stopped export (export_logs.sh) verifies the wireless files, trial 6 (purge.sh) checks
      that archive and the directories and deletes them; the removal mark goes only after its
      new finished report.
  (b) trial 6 deletes everything but its final report is lost: the mark stays (no "files kept"),
      and the next insertion has trial 6 confirm that nothing is left before the mark goes.

Needs MX5DR_STOCK_ROOT, QEMU_ARM, MX5DR_PROOT and MX5DR_ARM_BUILD (the ARM checksum helper).
Usage: python3 tests/touch_offboot_stock_test.py"""
import os
from pathlib import Path
import shutil
import sys
import unittest

REPO = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(REPO / 'aa-dr/tests/packaging'))
import test_waa_handoff as h  # noqa: E402

MARK = 'cmutune-remove-pending.txt'
DIALOG = '#!/bin/sh\nfor a in "$@"; do case "$a" in --text=*) echo "${a#--text=}" >> /tmp/offboot.dialogs;; esac; done\nexit 0\n'


class OffBoot(h.Handoff):
    def setUp(self):
        super().setUp()
        build = os.environ.get('MX5DR_ARM_BUILD')
        if not build:
            self.skipTest('Set MX5DR_ARM_BUILD to supply the ARM checksum helper')
        self.usb = self.r.root / 'tmp/mnt/sda1'
        shutil.copy2(Path(build) / 'mx5dr-sha256', self.usb / 'mx5dr-sha256')
        shutil.copy2(h.PACK / 'touch/touch.sh', self.usb / 'touch.sh')   # the stick carries AA DR
        cmutune = self.usb / 'cmutune'
        cmutune.mkdir(exist_ok=True)
        for name in ('touch.sh', 'lib.sh'):
            shutil.copy2(REPO / 'car' / name, cmutune / name)
        (cmutune / 'version.txt').write_text('9.9.9\n')
        (self.r.root / 'tmp/jd').write_text(DIALOG)
        (self.r.root / 'tmp/jd').chmod(0o755)
        for stale in ('purge-result.txt', MARK):
            (self.usb / stale).unlink(missing_ok=True)
        for old in self.usb.glob('logs-*'):
            shutil.rmtree(old)
        for old in self.usb.glob('mx5dr-logs-*'):
            old.unlink()
        # after REMOVE and a restart: the package is gone, the stock SM and bds run, the wireless
        # sibling with its evidence is left
        shutil.rmtree(self.r.base)
        (self.state / 'daemon.log').write_text('trial evidence\n')
        self.r.stock_sm('/jci/sm/sm.conf')   # the replica's stock SM process view (maps, fds)
        self.argv(266, '/jci/sm/sm', '-f', '/jci/sm/sm.conf', '-e', '/tmp/smevents.txt')
        self.argv(311, '/jci/bds/bds', '-interface', 'dbus')
        bds = self.r.root / 'proc/311'
        (bds / 'maps').write_text('00008000-00090000 r-xp 00000000 1f:02 88 /jci/bds/bds\n')
        (bds / 'fd').mkdir(exist_ok=True)
        (self.usb / MARK).write_text('earlier-boot\n')

    def touch(self, label):
        rc, out = self.r.sh('CMUTUNE_DIALOG=/tmp/jd sh /tmp/mnt/sda1/cmutune/touch.sh; '
                            'cat /tmp/mnt/sda1/cmutune-touch-log.txt; cat /tmp/offboot.dialogs', label)
        return out

    def test_only_wireless_left_is_exported_and_purged(self):
        out = self.touch('off-boot: only the wireless sibling left')
        report = (self.usb / 'purge-result.txt').read_text() if (self.usb / 'purge-result.txt').exists() else ''
        self.assertIn('wireless_export=verified', out)
        self.assertIn('status=finished', report, out)
        self.assertFalse(self.state.exists(), out)
        self.assertFalse((self.usb / MARK).exists(), out)
        self.assertEqual(len(list(self.usb.glob('logs-*/aa-dr/mx5dr-logs-*.tar'))), 1)

    def test_lost_final_report_keeps_the_mark(self):
        mv = self.r.root / 'test-bin/mv'
        mv.write_text('#!/bin/sh\ncase "$*" in *purge-result.txt) grep -q "^status=started" '
                      '/tmp/mnt/sda1/purge-result.txt 2>/dev/null && exit 1;; esac\nexec /bin/mv "$@"\n')
        mv.chmod(0o755)
        try:
            out = self.touch('off-boot: trial 6 loses its final report')
        finally:
            mv.unlink()
        self.assertFalse(self.state.exists(), out)
        self.assertTrue((self.usb / MARK).exists(), out)
        self.assertEqual((self.usb / MARK).read_text().splitlines()[1:], ['purge=unconfirmed'])
        self.assertIn('deleted; the final report', out)
        self.assertNotIn('files NOT deleted', out)
        out = self.touch('off-boot: the next insertion confirms nothing is left')
        self.assertIn('Nothing to delete: the package', out)
        self.assertFalse((self.usb / MARK).exists(), out)


if __name__ == '__main__':
    unittest.main(defaultTest=['OffBoot.test_only_wireless_left_is_exported_and_purged',
                               'OffBoot.test_lost_final_report_keeps_the_mark'])
