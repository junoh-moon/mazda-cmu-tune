"""Wireless stream mode, installer side (aa-dr/packaging/common.sh waa_stream_*; waa/shim/CONTROL.md
"Stream mode"): stream-mode and the derived receiver attribute files exist only while wireless is on.

INSTALL resets stream-mode from the current build's self-test. TURN ON and a rebaseline keep the
saved mode. Each supported live file yields two AAC-LC copies, one for 30 fps and one with live video. A self-test timeout can keep the copies for a later repair
while the mode stays stock. The live XML and player fixtures come from stock NA 74.00.324A.
TURN OFF and rebaseline while off remove the copies and keep the mode. REMOVE clears both.

video-window (waa/aacfix/README.md "Video window": the stock receiver's video max_unacked, 4..12 or stock)
follows the same rules: every INSTALL that leaves wireless on writes 8, also over a "stock" the daemon
wrote after a session without video; TURN ON and a rebaseline keep a valid value (stock or 4..12) and
write 8 only over an absent or invalid entry; TURN OFF keeps it; REMOVE leaves none.

A08/SPEC2: the current build's passing self-test marker is KEPT when INSTALL finishes with wireless
off (a later TURN ON then derives the aac files from it); REMOVE and an INSTALL with no wireless
payload still delete it. INSTALL also clears the daemon's strike file and per-boot flag. S3/Fable:
a `timeout` first result is tried once more, with an explicit screen line for each attempt;
`error`/`short`/`eos`/`missing` (and a pass) are final.
"""
import hashlib
import os
import re
import shutil
import subprocess
import sys
import unittest
from unittest.mock import patch

import test_packaging
import test_waa_install as w

sys.path.insert(0, str(test_packaging.PACK.parents[1] / 'waa/tests'))
from stream_derive import legacy_aac60, oem_video_layout

STREAM = ('aap-plain.aac.xml', 'aap-plain.aac60.xml', 'aap-ucp.aac.xml', 'aap-ucp.aac60.xml')
STOCK = ['stream-mode', 'video-window']
AAC = sorted([*STREAM, *STOCK])
LIVE = {'aap-ucp.aac.xml': 'etc/aap_system_attributes_UCP.xml', 'aap-plain.aac.xml': 'etc/aap_system_attributes.xml'}
PLAYER = 'usr/lib/libaap_adplayer.so'  # the stock media player library the slot repair is built for


def setUpModule():
    w.setUpModule()


def tearDownModule():
    w.tearDownModule()


class Stream(w.WithGuard):
    def setUp(self):
        super().setUp()
        for rel in list(LIVE.values()) + [PLAYER]:
            (self.root / rel).parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(test_packaging.STOCK / rel, self.root / rel)

    def files(self):
        d = self.base / 'waa'
        return sorted(p.name for p in d.iterdir() if p.name in STREAM + ('stream-mode', 'video-window')) if d.is_dir() else []

    def mode(self):
        return (self.base / 'waa/stream-mode').read_text()

    def selftest_install(self, outcome, **kw):
        with patch.dict(os.environ, {'MX5DR_FIXTURE_SELFTEST': outcome}):
            return self.i.install(**kw)

    def selftest_sequence_install(self, outcome, state, **kw):
        """A self-test stand-in whose answer changes between attempts; `state` counts invocations."""
        with patch.dict(os.environ, {'MX5DR_FIXTURE_SELFTEST': outcome,
                                     'MX5DR_FIXTURE_SELFTEST_STATE': str(state)}):
            return self.i.install(**kw)

    def marker(self):
        p = self.base / 'waa/aac-selftest'
        self.assertTrue(p.is_file() and not p.is_symlink(), p)
        self.assertEqual(oct(p.stat().st_mode & 0o777), oct(0o600))
        return p.read_text()

    def marker_build(self):
        return hashlib.sha256((self.base / 'waa/waa-daemon').read_bytes()).hexdigest()[:12]

    def vwin(self):
        p = self.base / 'waa/video-window'
        self.assertTrue(p.is_file() and not p.is_symlink(), p)
        self.assertEqual(oct(p.stat().st_mode & 0o777), oct(0o600))
        return p.read_text()

    def rebaseline(self):
        sm = self.i.fx.sm
        sm.write_text(sm.read_text() + '<!-- other tool -->\n')
        r = subprocess.run(['sh', str(self.base / 'tools/rebaseline.sh')], env=self.env, capture_output=True,
                           text=True, stdin=subprocess.DEVNULL)
        self.assertEqual(r.stdout.splitlines()[-1], 'result=done', r.stdout + r.stderr)

    def turn_off(self):
        self.assertEqual(self.outcome(self.script('waa_arm.sh', '--cancel')), (0, 'waa_arm_result=canceled'))

    def turn_on(self):
        self.assertEqual(self.outcome(self.script('waa_arm.sh')), (0, 'waa_arm_result=armed'))

    def check_aac60(self, name, live):
        path = self.base / 'waa' / name.replace('.aac.', '.aac60.')
        self.assertEqual(path.stat().st_mode & 0o777, 0o600)
        # v1.6.9's body changes only the media codec. Both digests and the XML
        # declaration must match byte for byte, with the new copy's own mode.
        self.assertEqual(path.read_bytes(), legacy_aac60(live).replace(b'mode=aac ', b'mode=aac60 ', 1))

    def check_derived(self):
        for name, rel in LIVE.items():
            live = (self.root / rel).read_bytes()
            self.check_aac60(name, live)
            path = self.base / 'waa' / name
            declaration, header, body = path.read_bytes().split(b'\n', 2)
            body = declaration + b'\n' + body
            self.assertEqual(path.stat().st_mode & 0o777, 0o600)
            self.assertEqual(body.count(b'<fps>30</fps>'), 1, 'derived video must advertise 30 fps')
            expected = live.replace(b'<type>PCM_48KHZ_2</type>', b'<type>AAC_LC_48KHZ_2</type>', 1)
            # Factory defaults on the wire are density 160 and extra decoder depth 3.
            # Keep those defaults when moving the video settings into <resolution>.
            depth = b'<decoder_additional_depth>3</decoder_additional_depth>'
            expected = expected.replace(b'\n            <fps>60</fps>', b'', 1)
            expected = expected.replace(b'\n                ' + depth, b'', 1)
            expected = expected.replace(b'<density>141</density>', b'<density>160</density>', 1)
            expected = expected.replace(b'\n            </resolution>',
                                        b'\n                <fps>30</fps>\n                ' + depth
                                        + b'\n            </resolution>', 1)
            self.assertEqual(body, expected, 'derived factory video must retain effective density and depth')
            self.assertEqual(header.decode(), '<!-- waa-derived mode=aac src-sha256=%s body-sha256=%s -->' %
                             (hashlib.sha256(live).hexdigest(), hashlib.sha256(body).hexdigest()))

    def test_on_off_install_remove(self):
        stock = ['stream-mode', 'video-window']
        self.menu1()
        # the first INSTALL turns wireless on with the stock media sink: no derived file
        self.assertEqual((self.files(), self.mode()), (stock, 'stock\nwhy=selftest-error\n'))
        # an aac written by hand (a later build): a rebaseline with wireless on derives the files and keeps it
        (self.base / 'waa/stream-mode').write_text('aac\n')
        self.rebaseline()
        self.assertEqual((self.files(), self.mode()), (AAC, 'aac\n'))
        self.check_derived()
        # the daemon lowered it: a rebaseline keeps stock and removes the derived files
        (self.base / 'waa/stream-mode').write_text('stock\nwhy=aac-error\n')
        self.rebaseline()
        self.assertEqual((self.files(), self.mode()), (stock, 'stock\nwhy=aac-error\n'))
        # TURN OFF and TURN ON keep the mode file; the derived files follow it
        self.turn_off()
        self.assertEqual((self.files(), self.mode()), (stock, 'stock\nwhy=aac-error\n'))
        self.turn_on()
        self.assertEqual((self.files(), self.mode()), (stock, 'stock\nwhy=aac-error\n'))
        self.turn_off()
        (self.base / 'waa/stream-mode').write_text('aac\n')
        self.turn_on()
        self.assertEqual((self.files(), self.mode()), (AAC, 'aac\n'))
        self.check_derived()
        # an absent mode comes back as stock at TURN ON
        self.turn_off()
        (self.base / 'waa/stream-mode').unlink()
        self.turn_on()
        self.assertEqual((self.files(), self.mode()), (stock, 'stock\nwhy=selftest-error\n'))
        # REMOVE (menu 4)
        r = self.i.fx.run_script('uninstall.sh')
        self.assertEqual(self.files(), [], r.stdout)

    def test_update_of_an_aac_install_leaves_stock(self):
        """The v1.6.3 car: stream-mode aac (or stock, lowered by the daemon) with derived files.
        After the update's INSTALL the files are gone and the mode is stock."""
        for before in ('aac\n', 'stock\nwhy=aac-not-playing\n'):
            with self.subTest(before=before):
                self.menu1()
                (self.base / 'waa/stream-mode').write_text('aac\n')
                self.rebaseline()
                self.assertEqual(self.files(), AAC)
                (self.base / 'waa/stream-mode').write_text(before)
                self.menu1()
                self.assertEqual((self.files(), self.mode()), (['stream-mode', 'video-window'], 'stock\nwhy=selftest-error\n'))

    def test_rebaseline_while_off_keeps_a_lowered_mode(self):
        """TURN OFF keeps a lowered mode; a rebaseline that rebuilds the candidate while wireless is off
        must keep it too (only the derived files stay away), so the next TURN ON starts with stock."""
        self.menu1()
        (self.base / 'waa/stream-mode').write_text('stock\nwhy=aac-error\n')
        self.assertEqual(self.outcome(self.script('waa_arm.sh', '--cancel')), (0, 'waa_arm_result=canceled'))
        self.assertEqual(self.files(), ['stream-mode', 'video-window'])
        sm = self.i.fx.sm
        sm.write_text(sm.read_text() + '<!-- other tool -->\n')
        r = subprocess.run(['sh', str(self.base / 'tools/rebaseline.sh')], env=self.env, capture_output=True,
                           text=True, stdin=subprocess.DEVNULL)
        self.assertEqual(r.stdout.splitlines()[-1], 'result=done', r.stdout + r.stderr)
        self.assertTrue((self.base / 'guard/normal.waa.trial').is_file(), 'the candidate was rebuilt')
        self.assertEqual(self.files(), ['stream-mode', 'video-window'])
        self.assertEqual(self.mode(), 'stock\nwhy=aac-error\n')
        self.pass_probation()
        self.turn_on()
        self.assertEqual(self.files(), ['stream-mode', 'video-window'])
        self.assertEqual(self.mode(), 'stock\nwhy=aac-error\n')

    def test_live_file_without_exactly_one_media_type_gives_no_file(self):
        ucp = self.root / LIVE['aap-ucp.aac.xml']
        text = ucp.read_text()
        ucp.write_text(text.replace('<type>PCM_48KHZ_2</type>', '<type>AAC_LC_48KHZ_2</type>', 1))
        plain = self.root / LIVE['aap-plain.aac.xml']
        block = re.search(r'<stream_media>.*?</stream_media>', plain.read_text(), re.S).group(0)
        plain.write_text(plain.read_text().replace(block, block + '\n<!--' + block + '-->', 1))
        self.menu1()
        (self.base / 'waa/stream-mode').write_text('aac\n')
        self.turn_off()
        self.turn_on()
        self.assertEqual((self.files(), self.mode()), (['stream-mode', 'video-window'], 'aac\n'))

    def test_unpinned_player_library_gives_no_derived_file(self):
        self.menu1()
        # control: the pinned library and a mode that says aac derive the files at a rebaseline
        (self.base / 'waa/stream-mode').write_text('aac\n')
        self.rebaseline()
        self.assertEqual((self.files(), self.mode()), (AAC, 'aac\n'))
        # one byte more than the pinned build: the slot repair would stay unarmed, so no AAC advert is prepared
        with (self.root / PLAYER).open('ab') as f:
            f.write(b'\0')
        self.rebaseline()
        self.assertEqual((self.files(), self.mode()), (['stream-mode', 'video-window'], 'aac\n'))
        # a symlink in its place is not the pinned file either
        (self.root / PLAYER).unlink()
        (self.root / PLAYER).symlink_to(test_packaging.STOCK / PLAYER)
        self.rebaseline()
        self.assertEqual(self.files(), ['stream-mode', 'video-window'])
        # and none at all
        (self.root / PLAYER).unlink()
        self.rebaseline()
        self.assertEqual(self.files(), ['stream-mode', 'video-window'])

    def test_every_install_branch_leaves_the_files_of_the_setting(self):
        """Each way through INSTALL's turn-on block ends with the stream files exactly while
        guard/waa-on is there: stock again on every INSTALL that leaves it on, over an aac too."""
        stock = ['stream-mode', 'video-window']
        # prepared, nothing turns it on (a fixture without the target guard): none
        r = self.i.install()
        self.assertIn('fixture: not turned on (no target guard)', r.stdout)
        self.assertEqual(self.files(), [])
        # turned on by this INSTALL (the guard's waa-on)
        self.menu1()
        self.assertEqual((self.files(), self.mode()), (stock, 'stock\nwhy=selftest-error\n'))
        # already on (an update without the target guard: no enable, no waa-on): stock again
        (self.base / 'waa/stream-mode').write_text('aac\n')
        self.rebaseline()
        self.assertEqual(self.files(), AAC)
        r = self.i.install()
        self.assertIn('it stays on (TURN OFF on the touch screen', r.stdout)
        self.assertEqual((self.files(), self.mode()), (stock, 'stock\nwhy=selftest-error\n'))
        # turned off by the owner: an INSTALL keeps it off and leaves none
        self.turn_off()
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

    def test_the_default_follows_the_marker(self):
        """The static default is stock; the on-car self-test's marker overrides it for INSTALL, TURN ON
        and a rebaseline. A pass marker makes even a later TURN ON derive the aac files."""
        found = re.findall(r'^WAA_STREAM_DEFAULT=(.*)$', (test_packaging.PACK / 'common.sh').read_text(), re.M)
        self.assertEqual(found, ['stock'])
        self.menu1()
        self.selftest_install('pass', target=True)
        self.assertEqual((self.files(), self.mode()), (AAC, 'aac\n'))
        self.rebaseline()
        self.assertEqual((self.files(), self.mode()), (AAC, 'aac\n'))
        self.turn_off()
        self.assertEqual((self.files(), self.mode()), (STOCK, 'aac\n'))
        self.turn_on()
        self.assertEqual((self.files(), self.mode()), (AAC, 'aac\n'))

    def test_selftest_pass_enables_aac_and_writes_the_marker(self):
        r = self.selftest_install('pass', target=True)
        self.assertIn('Compressed audio: on', r.stdout)
        self.assertEqual((self.files(), self.mode()), (AAC, 'aac\n'))
        self.check_derived()
        self.assertEqual(self.marker(), 'pass ms=1899 bytes=534376 build=' + self.marker_build() + '\n')

    def test_selftest_fail_keeps_stock_without_derived_files(self):
        # `timeout` is the one stock reason that KEEPS the derived files: the daemon's once-per-boot
        # repair can pass later and needs the files at the next start (test_selftest_timeout_repair_files).
        for why in ('eos', 'error', 'short', 'missing'):
            with self.subTest(why=why):
                r = self.selftest_install('fail:' + why, target=True)
                self.assertIn('Compressed audio: off (selftest-' + why + ')', r.stdout)
                self.assertEqual((self.files(), self.mode()),
                                 (STOCK, 'stock\nwhy=selftest-' + why + '\n'))
                self.assertEqual(self.marker(), 'fail why=' + why + ' ms=1900 build=' + self.marker_build() + '\n')
                self.assert_no_aac_advert()

    def test_selftest_hang_is_bounded_and_install_goes_on(self):
        # The watcher can expire as soon as this attempt actually entered the probe.
        # It still has to kill the real process group and the installer has to retry.
        fixture = self.root.parent
        ready = fixture / 'probe-ready'
        os.mkfifo(ready)
        waits = fixture / 'watchdog-waits'
        probe = b'#!/bin/sh\necho entered > "$PROBE_READY"\nexec /bin/sleep 60\n'
        w.add_payload(self.bundle, [(name, probe if name == 'aac-selftest.sh' else data)
                                    for name, data in w.PAYLOAD])
        bindir = fixture / 'watchdog-bin'
        bindir.mkdir()
        sleep = bindir / 'sleep'
        sleep.write_text('#!/bin/sh\ntimeout 30 head -n 1 "$PROBE_READY" >/dev/null || exit 1\n'
                         'echo "$@" >> "$WATCHDOG_WAITS"\n')
        sleep.chmod(0o700)
        env = {'PROBE_READY': str(ready), 'WATCHDOG_WAITS': str(waits),
               'PATH': str(bindir) + ':' + os.environ['PATH']}
        # Keep both ends open so a late reader can collect an already-written token.
        with ready.open('r+b', buffering=0), patch.dict(os.environ, env):
            os.environ.pop('MX5DR_FIXTURE_SELFTEST_LIMIT', None)  # exercise the installed default
            r = self.i.install(target=True)
        self.assertEqual(waits.read_text().splitlines(), ['17', '17'])
        lines = r.stdout.splitlines()
        self.assertEqual([line for line in lines if line.startswith('Compressed audio: ')],
                         ['Compressed audio: self-test running (first attempt)…',
                          'Compressed audio: self-test running (second attempt)…',
                          'Compressed audio: off (selftest-timeout)'])
        self.assertIn('Wireless AA (optional) prepared', r.stdout)
        # The mode stays stock, but the derived files stay too: without them the daemon's repair re-run
        # would write mode aac and the shim would still serve the stock attribute file (derived-absent).
        self.assertEqual((self.files(), self.mode()), (AAC, 'stock\nwhy=selftest-timeout\n'))
        self.check_derived()
        self.assertEqual(self.marker(), 'fail why=timeout ms=17000 build=' + self.marker_build() + '\n')

    def test_selftest_timeout_repair_files_survive_rebaseline(self):
        """D3: only `stock why=selftest-timeout` keeps derived files; a later TURN ON/rebaseline must
        not drop them (the repair happens at the next boot, not at INSTALL)."""
        r = self.selftest_install('fail:timeout', target=True)
        self.assertEqual((self.files(), self.mode()), (AAC, 'stock\nwhy=selftest-timeout\n'))
        self.check_derived()
        self.rebaseline()
        self.assertEqual((self.files(), self.mode()), (AAC, 'stock\nwhy=selftest-timeout\n'))
        self.check_derived()

    def test_selftest_timeout_then_pass_wins_and_shows_both_attempts(self):
        """S3: a timeout from the script is retried once; a pass on the second attempt decides
        this INSTALL. Each attempt announces itself on the INSTALL screen before it starts."""
        state = self.root.parent / 'selftest-attempts'
        r = self.selftest_sequence_install('timeout-then-pass', state, target=True)
        self.assertEqual(state.read_text(), '2\n')
        lines = r.stdout.splitlines()
        first = lines.index('Compressed audio: self-test running (first attempt)…')
        second = lines.index('Compressed audio: self-test running (second attempt)…')
        self.assertLess(first, second)
        self.assertLess(second, lines.index('Compressed audio: on'))
        self.assertEqual(self.marker(), 'pass ms=1899 bytes=534376 build=' + self.marker_build() + '\n')
        self.assertEqual((self.files(), self.mode()), (AAC, 'aac\n'))
        # H12: the durable record says how many attempts this INSTALL made and
        # what the FIRST one answered; the marker itself keeps its format.
        installed = (self.base / 'installed.txt').read_text()
        self.assertIn('waa_selftest_attempts=2\n', installed)
        self.assertIn('waa_selftest_first=fail why=timeout ms=1900\n', installed)

    def test_selftest_timeout_then_error_is_final(self):
        state = self.root.parent / 'selftest-attempts'
        r = self.selftest_sequence_install('timeout-then-error', state, target=True)
        self.assertEqual(state.read_text(), '2\n')
        self.assertIn('Compressed audio: self-test running (second attempt)…', r.stdout.splitlines())
        self.assertIn('Compressed audio: off (selftest-error)', r.stdout.splitlines())
        self.assertEqual(self.marker(), 'fail why=error ms=1900 build=' + self.marker_build() + '\n')
        self.assertEqual((self.files(), self.mode()), (STOCK, 'stock\nwhy=selftest-error\n'))

    def test_selftest_final_reasons_and_a_pass_run_once(self):
        """error / short / eos / missing and a pass are final: no second attempt, no second line."""
        for outcome in ('pass', 'fail:error', 'fail:short', 'fail:eos', 'fail:missing'):
            with self.subTest(outcome=outcome):
                state = self.root.parent / ('attempts-' + outcome.replace(':', '-'))
                r = self.selftest_sequence_install(outcome, state, target=True)
                self.assertEqual(state.read_text(), '1\n')
                lines = r.stdout.splitlines()
                self.assertIn('Compressed audio: self-test running (first attempt)…', lines)
                self.assertNotIn('Compressed audio: self-test running (second attempt)…', lines)

    def test_update_from_v163_follows_the_selftest(self):
        """The v1.6.3 car: aac with derived files, then an update. The new self-test decides the result."""
        for outcome, want in (('pass', (AAC, 'aac\n')), ('fail:error', (STOCK, 'stock\nwhy=selftest-error\n'))):
            with self.subTest(outcome=outcome):
                self.menu1()
                (self.base / 'waa/stream-mode').write_text('aac\n')
                self.rebaseline()
                self.assertEqual(self.files(), AAC)
                self.selftest_install(outcome, target=True)
                self.assertEqual((self.files(), self.mode()), want)

    def test_update_from_v166_replaces_60_fps_copy_and_remove_restores_stock(self):
        self.menu1()
        (self.base / 'waa/stream-mode').write_text('aac\n')
        originals = {name: (self.root / rel).read_bytes() for name, rel in LIVE.items()}
        for name, live in originals.items():
            path = self.base / 'waa' / name
            path.write_bytes(legacy_aac60(live))
            self.assertIn(b'<fps>60</fps>', path.read_bytes())
            path.chmod(0o600)

        self.selftest_install('pass', target=True)
        self.assertEqual((self.files(), self.mode()), (AAC, 'aac\n'))
        self.check_derived()
        self.i.fx.run_script('uninstall.sh')
        self.assertEqual(self.files(), [])
        for name, rel in LIVE.items():
            self.assertEqual((self.root / rel).read_bytes(), originals[name])

    def test_unexpected_video_fps_refuses_derivation_and_keeps_wireless(self):
        ucp = self.root / LIVE['aap-ucp.aac.xml']
        original = ucp.read_bytes()
        fps = b'<fps>60</fps>'
        variants = {
            'missing': original.replace(fps, b'', 1),
            'only in comment': original.replace(fps, b'<!--' + fps + b'-->', 1),
            'no final newline': original.removesuffix(b'\n'),
            'different': original.replace(fps, b'<fps>45</fps>', 1),
            'duplicate in comment': original.replace(fps, fps + b'<!--' + fps + b'-->', 1),
            'incomplete resolution': original.replace(b'            ' + fps + b'\n', b'', 1).replace(
                b'</resolution>', fps + b'\n            </resolution>', 1),
            'unrecognized factory resolution': original.replace(b'<value>800x480</value>', b'<value>1280x720</value>', 1),
            'unrecognized factory density': original.replace(b'<density>141</density>', b'<density>140</density>', 1),
            'unrecognized factory depth': original.replace(b'decoder_additional_depth>3<',
                                                          b'decoder_additional_depth>4<', 1),
            'outside video': original.replace(fps, b'', 1).replace(b'</video>', b'</video>' + fps, 1),
        }
        for name, changed in variants.items():
            with self.subTest(name=name):
                ucp.write_bytes(changed)
                r = self.selftest_install('pass', target=True)
                self.assertIn('Wireless AA (optional) prepared', r.stdout)
                self.assertFalse((self.base / 'waa/aap-ucp.aac.xml').exists(),
                                 'unexpected source still produced a derived video file')
                self.assertFalse((self.base / 'waa/aap-ucp.aac60.xml').exists())
                self.assertTrue((self.base / 'waa/aap-plain.aac60.xml').is_file())
                self.assertTrue((self.base / 'waa/aap-plain.aac.xml').is_file())
                self.assertEqual(ucp.read_bytes(), changed)

    def test_oem_video_layout_is_required_for_both_paths(self):
        sources = {name: self.root / rel for name, rel in LIVE.items()}
        originals = {name: oem_video_layout(path.read_bytes()) for name, path in sources.items()}
        for name, path in sources.items():
            path.write_bytes(originals[name])
        self.selftest_install('pass', target=True)
        self.assertEqual(self.files(), AAC)
        fps = b'<fps>60</fps>'
        depth = b'<decoder_additional_depth>3</decoder_additional_depth>'
        for name, path in sources.items():
            original = originals[name]
            self.check_aac60(name, original)
            declaration, _, rest = (self.base / 'waa' / name).read_bytes().split(b'\n', 2)
            self.assertEqual(declaration + b'\n' + rest, original.replace(fps, b'<fps>30</fps>').replace(
                b'<type>PCM_48KHZ_2</type>', b'<type>AAC_LC_48KHZ_2</type>'))

        # The stock receiver did not handle resolution/codec_profile/fps (review v82a).
        for name, path in sources.items():
            original = originals[name]
            variants = {
                'nested fps': original.replace(fps, b'<codec_profile>' + fps + b'</codec_profile>'),
                'nested depth': original.replace(depth, b'<codec_profile>' + depth + b'</codec_profile>'),
                'missing value': original.replace(b'<value>800x480</value>', b''),
                'wrong value': original.replace(b'<value>800x480</value>', b'<value>1024x600</value>'),
            }
            for shape, changed in variants.items():
                with self.subTest(path=name, shape=shape):
                    path.write_bytes(changed)
                    r = self.selftest_install('pass', target=True)
                    self.assertIn('Wireless AA (optional) prepared', r.stdout)
                    self.assertFalse((self.base / 'waa' / name).exists(),
                                     'unexpected OEM source still produced a derived copy')
                    self.assertFalse((self.base / 'waa' / name.replace('.aac.', '.aac60.')).exists())
                    self.assertIn('derive_aap: expected supported video layout', r.stderr)
                    self.assertEqual(path.read_bytes(), changed)
            path.write_bytes(original)

    def test_install_warns_once_when_xml_falls_back_to_stock(self):
        warning = 'Warning: Using stock settings for unsupported Android Auto XML.'
        originals = {rel: (self.root / rel).read_bytes() for rel in LIVE.values()}
        for rel, live in originals.items():
            (self.root / rel).write_bytes(live.replace(b'<fps>60</fps>', b'', 1))
        r = self.selftest_install('pass', target=True)
        self.assertEqual(self.files(), STOCK)
        self.assertTrue((self.base / 'guard/waa-on').is_file())
        self.assertEqual(r.stdout.splitlines().count(warning), 1, 'missing or repeated XML fallback warning')

        for rel, live in originals.items():
            (self.root / rel).write_bytes(live)
        r = self.selftest_install('pass', target=True)
        self.assertEqual(self.files(), AAC)
        self.assertNotIn(warning, r.stdout.splitlines())

    def test_remove_deletes_the_marker_but_on_off_and_rebaseline_keep_it(self):
        self.selftest_install('pass', target=True)
        marker = self.marker()
        self.rebaseline()
        self.turn_off()
        self.turn_on()
        self.assertEqual(self.marker(), marker)
        self.i.fx.run_script('uninstall.sh')
        self.assertFalse((self.base / 'waa/aac-selftest').exists())

    def test_install_and_remove_delete_the_v1613_fps_counter(self):
        """v1.6.13 alternated 30 and 60 fps with a counter on flash. The shim offers 60 fps on
        every boot now, so INSTALL over v1.6.13 and REMOVE take the leftover counter away."""
        self.selftest_install('pass', target=True)
        counters = [self.base / 'waa/fps-trial-count', self.base / 'waa/fps-trial-count.new']
        for counter in counters:
            counter.write_text('9\n')
        self.selftest_install('pass', target=True)
        self.assertEqual([c.name for c in counters if c.exists()], [])
        for counter in counters:
            counter.write_text('9\n')
        self.i.fx.run_script('uninstall.sh')
        self.assertEqual([c.name for c in counters if c.exists()], [])

    def test_remove_deletes_the_strike_file_and_the_boot_flag(self):
        """Fable B10: REMOVE must take the durable strike and the tmpfs flag with it. Only INSTALL
        called waa_aac_strike_clear before, so a verdict debt survived menu 4 into the next build."""
        self.selftest_install('pass', target=True)
        flagdir = self.root / 'tmp/waa-aac'
        flagdir.mkdir(parents=True, exist_ok=True)
        strike = self.root / 'aac-strike/aac-strike'
        strike.parent.mkdir(parents=True, exist_ok=True)
        strike.write_text('n=1 boot=old pcm=0 why=own-noout\n')
        flag = flagdir / 'strike-recorded'
        flag.write_text('')
        with patch.dict(os.environ, {'WAA_AAC_STRIKE': str(strike), 'WAA_AAC_DIR': str(flagdir)}):
            self.i.fx.run_script('uninstall.sh')
        self.assertFalse(strike.exists(), 'REMOVE left the durable strike behind')
        self.assertFalse(flag.exists(), 'REMOVE left the boot flag behind')

    def test_install_off_then_turn_on_starts_in_aac(self):
        """A08 walk: the owner has wireless off, INSTALL still tests the new build, and a later
        TURN ON must derive aac from the marker that install kept."""
        self.menu1()
        self.turn_off()
        r = self.selftest_install('pass', target=True)   # stays off (owner's choice)
        self.assertIn('it stays off (turned off on the touch screen', r.stdout)
        self.assertIn('Compressed audio: on', r.stdout)
        self.assertEqual(self.files(), [])               # no mode/window/derived files while off
        marker = self.marker()
        self.assertEqual(marker, 'pass ms=1899 bytes=534376 build=' + self.marker_build() + '\n')
        self.pass_probation()
        self.turn_on()
        self.assertEqual((self.files(), self.mode()), (AAC, 'aac\n'))
        self.check_derived()

    def test_install_on_then_off_then_on_stays_in_aac(self):
        """A08 walk: a second INSTALL that finishes with wireless off must not throw away the
        marker written by that same INSTALL (and a TURN OFF before it must not either)."""
        self.menu1()
        self.selftest_install('pass', target=True)
        self.assertEqual((self.files(), self.mode()), (AAC, 'aac\n'))
        marker = self.marker()
        self.turn_off()
        self.assertEqual((self.files(), self.mode()), (STOCK, 'aac\n'))
        self.assertEqual(self.marker(), marker)
        self.selftest_install('pass', target=True)       # off again
        self.assertEqual(self.files(), [])
        self.assertEqual(self.marker(), marker)
        self.pass_probation()
        self.turn_on()
        self.assertEqual((self.files(), self.mode()), (AAC, 'aac\n'))

    def test_upgrade_from_v163_without_a_marker_runs_the_selftest(self):
        """A v1.6.3 car has mode aac but no marker. INSTALL runs the decoder test for its own build
        and keeps that marker even when it finishes with wireless off; the next TURN ON then has a
        current pass to go by instead of deriving stock from a missing marker."""
        self.menu1()
        (self.base / 'waa/stream-mode').write_text('aac\n')
        self.rebaseline()
        self.assertEqual(self.files(), AAC)
        (self.base / 'waa/aac-selftest').unlink()        # v1.6.3 wrote no marker
        self.turn_off()
        r = self.selftest_install('pass', target=True)
        self.assertIn('Compressed audio: self-test running (first attempt)…', r.stdout)
        self.assertIn('Compressed audio: on', r.stdout)
        self.assertEqual(self.marker(), 'pass ms=1899 bytes=534376 build=' + self.marker_build() + '\n')
        self.pass_probation()
        self.turn_on()
        self.assertEqual((self.files(), self.mode()), (AAC, 'aac\n'))

    def test_install_clears_the_strike_file_and_the_boot_flag(self):
        """SPEC2: a verdict debt from the previous build does not survive INSTALL. The paths are the
        daemon's own seams (WAA_AAC_STRIKE, WAA_AAC_DIR) so the host fixture never writes /tmp/waa-aac."""
        flagdir = self.root / 'tmp/waa-aac'
        flagdir.mkdir(parents=True, exist_ok=True)
        strike = self.root / 'aac-strike/aac-strike'
        strike.parent.mkdir(parents=True, exist_ok=True)
        strike.write_text('n=2 boot=old\n')
        flag = flagdir / 'strike-recorded'
        flag.write_text('')
        with patch.dict(os.environ, {'WAA_AAC_STRIKE': str(strike), 'WAA_AAC_DIR': str(flagdir)}):
            r = self.selftest_install('pass', target=True)
        self.assertIn('Compressed audio: on', r.stdout)
        self.assertFalse(strike.exists())
        self.assertFalse(flag.exists())

    def test_install_without_wireless_leaves_nothing(self):
        self.menu1()
        self.assertNotEqual(self.files(), [])
        (self.bundle / 'waa/payload.sha256').write_text('broken\n')  # this stick prepares no wireless
        self.i.install()
        self.assertEqual(self.files(), [])
        self.assertFalse((self.base / 'waa/aac-selftest').exists())  # removing the payload deletes it


    def test_video_window_install_writes_8_and_the_daemons_stock_survives_until_the_next_install(self):
        self.menu1()  # a fresh INSTALL
        self.assertEqual(self.vwin(), '8\n')
        lowered = 'stock\nwhy=vwin-no-video\n'  # the daemon's fallback after a session without video
        (self.base / 'waa/video-window').write_text(lowered)
        self.rebaseline()
        self.assertEqual(self.vwin(), lowered)
        self.turn_off()
        self.assertEqual(self.vwin(), lowered)
        self.turn_on()
        self.assertEqual(self.vwin(), lowered)
        # a valid number (with the daemon's misses= line) is kept as it is
        (self.base / 'waa/video-window').write_text('12\nmisses=1\n')
        self.rebaseline()
        self.turn_off()
        self.turn_on()
        self.assertEqual(self.vwin(), '12\nmisses=1\n')
        # an update INSTALL writes 8 again, over stock and over another number
        for before in (lowered, '4\n'):
            with self.subTest(before=before):
                (self.base / 'waa/video-window').write_text(before)
                self.menu1()
                self.assertEqual(self.vwin(), '8\n')
        # REMOVE (menu 4)
        r = self.i.fx.run_script('uninstall.sh')
        self.assertEqual(self.files(), [], r.stdout)

    def test_video_window_invalid_or_not_a_regular_file_is_replaced(self):
        self.menu1()
        p = self.base / 'waa/video-window'
        outside = self.root / 'outside'
        for bad in ('3\n', '13\n', '08\n', ' 8\n', 'stock8\n', '\n', '', 'dir', 'link'):
            with self.subTest(bad=bad):
                self.turn_off()
                if p.is_symlink() or p.is_file():
                    p.unlink()
                if bad == 'dir':
                    p.mkdir()  # an empty directory in its place (mv -f would move the new file into it)
                elif bad == 'link':
                    outside.write_text('stock\n')
                    p.symlink_to(outside)
                else:
                    p.write_text(bad)
                self.turn_on()
                self.assertEqual(self.vwin(), '8\n')
                if bad == 'link':
                    self.assertEqual(outside.read_text(), 'stock\n', 'the link target was not written')
        # absent at TURN ON (a REMOVE-era install, or deleted by hand): 8
        self.turn_off()
        p.unlink()
        self.turn_on()
        self.assertEqual(self.vwin(), '8\n')

    def test_video_window_not_written_with_wireless_off(self):
        r = self.i.install()  # prepared, not turned on
        self.assertIn('fixture: not turned on (no target guard)', r.stdout)
        self.assertFalse((self.base / 'waa/video-window').exists())
        self.menu1()
        self.turn_off()
        (self.base / 'waa/video-window').unlink()
        self.rebaseline()  # a rebaseline while off writes nothing either
        self.assertFalse((self.base / 'waa/video-window').exists())

    def aac_install(self):
        """The v1.6.3 car with wireless on: stream-mode aac and both derived files on the pinned player."""
        self.menu1()
        (self.base / 'waa/stream-mode').write_text('aac\n')
        self.rebaseline()
        self.assertEqual(self.files(), AAC)

    def cut_install(self, after):
        """INSTALL (an update) with the power cut right after the mv whose target ends with `after`: the
        mv completes, then the installer dies (the g9 gate's cut points, in-process)."""
        stub = self.root.parent / 'cut-bin'
        stub.mkdir(exist_ok=True)
        (stub / 'mv').write_text('#!/bin/sh\n/bin/mv "$@"; rc=$?\n'
                                 'for a; do last=$a; done\n'
                                 'case "$last" in *%s) kill -9 $PPID;; esac\nexit $rc\n' % after)
        (stub / 'mv').chmod(0o755)
        with patch.dict(os.environ, {'PATH': '%s:%s' % (stub, os.environ['PATH'])}):
            r = self.i.install(target=True, ok=False)
        self.assertNotEqual(r.returncode, 0)
        self.assertTrue((self.base / after).exists(), r.stdout + r.stderr)
        return r

    def assert_no_aac_advert(self):
        """What the shim reads at the next start: an aac first line AND a derived file (waa_shim.c H12)."""
        mode = self.base / 'waa/stream-mode'
        first = mode.read_text().split('\n')[0] if mode.is_file() and not mode.is_symlink() else ''
        derived = [n for n in STREAM if os.path.lexists(self.base / 'waa' / n)]
        self.assertFalse(first == 'aac' and derived, (first, derived))

    def cut_leaves_stock(self, after):
        """adv14 D02: the old aac and its derived files are reset and verified before the update publishes
        anything; a cut right after the new candidate or the new install record must not boot an AAC
        offer with the new code."""
        self.aac_install()
        self.cut_install(after)
        self.assert_no_aac_advert()
        self.assertEqual((self.files(), self.mode()), (['stream-mode', 'video-window'], 'stock\nwhy=selftest-error\n'))

    def test_update_cut_after_the_new_candidate_leaves_no_aac_advert(self):
        self.cut_leaves_stock('guard/normal.waa.trial')

    def test_update_cut_after_the_install_record_leaves_no_aac_advert(self):
        self.cut_leaves_stock('installed.txt')

    def failing_mv(self, suffix, nth=0):
        """PATH stand-in for mv that refuses the rename onto a path ending with `suffix` (the nth
        such rename, 1-based; 0: every one), as a full or failing flash would; the rest run."""
        stub = self.root.parent / 'mv-bin'
        stub.mkdir(exist_ok=True)
        count = self.root.parent / 'mv-count'
        count.write_text('')
        (stub / 'mv').write_text('#!/bin/sh\nfor a; do last=$a; done\n'
                                 'case "$last" in *%s) echo x >> %s\n'
                                 '  n=$(wc -l < %s); [ %d != 0 ] && [ "$n" != %d ] || exit 1;; esac\n'
                                 'exec /bin/mv "$@"\n' % (suffix, count, count, nth, nth))
        (stub / 'mv').chmod(0o755)
        return patch.dict(os.environ, {'PATH': '%s:%s' % (stub, os.environ['PATH'])})

    def test_install_ending_on_keeps_the_verified_selection(self):
        """adv14b2 codex I1: INSTALL resets and checks the selection before it publishes; one that
        ends with wireless on keeps it (no second reset at the end). Before, the end rewrote both
        files again, removing each first and ignoring a failure: a refused second rename of
        video-window left none at all, and the trial ran the stock window."""
        self.menu1()
        with self.failing_mv('waa/video-window', nth=2):
            r = self.i.install(target=True)
        self.assertIn('Wireless AA (optional) prepared', r.stdout)
        self.assertEqual((self.files(), self.mode(), self.vwin()), (['stream-mode', 'video-window'], 'stock\nwhy=selftest-error\n', '8\n'))

    def test_install_end_state_for_every_earlier_selection(self):
        """INSTALL's end (adv14b2 I1: no second reset) leaves the selection the self-test decided for
        every cell: wireless on or off, stream-mode absent, stock, aac or invalid, video-window absent,
        8, the daemon's stock or invalid. On: aac with its derived files and window 8 (the stand-in's
        self-test passed); off: none of the stream files, but the current build's passing marker is
        kept so a later TURN ON starts in aac (A08)."""
        self.menu1()
        modes = {'absent': None, 'stock': 'stock\nwhy=aac-error\n', 'aac': 'aac\n', 'invalid': 'mp3\n'}
        wins = {'absent': None, '8': '8\n', 'stock': 'stock\nwhy=vwin-no-video\n', 'invalid': '13\n'}
        for on in (True, False):
            for mname, mode in modes.items():
                for wname, win in wins.items():
                    with self.subTest(on=on, mode=mname, window=wname):
                        if not on:
                            self.turn_off()
                        for name, text in (('stream-mode', mode), ('video-window', win)):
                            f = self.base / 'waa' / name
                            f.unlink(missing_ok=True)
                            if text is not None:
                                f.write_text(text)
                        if mname == 'aac':
                            self.rebaseline() if on else None
                        self.selftest_install('pass', target=True)
                        if on:
                            self.assertEqual((self.files(), self.mode(), self.vwin()),
                                             (AAC, 'aac\n', '8\n'))
                        else:
                            self.assertEqual(self.files(), [])
                            self.pass_probation()
                            self.turn_on()
                            self.assertEqual(self.marker(),
                                             'pass ms=1899 bytes=534376 build=' + self.marker_build() + '\n')
                            self.assertEqual((self.files(), self.mode()), (AAC, 'aac\n'))

    def test_a_refused_rename_keeps_the_old_file(self):
        """A mode file is replaced by a new file renamed over it, never removed first: a rename that
        fails leaves the old file (TURN ON over an invalid video-window: the preload then runs the
        stock window, as for an absent one; before, the old file was gone first)."""
        self.menu1()
        self.turn_off()
        (self.base / 'waa/video-window').write_text('13\n')
        with self.failing_mv('waa/video-window'):
            subprocess.run(['sh', str(self.bundle / 'waa_arm.sh')], capture_output=True, stdin=subprocess.DEVNULL,
                           env=dict(self.env, PATH=os.environ['PATH']))
        self.assertEqual((self.base / 'waa/video-window').read_text(), '13\n')
        self.assertFalse(list((self.base / 'waa').glob('*.new.*')))

    def test_directory_at_the_mode_path_is_replaced(self):
        self.menu1()
        self.turn_off()
        (self.base / 'waa/stream-mode').unlink()
        (self.base / 'waa/stream-mode').mkdir()
        self.turn_on()
        self.assertTrue((self.base / 'waa/stream-mode').is_file())
        self.assertEqual(self.mode(), 'stock\nwhy=selftest-error\n')

    def test_a_non_empty_directory_at_a_derived_path_keeps_wireless(self):
        """adv14b2 codex I2 (hy4 F7, opus O7): a leftover directory with content at a derived file's
        path, which no removal here deletes, cannot be read as an attribute file (waa/shim
        create_choose opens a private regular file only), and stream-mode says stock: the audio is
        provably stock and wireless stays prepared. Before, wireless was dropped after the new
        version was published, and every later INSTALL failed the same way."""
        self.aac_install()
        d = self.base / 'waa/aap-ucp.aac.xml'
        d.unlink()
        d.mkdir()
        (d / 'x').write_text('x')
        r = self.i.install(target=True)
        self.assertIn('Wireless AA (optional) prepared', r.stdout)
        self.assertTrue(os.path.lexists(self.base / 'guard/normal.waa.trial'))
        self.assertEqual(self.mode(), 'stock\nwhy=selftest-error\n')
        self.assert_no_aac_advert()

    def test_an_empty_directory_at_a_derived_path_is_removed(self):
        """adv14b2 opus O7 / hy4 F7: an empty directory placeholder at a derived file's path goes at
        INSTALL (as one at the mode paths does); a non-empty one stays (above) and is harmless."""
        self.aac_install()
        d = self.base / 'waa/aap-plain.aac.xml'
        d.unlink()
        d.mkdir()
        r = self.i.install(target=True)
        self.assertIn('Wireless AA (optional) prepared', r.stdout)
        self.assertFalse(os.path.lexists(d))
        self.assert_no_aac_advert()

    def test_install_window_failure_keeps_wireless(self):
        """A video-window that cannot be written is the stock window (or the old valid value the file
        keeps), not "no wireless": INSTALL says the window tuning is not applied and prepares wireless."""
        self.menu1()
        lowered = 'stock\nwhy=vwin-no-video\n'
        (self.base / 'waa/video-window').write_text(lowered)
        with self.failing_mv('waa/video-window'):
            r = self.i.install(target=True)
        self.assertEqual(self.vwin(), lowered)
        self.assertIn('Wireless AA video window: not set to 8', r.stdout)
        self.assertIn('Wireless AA (optional) prepared', r.stdout)
        self.assertEqual(self.mode(), 'stock\nwhy=selftest-error\n')

    def test_unprovable_audio_fails_before_the_old_install_changes(self):
        """Only an audio selection that cannot be proved stock fails, and INSTALL stops before its point
        of no return (the disarm): the old aac cannot be replaced (a refused rename), so INSTALL fails
        and the installed version, its candidate and its arming stay as they were."""
        self.aac_install()
        keep = {n: (self.base / n).read_bytes() for n in ('installed.txt', 'guard/normal.waa.trial', 'guard/waa-prepare')}
        armed = sorted(n for n in ('guard/arm', 'guard/persist') if (self.base / n).exists())
        self.assertTrue(armed)
        with self.failing_mv('waa/stream-mode'):
            r = self.i.install(target=True, ok=False)
        self.assertNotEqual(r.returncode, 0)
        self.assertIn('compressed-audio selection decided by this INSTALL cannot be written and verified', r.stdout + r.stderr)
        self.assertEqual({n: (self.base / n).read_bytes() for n in keep}, keep)
        self.assertEqual(sorted(n for n in ('guard/arm', 'guard/persist') if (self.base / n).exists()), armed)
        self.assertFalse((self.base / 'pending').exists())
        self.assert_no_aac_advert()


# Only this module's own cases: the inherited WithGuard cases run in test_waa_install.
for _name in dir(w.WithGuard):
    if _name.startswith('test_') and _name not in Stream.__dict__:
        setattr(Stream, _name, None)

if __name__ == '__main__':
    unittest.main()
