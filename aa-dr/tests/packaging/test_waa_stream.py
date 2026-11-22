"""Wireless stream mode, installer side (aa-dr/packaging/common.sh waa_stream_*; waa/shim/CONTROL.md
"Stream mode"): the derived receiver attribute files and stream-mode exist only while wireless is on.

INSTALL (which turns wireless on, owner 2026-11-22) writes them (stream-mode aac, lifting a stock
fallback); TURN ON and a rebaseline derive again and keep the mode; TURN OFF, and a rebaseline while
wireless is off, remove the derived files and keep the mode file; REMOVE (menu 4) and an install that does not prepare wireless leave none of
them. Each derived file is the LIVE /etc file (the stock NA 74.00.324A
attribute files, copied into the fixture root from MX5DR_STOCK_ROOT) with a header line and the media
type changed, nothing else (the video settings byte for byte); a live file in which the media type is
not found exactly once gives no file.
"""
import re
import shutil
import subprocess
import unittest

import test_packaging
import test_waa_install as w

STREAM = ('aap-ucp.aac.xml', 'aap-plain.aac.xml')
LIVE = {'aap-ucp.aac.xml': 'etc/aap_system_attributes_UCP.xml', 'aap-plain.aac.xml': 'etc/aap_system_attributes.xml'}


def setUpModule():
    w.setUpModule()


def tearDownModule():
    w.tearDownModule()


class Stream(w.WithGuard):
    def setUp(self):
        super().setUp()
        for rel in LIVE.values():
            (self.root / rel).parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(test_packaging.STOCK / rel, self.root / rel)

    def files(self):
        d = self.base / 'waa'
        return sorted(p.name for p in d.iterdir() if p.name in STREAM + ('stream-mode',)) if d.is_dir() else []

    def mode(self):
        return (self.base / 'waa/stream-mode').read_text()

    def turn_on(self):
        self.assertEqual(self.outcome(self.script('waa_arm.sh')), (0, 'waa_arm_result=armed'))

    def check_derived(self):
        for name, rel in LIVE.items():
            live = (self.root / rel).read_text().splitlines(True)
            got = (self.base / 'waa' / name).read_text().splitlines(True)
            self.assertEqual(oct((self.base / 'waa' / name).stat().st_mode & 0o777), oct(0o600))
            self.assertTrue(got[0].startswith('<?xml') and got[1].startswith('<!-- waa-derived mode=aac src-sha256='))
            body = got[:1] + got[2:]
            diff = [(a, b) for a, b in zip(live, body) if a != b]
            self.assertEqual(len(live), len(body))
            self.assertEqual([b.strip() for _, b in diff], ['<type>AAC_LC_48KHZ_2</type>'], diff)
            # the video part (and everything but the media type) byte for byte
            video = lambda t: re.search(r'<video>.*?</video>', ''.join(t), re.S).group(0)
            self.assertEqual(video(body), video(live))
            self.assertIn('<fps>60</fps>', video(body))

    def test_on_off_install_remove(self):
        self.menu1()
        # the first INSTALL turns wireless on after it published: the files are there for the start after it
        self.assertEqual(self.files(), ['aap-plain.aac.xml', 'aap-ucp.aac.xml', 'stream-mode'])
        self.assertEqual(self.mode(), 'aac\n')
        self.check_derived()
        # the daemon lowered the mode for the next start; a rebaseline keeps it and derives again
        (self.base / 'waa/stream-mode').write_text('stock\nwhy=aac-error\n')
        (self.base / 'waa/aap-ucp.aac.xml').unlink()
        sm = self.i.fx.sm
        sm.write_text(sm.read_text() + '<!-- other tool -->\n')
        r = subprocess.run(['sh', str(self.base / 'tools/rebaseline.sh')], env=self.env, capture_output=True,
                           text=True, stdin=subprocess.DEVNULL)
        self.assertEqual(r.stdout.splitlines()[-1], 'result=done', r.stdout + r.stderr)
        self.assertEqual(self.mode(), 'stock\nwhy=aac-error\n')
        self.check_derived()
        # a new INSTALL lifts it
        self.menu1()
        self.assertEqual(self.mode(), 'aac\n')
        self.check_derived()
        # TURN OFF and TURN ON keep the mode file (the daemon judges the stopped session after TURN OFF
        # removed the setting, and the owner's "turn it off, turn it on" must not bring a broken AAC back):
        # aac stays aac, a lowered stock stays stock; only the derived files go and come back
        self.assertEqual(self.outcome(self.script('waa_arm.sh', '--cancel')), (0, 'waa_arm_result=canceled'))
        self.assertEqual(self.files(), ['stream-mode'])
        self.assertEqual(self.mode(), 'aac\n')
        self.turn_on()
        self.assertEqual(self.mode(), 'aac\n')
        (self.base / 'waa/stream-mode').write_text('stock\nwhy=aac-not-playing\n')
        self.assertEqual(self.outcome(self.script('waa_arm.sh', '--cancel')), (0, 'waa_arm_result=canceled'))
        self.assertEqual(self.files(), ['stream-mode'])
        self.turn_on()
        self.assertEqual(self.files(), ['aap-plain.aac.xml', 'aap-ucp.aac.xml', 'stream-mode'])
        self.assertEqual(self.mode(), 'stock\nwhy=aac-not-playing\n')
        # a new INSTALL lifts it again
        self.menu1()
        self.assertEqual(self.mode(), 'aac\n')
        # REMOVE (menu 4)
        r = self.i.fx.run_script('uninstall.sh')
        self.assertEqual(self.files(), [], r.stdout)

    def test_rebaseline_while_off_keeps_a_lowered_mode(self):
        """TURN OFF keeps a lowered mode; a rebaseline that rebuilds the candidate while wireless is off
        must keep it too (only the derived files stay away), so the next TURN ON starts with stock."""
        self.menu1()
        (self.base / 'waa/stream-mode').write_text('stock\nwhy=aac-error\n')
        self.assertEqual(self.outcome(self.script('waa_arm.sh', '--cancel')), (0, 'waa_arm_result=canceled'))
        self.assertEqual(self.files(), ['stream-mode'])
        sm = self.i.fx.sm
        sm.write_text(sm.read_text() + '<!-- other tool -->\n')
        r = subprocess.run(['sh', str(self.base / 'tools/rebaseline.sh')], env=self.env, capture_output=True,
                           text=True, stdin=subprocess.DEVNULL)
        self.assertEqual(r.stdout.splitlines()[-1], 'result=done', r.stdout + r.stderr)
        self.assertTrue((self.base / 'guard/normal.waa.trial').is_file(), 'the candidate was rebuilt')
        self.assertEqual(self.files(), ['stream-mode'])
        self.assertEqual(self.mode(), 'stock\nwhy=aac-error\n')
        self.pass_probation()
        self.turn_on()
        self.assertEqual(self.files(), ['aap-plain.aac.xml', 'aap-ucp.aac.xml', 'stream-mode'])
        self.assertEqual(self.mode(), 'stock\nwhy=aac-error\n')

    def test_live_file_without_exactly_one_media_type_gives_no_file(self):
        ucp = self.root / LIVE['aap-ucp.aac.xml']
        text = ucp.read_text()
        ucp.write_text(text.replace('<type>PCM_48KHZ_2</type>', '<type>AAC_LC_48KHZ_2</type>', 1))
        plain = self.root / LIVE['aap-plain.aac.xml']
        block = re.search(r'<stream_media>.*?</stream_media>', plain.read_text(), re.S).group(0)
        plain.write_text(plain.read_text().replace(block, block + '\n<!--' + block + '-->', 1))
        self.menu1()
        self.assertEqual(self.files(), ['stream-mode'])

    def test_every_install_branch_leaves_the_files_of_the_setting(self):
        """Each way through INSTALL's turn-on block ends with the stream files exactly while
        guard/waa-on is there: aac again on every INSTALL that leaves it on."""
        aac = ['aap-plain.aac.xml', 'aap-ucp.aac.xml', 'stream-mode']
        # prepared, nothing turns it on (a fixture without the target guard): none
        r = self.i.install()
        self.assertIn('fixture: not turned on (no target guard)', r.stdout)
        self.assertEqual(self.files(), [])
        # turned on by this INSTALL (the guard's waa-on)
        self.menu1()
        self.assertEqual(self.files(), aac)
        # already on (an update without the target guard: no enable, no waa-on): aac again
        (self.base / 'waa/stream-mode').write_text('stock\nwhy=aac-error\n')
        r = self.i.install()
        self.assertIn('it stays on (TURN OFF on the touch screen', r.stdout)
        self.assertEqual((self.files(), self.mode()), (aac, 'aac\n'))
        self.check_derived()
        # turned off by the owner: an INSTALL keeps it off and leaves none
        self.assertEqual(self.outcome(self.script('waa_arm.sh', '--cancel')), (0, 'waa_arm_result=canceled'))
        r = self.i.install(target=True)
        self.assertIn('it stays off (turned off on the touch screen', r.stdout)
        self.assertEqual(self.files(), [])
        self.pass_probation()
        self.turn_on()
        # already on, an INSTALL whose candidate the guard refuses (WAA drops to 0 after publishing): none
        (self.base / 'waa/stream-mode').write_text('stock\nwhy=aac-error\n')
        sm = self.i.fx.sm
        sm.write_text(sm.read_text().replace('</services>', '<!-- was: args="-interface dbus" -->\n</services>'))
        r = self.i.install(target=True)
        self.assertIn('not prepared: guard_candidate_mismatch', r.stdout)
        self.assertEqual(self.files(), [])

    def test_install_without_wireless_leaves_nothing(self):
        self.menu1()
        self.assertNotEqual(self.files(), [])
        (self.bundle / 'waa/payload.sha256').write_text('broken\n')  # this stick prepares no wireless
        self.i.install()
        self.assertEqual(self.files(), [])



# Only this module's own cases: the inherited WithGuard cases run in test_waa_install.
for _name in dir(w.WithGuard):
    if _name.startswith('test_') and _name not in Stream.__dict__:
        setattr(Stream, _name, None)

if __name__ == '__main__':
    unittest.main()
