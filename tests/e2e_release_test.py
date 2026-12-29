#!/usr/bin/env python3
"""End-to-end emulation of a car for a unified release ZIP: the two upgrade cases of a release, and
one short case for a start neither of them has.

  stock     a clean stock car -> the release
  previous  a clean stock car -> the previous official release -> the release
  partial   a stock car with AA TOUCH already there and touch while driving half set -> the
            release's INSTALL only (the real TouchTune must finish it)

The clean stock car is a full copy of the stock NA 74.00.324A rootfs with nothing on the persistent
partitions and the factory NVRAM: no trace of AA DR, CMU TUNE, AA TOUCH or TouchTune. It is the
owner's car with those traces removed: the car's own export of 2026-10-25 (sm files with the AA
TOUCH lines, autostart with AA DR's two blocks) without them is the stock root's files byte for
byte, which the start checks. The previous official release is the highest vX.Y.Z below the
release's own number among the releases GitHub lists as published (no draft, no prerelease; a test
build X.Y.Z.N is never one), and its ZIP is the one GitHub published, stating that number itself
(tools/release_build.py previous_release_zip: kept in out/previous-release once fetched). No list
of earlier releases is kept by hand. What the release has to update on that car is read from the
two ZIPs (the CMU TUNE, AA DR and AA TOUCH versions each carries), not from the screen: every newer
part must be an UPDATE row, INSTALL must be there, and after it the car has exactly the release's
versions. In every case, after INSTALL and after the restart, each file the release installs is on
the car with the release's bytes (PLACES below: AA DR, wireless AA, CMU TUNE, AA TOUCH); and every
file of the release ZIP must be either one of those or listed as used from the stick only
(USB_ONLY), so a file a later release starts to install is compared too. Only when the release
carries nothing newer than the previous one (only the packaging changed) may the first screen offer
no INSTALL: then nothing on the car may change and nothing restarts.

The partial car is the owner's car as it was before the first unified release: AA TOUCH installed
(the three lines of the car's own sm files), and of touch while driving only the LVDS speed lock
turned off in the stock diagnostic menu, with Common.js stock and the BCM key never created (the
car's own touch log of 2026-11-06: "DRIVE_TOUCH|off Common.js=stock bus=enable lvds=disable").

Car side runs exactly as shipped: the release ZIP's files, the CMU's own BusyBox 1.19 (ash, awk,
sed, md5sum ... every applet) and openssl under qemu-arm, the real mazda-aa-dr scripts (trial,
install.sh, rebaseline.sh, export_logs.sh, uninstall.sh) in their fixture mode, AA TOUCH added by
the release's own installer.

Stand-ins (things a PC cannot run as on the car), each said in the report:
  - jci-dialog: answers from a script, logs every screen
  - dbus-send (SafeReboot): logs the request
  - mx5dr-guard at a start: the same source built with MX5DR_GUARD_TESTING (the production build
    refuses a non-root user); the boot is emulated as autostart does it: enable after menu 1, then
    select on the next boot
  - mx5dr-guard as touch.sh reads it (the wireless state): the installed file itself, the release's
    production ARM build, never replaced. This emulation's shell starts host programs only, so the
    stick's touch.sh gets one word in front of that one call (put_usb), a launcher that runs the
    installed file as on the car: as root with the car root as / (PRoot, qemu-arm). The two boot
    records it reads name the trial under the fixture root, because the testing build wrote them;
    the launcher shows it copies that name the trial as on the car (/tmp/mx5dr-trial-...)
  - sha256: the CMU has no sha256sum, so AA DR uses its ARM helper; here a sha256sum is on PATH
  - TouchTune runs for real with its own root prefix (MZD_ROOT); its NVRAM setters are the stock
    /jci/scripts ones with the /sys path moved under the car root; `mount -o rw|ro,remount /` edits
    the car root's mount table. Its SafeReboot goes to an absolute /usr/bin/dbus-send that qemu
    cannot redirect, so it is not accepted here and the installer requests the restart itself
  - install.sh: in fixture mode it stages only; one line is changed so it runs the guard's enable
    as on the car (the test bundle's SHA256SUMS follows)

Pre-release check (run by release.sh unified, once per case; README.md "릴리즈 절차"). Needs the
private inputs under private/ and aa-dr/private-data/ (not in Git); without them it says SKIP and
exits 0. On the clean car INSTALL adds all four parts and TouchTune runs; after the previous
release they are there already, and the release updates what it carries newer.
Usage: python3 tests/e2e_release_test.py <release ZIP> stock|previous|partial [work dir]
"""
import hashlib, os, re, shutil, subprocess, sys, tempfile, time, zipfile
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
if len(sys.argv) not in (3, 4) or sys.argv[2] not in ('stock', 'previous', 'partial'):
    sys.exit(__doc__.strip().splitlines()[-1])
CASE = sys.argv[2]
REL_ZIP = Path(sys.argv[1]).resolve()          # e.g. out/release-v1.1.1/mazda-cmu-tune-v1.1.1.zip
def zip_version(z):   # the CMU TUNE in a release ZIP
    with zipfile.ZipFile(z) as f:
        return f.read('cmutune/version.txt').decode().split()[0]
def dr_version(z):   # the AA DR bundle in a release ZIP
    with zipfile.ZipFile(z) as f:
        return f.read('bundle-version').decode().strip()
def at_version(z):   # the oem-aa-mod package in a release ZIP ('' when it has none)
    with zipfile.ZipFile(z) as f:
        if 'third_party/oem-aa-mod/SOURCE.txt' not in f.namelist():
            return ''
        return f.read('third_party/oem-aa-mod/SOURCE.txt').decode().split()[1]
NEW, DR_NEW, AT_NEW = zip_version(REL_ZIP), dr_version(REL_ZIP), at_version(REL_ZIP)
def newer(old, new):   # version order by the numbers alone: 1.0.9 < 1.0.10
    return [int(n) for n in re.findall(r'\d+', old)] < [int(n) for n in re.findall(r'\d+', new)]
WORK = Path(sys.argv[3] if len(sys.argv) == 4 else tempfile.mkdtemp(prefix='cmutune-e2e-')).resolve()
# E2E_ROOTFS, E2E_EXPORT, E2E_QEMU, E2E_PROOT: the private inputs when they are elsewhere (release.sh sets them)
ROOTFS = Path(os.path.abspath(os.environ.get('E2E_ROOTFS') or REPO / 'private/firmware/na-74.00.324A/rootfs'))
EXPORT = Path(os.path.abspath(os.environ.get('E2E_EXPORT') or REPO / 'aa-dr/private-data/vehicle-logs/cmu-20261025/logs'))
QEMU = Path(os.path.abspath(os.environ.get('E2E_QEMU') or REPO / 'private/tools/qemu/bin/qemu-arm'))
PROOT = Path(os.path.abspath(os.environ.get('E2E_PROOT') or REPO / 'private/tools/qemu/root/usr/bin/proot'))
missing = [str(p) for p in (ROOTFS / 'bin/busybox', EXPORT / 'jci/sm/sm.conf', QEMU, PROOT) if not p.exists()]
if missing:
    print('SKIP: private inputs missing: ' + ', '.join(missing)); sys.exit(0)
PREV_ZIP = None   # the previous official release, found from the release's own number
if CASE == 'previous':
    sys.path.insert(0, str(REPO / 'tools'))
    import release_build
    number = release_build.zip_release(REL_ZIP)
    PREV_ZIP = Path(release_build.previous_release_zip(number, REPO / 'out/previous-release'))
    OLD, DR_OLD, AT_OLD = zip_version(PREV_ZIP), dr_version(PREV_ZIP), at_version(PREV_ZIP)
    print(f'previous official release of {number}: {PREV_ZIP.name} (CMU TUNE {OLD}, AA DR {DR_OLD}, oem-aa-mod {AT_OLD})', flush=True)
    # What the release must update on that car is read from the two ZIPs, never from the screen under test
    MUST = [n for n, old, new in (('CMU TUNE', OLD, NEW), ('AA DR', DR_OLD, DR_NEW), ('AA TOUCH', AT_OLD, AT_NEW)) if newer(old, new)]
# INSTALL has to be offered unless the car is the previous release's and this one carries nothing newer
# (only its packaging changed); a car without the previous release always has something to add
OFFERED = not PREV_ZIP or bool(MUST)

results = []
def check(name, cond, detail=''):
    results.append((bool(cond), name))
    print(('ok   ' if cond else 'FAIL ') + name + ('' if cond or not detail else f'\n     {detail}'), flush=True)

def sh(cmd, **kw):
    return subprocess.run(cmd, shell=True, text=True, capture_output=True, **kw)

def md5(p):
    return hashlib.md5(Path(p).read_bytes()).hexdigest()

def finish():
    bad = [n for okk, n in results if not okk]
    print(f'\n{len(results) - len(bad)}/{len(results)} passed')
    sys.exit(1 if bad else 0)

# ---------------------------------------------------------------- tools
if WORK.exists():
    shutil.rmtree(WORK)
WORK.mkdir(parents=True)
BIN = WORK / 'bb119'; (BIN / 'bin').mkdir(parents=True)
apps = subprocess.run([str(QEMU), '-L', str(ROOTFS), str(ROOTFS / 'bin/busybox'), '--list'],
                      text=True, capture_output=True, check=True).stdout.split()
for a in apps:
    if a in ('reboot', 'halt', 'poweroff', '[', '[['):
        continue
    w = BIN / 'bin' / a
    w.write_text(f'#!/bin/sh\nexec {QEMU} -L {ROOTFS} {ROOTFS}/bin/busybox {a} "$@"\n'); w.chmod(0o755)
# the one deviation on PATH: a sha256sum (the car hashes with AA DR's ARM helper instead)
(BIN / 'bin/sha256sum').write_text('#!/bin/sh\nexec /usr/bin/sha256sum "$@"\n'); (BIN / 'bin/sha256sum').chmod(0o755)
CMU_SH = BIN / 'cmu-sh'
CMU_SH.write_text(f'#!/bin/sh\nPATH={BIN}/bin; export PATH\nexec {QEMU} -L {ROOTFS} {ROOTFS}/bin/busybox sh "$@"\n')
CMU_SH.chmod(0o755)
OPENSSL = BIN / 'openssl'
OPENSSL.write_text(f'#!/bin/sh\nexec {QEMU} -L {ROOTFS} {ROOTFS}/usr/bin/openssl "$@"\n'); OPENSSL.chmod(0o755)
GUARD = WORK / 'guard-testing'
subprocess.run(['g++', '-std=c++11', '-O1', '-DMX5DR_GUARD_TESTING', str(REPO / 'aa-dr/src/guard/guard.cpp'),
                str(REPO / 'aa-dr/src/runtime/sha256.cpp'), '-o', str(GUARD)], check=True)

# ---------------------------------------------------------------- the car
F = WORK / 'car'
shutil.copytree(ROOTFS, F, symlinks=True)
for d in ('data', 'data_persist', 'tmp', 'var', 'mnt', 'media', 'resources', 'root'):
    p = F / d
    if p.is_symlink() or p.is_file():
        p.unlink()
    p.mkdir(exist_ok=True)
(F / '.mx5dr-fixture').touch()
# /data is the car's persistent /mnt/data; its syslog-ng.conf starts as the stock one
(F / 'data/log').mkdir(parents=True); shutil.copy(ROOTFS / 'etc/syslog-ng.conf', F / 'data/log/syslog-ng.conf')
STOCK_AUTOSTART = md5(ROOTFS / 'usr/bin/autostart')
oa = F / 'data_persist/oem-aa-mod'   # AA TOUCH, once an INSTALL has added it
# Touch while driving as the factory leaves it: Common.js stock, neither speed-restriction key
# created yet (TouchTune's rule, car/drivetouch.sh: a key not created reads "enable")
cj = F / 'jci/gui/common/js/Common.js'
STOCK_COMMON = md5(cj)
nv = F / 'sys/class/nvram/nv-config'; (nv / 'keys').mkdir(parents=True, exist_ok=True)
(nv / 'add').write_text(''); (nv / 'commit').write_text('')
wd = F / 'sys/class/gpio/Watchdog Disable'; wd.mkdir(parents=True, exist_ok=True); (wd / 'value').write_text('0\n')
# the stock NVRAM setters, with their /sys paths under the car root (TouchTune calls them)
SETTERS = WORK / 'jci-scripts'; SETTERS.mkdir()
for n in ('set_speed_restriction_config.sh', 'set_lvds_speed_restriction_config.sh'):
    # run by the car's shell, as /bin/sh is on the CMU (they use ash's `==`)
    body = (ROOTFS / 'jci/scripts' / n).read_text().replace('/sys/class/nvram', f'{F}/sys/class/nvram')
    (SETTERS / n).write_text(body.replace('#!/bin/sh', f'#!{CMU_SH}', 1))
    (SETTERS / n).chmod(0o755)
# /proc as the CMU shows it
proc = F / 'proc'; shutil.rmtree(proc); (proc / 'self').mkdir(parents=True)
(proc / 'sys/kernel/random').mkdir(parents=True)
USB = F / 'tmp/mnt/sda1'; USB.mkdir(parents=True)
(proc / 'self/mounts').write_text(f'rootfs / rootfs rw 0 0\n/dev/root / ext3 ro,relatime 0 0\n'
                                  f'/dev/sda1 {USB} vfat rw,relatime 0 0\n')
# mount: only the root remounts change anything, as on the car (other remounts are no-ops here)
(BIN / 'bin/mount').write_text(f'''#!/bin/sh
echo "mount $*" >> {WORK}/mount.calls
[ "$1" = -o ] || exit 0
case "$2" in rw,remount|remount,rw) m=rw;; ro,remount|remount,ro) m=ro;; *) exit 0;; esac
[ "$3" = / ] || exit 0
/usr/bin/awk -v m="$m" '$2 == "/" && $1 != "rootfs" {{ sub(/^r[ow]/, m, $4) }} {{ print }}' {proc}/self/mounts > {proc}/self/mounts.new &&
    /usr/bin/mv {proc}/self/mounts.new {proc}/self/mounts
'''); (BIN / 'bin/mount').chmod(0o755)
(proc / 'mounts').symlink_to('self/mounts')
(proc / 'uptime').write_text('400.00 100.00\n')
(proc / 'loadavg').write_text('0.1 0.2 0.3 1/100 1\n')
shutil.copy('/proc/meminfo', proc / 'meminfo')
boot_n = [0]
def new_boot():
    boot_n[0] += 1
    (proc / 'sys/kernel/random/boot_id').write_text('%08x-1234-1234-1234-0123456789ab\n' % (0x87650000 + boot_n[0]))
new_boot()
# stand-ins: jci-dialog and dbus-send
ANS = WORK / 'answers'; DLOG = WORK / 'dialogs'; RLOG = WORK / 'reboots'
dlg = F / 'jci/tools/jci-dialog'
if dlg.exists() or dlg.is_symlink():
    dlg.unlink()
# An answer is a number (the button's position) or @LABEL (the button with that label, wherever it
# sits: the first screen has two buttons, or three with WIRELESS AA in the middle). ?@LABEL is
# pressed only when this screen has that button; otherwise it is skipped for the next answer.
dlg.write_text(f'''#!/bin/sh
kind=$1; text=''; l0=; l1=; l2=
for a in "$@"; do case "$a" in --text=*) text=${{a#--text=}};; --ok-label=*) l0=${{a#--ok-label=}};;
    --cancel-label=*) l1=${{a#--cancel-label=}};; --button3-label=*) l2=${{a#--button3-label=}};; esac; done
echo "$kind|$text" >> {DLOG}
[ "$kind" = --info ] && exit 0
while :; do
    a=$(head -n 1 {ANS} 2>/dev/null); sed -i 1d {ANS} 2>/dev/null
    [ -n "$a" ] || {{ echo NO_ANSWER >> {DLOG}; exit 9; }}
    case "$a" in
        '?@'*|@*) want=${{a#\\?}}; want=${{want#@}}
            if [ "$want" = "$l0" ]; then exit 0; elif [ "$want" = "$l1" ]; then exit 1
            elif [ -n "$l2" ] && [ "$want" = "$l2" ]; then exit 2; fi
            case "$a" in '?@'*) continue;; esac
            echo "NO_LABEL $want" >> {DLOG}; exit 9;;
        *) exit "$a";;
    esac
done
''')
dlg.chmod(0o755)
ds = F / 'usr/bin/dbus-send'
ds.unlink()
# restart requests are logged; other calls (SAVE LOGS asks the location service for the GPS receiver version) are not
ds.write_text(f'#!/bin/sh\ncase "$*" in *SafeReboot*) echo "$*" >> {RLOG};; esac\necho "   int32 100"\n'); ds.chmod(0o755)

ENV = dict(os.environ, CMUTUNE_ROOT=str(F), MX5DR_FIXTURE_ROOT=str(F), MX5DR_FIXTURE_FINISH_WAIT='0',
           MX5DR_FIXTURE_GUARD=str(GUARD), MX5DR_GUARD_ROOT=str(F),
           # the guard a bundle installs, for install.sh's enable and its wireless turn-on in fixture
           # mode (a release whose install.sh does not know it gets the edited line of put_usb)
           MX5DR_FIXTURE_TARGET_GUARD=str(GUARD),
           CMUTUNE_WAIT_MAX='0', CMUTUNE_REBOOT_WAIT='1', CMUTUNE_TT_SETTLE='0', CMUTUNE_OPENSSL=str(OPENSSL),
           MZD_ROOT=str(F), MZD_OPENSSL=str(OPENSSL), MZD_FSYNC=str(BIN / 'bin/fsync'), MZD_JCI_SCRIPTS=str(SETTERS))

def guard(*args):
    return subprocess.run([str(GUARD), *args], env=ENV, text=True, capture_output=True)

def put_usb(zip_path):
    shutil.rmtree(USB); USB.mkdir()
    with zipfile.ZipFile(zip_path) as z:
        z.extractall(USB)
    # TouchTune stand-in (its installer has no root prefix): records the call
    # install.sh in fixture mode stages only; on the car it then runs the guard's enable. Do that
    # here too (the one edited line), and keep the bundle manifest true for the edited file.
    ins = USB / 'install.sh'
    a = "    echo 'Fixture staged only; target guard not executed.'"
    t = ins.read_text(); assert t.count(a) == 1
    ins.write_text(t.replace(a, '    if [ "$POLICY" = persistent ]; then MX5DR_GUARD_ROOT=$ROOT "$MX5DR_FIXTURE_GUARD" enable || '
                                "fail 'Enable command failed'; fi"))
    sums = USB / 'SHA256SUMS'
    new = hashlib.sha256(ins.read_bytes()).hexdigest()
    sums.write_text(''.join((new + '  install.sh\n') if l.split()[1:] == ['install.sh'] else l + '\n'
                            for l in sums.read_text().splitlines()))
    # touch.sh starts the installed guard through the launcher (GUARD_RUN): the one edited word
    tch = USB / 'cmutune/touch.sh'
    t = tch.read_text(); assert t.count(GUARD_CALL) == 1
    tch.write_text(t.replace(GUARD_CALL, GUARD_CALL.replace('"$g"', f'"{GUARD_RUN}" "$g"')))

def run_touch(*answers, label):
    DLOG.write_text(''); ANS.write_text(''.join(f'{a}\n' for a in answers))
    before = RLOG.read_text() if RLOG.exists() else ''
    t0 = time.time()
    r = subprocess.run([str(CMU_SH), str(USB / 'cmutune/touch.sh')], env=ENV, text=True,
                       capture_output=True, cwd=str(F), timeout=3600)
    after = RLOG.read_text() if RLOG.exists() else ''
    dialogs = DLOG.read_text()
    (WORK / f'{label}.dialogs').write_text(dialogs)
    log = USB / 'cmutune-touch-log.txt'
    if log.exists():
        shutil.copy(log, WORK / f'{label}.touch-log.txt')
    print(f'---- {label}: exit={r.returncode} {time.time() - t0:.0f}s', flush=True)
    for line in dialogs.splitlines():
        print('     | ' + line.replace('\\n', ' / ')[:230])
    return r, dialogs, after[len(before):]

def boot(enable):
    """A restart as the car does it: menu 1's enable (skipped by install.sh in fixture mode), a new
    boot id, then autostart's select while the SM runs the trial."""
    out = []
    if enable:
        e = guard('enable'); out.append(f'enable={e.returncode} {e.stderr.strip()}')
    new_boot()
    s = guard('select', '/jci/sm/sm.conf'); out.append(f'select={s.returncode} {s.stdout.strip()} {s.stderr.strip()}')
    trial = s.stdout.strip()
    # the SM process of this boot (pid 266 on the car), with what AA DR's purge reads of every
    # process: maps, fd, cmdline. Without a selected trial it runs the stock configuration.
    p = proc / '266'; p.mkdir(exist_ok=True); (p / 'maps').write_text(''); (p / 'fd').mkdir(exist_ok=True)
    conf = trial[len(str(F)):].encode() if s.returncode == 0 and trial else b'/jci/sm/sm.conf'
    (p / 'cmdline').write_bytes(b'\0'.join([b'/jci/sm/sm', b'-f', conf, b'-e', b'/tmp/smevents.txt']) + b'\0')
    print('     boot: ' + '; '.join(out), flush=True)

def collector_ack():
    """Stand-in for the collector, which this emulation does not run: its freeze acknowledgement
    of the current boot (logs/capture.done), as the collector writes it when SAVE LOGS stops it.
    Only for a stick with the wireless parts: with wireless evidence AA DR verifies the capture
    before it calls the wireless logs complete (a save without it stays "not complete", by design),
    while the save without wireless already passes on an unconfirmed freeze."""
    if (USB / 'waa_arm.sh').exists() and (F / 'data_persist/mx5-aa-dr/logs').is_dir():
        (F / 'data_persist/mx5-aa-dr/logs/capture.done').write_text((proc / 'sys/kernel/random/boot_id').read_text())

def rebaseline_check():
    r = subprocess.run([str(CMU_SH), str(F / 'data_persist/mx5-aa-dr/tools/rebaseline.sh'), '--check'],
                       env=ENV, text=True, capture_output=True, stdin=subprocess.DEVNULL)
    return r.returncode, (r.stdout.strip().splitlines() or [''])[-1]

def installed():
    p = F / 'data_persist/mx5-aa-dr/installed.txt'
    return p.read_text() if p.exists() else ''

def dr_car():   # AA DR's version on the car: the version= line of its install record (car/touch.sh car_version)
    return (re.findall(r'^version=(.*)$', installed(), re.M) or [''])[0]

# Every file of the release ZIP is one of two kinds. PLACES: INSTALL copies it onto the car as it is
# (member pattern -> its place under the car root): AA DR and its wireless parts
# (aa-dr/packaging/install.sh; common.sh WAA_FILES, publish_waa), CMU TUNE (car/menu install_runtime
# and installed-version, car/lib.sh radio_on) and AA TOUCH (car/aatouch.sh). USB_ONLY: it is used
# from the stick and is never a file of the car's install (pattern, why). A member that is neither
# fails the test with its name, so a file the release starts to install cannot go uncompared.
DR, CT, AT = 'data_persist/mx5-aa-dr/', 'data_persist/cmu-tune/', 'data_persist/oem-aa-mod/'
PLACES = (
    (r'(libmx5dr(-vimtap|-ldstap)?\.so|mx5dr-collector|tunnels-v1\.(bin|manifest\.json)|MAP_DATA_NOTICE\.md)', DR + r'\1'),
    (r'(mx5dr-guard)', DR + r'guard/\1'),
    (r'((common|arm|rebaseline|uninstall|export_logs|start_collector|stop_collector|finish_capture|trial_status|startup_diagnostics'
     r'|waa_arm|start_waa|stop_waa|waa_export)\.sh|(edit_service|edit_autostart|edit_bds|trial_status)\.awk|(bt|firmware)\.sha256'
     r'|mx5dr-sha256)', DR + r'tools/\1'),
    (r'(waa/.+)', DR + r'\1'),
    (r'cmutune/(legacy\.txt|lib\.sh|manifest\.txt|profiler\.sh|boot\.sh|stock-md5\.txt|recipes/(?:camwarn\.bin|tranlogo\.trim|looplogo\.copy)|meters/.+)', CT + r'\1'),
    (r'cmutune/version\.txt', CT + 'installed-version'),
    (r'cmutune/radio-pick', CT + 'radio/pick'),
    (r'cmutune/radio-native', CT + 'radio/pick-native'),
    (r'third_party/oem-aa-mod/(libpatch-[^/]+\.so)', AT + r'\1'),
    (r'third_party/oem-aa-mod/resources/(aap_system_attributes[^/]*\.xml)', r'etc/\1'),
)
USB_ONLY = (
    (r'[^/]+\.up|(third_party/touchtune/)?jci-autoupdate|js/run\.js|mp3/[a-d]\.mp3|(CMUTUNE|MX5DR-TOUCH)\.ID',
     'how the car starts the stick (the update-file name, the music-player entry) and the marks that name the stick'),
    (r'install\.sh|touch\.sh|trial|(purge|prune_logs|reboot_cmu|waa_save_snapshots|waa_space)\.sh|analyze_logs\.py'
     r'|cmutune/(menu|touch\.sh|aatouch\.sh|drivetouch\.sh|smedit\.awk|textedit\.awk)',
     'the installers, screens and tools that run from the stick (analyze_logs.py: on a PC)'),
    (r'cmutune/btfast-set(\.md5)?', 'the opt-in item btfast: copied to the car only when the stick asks for it (CMUTUNE-BTFAST)'),
    (r'cmutune/recipes/(?!(?:camwarn\.bin|tranlogo\.trim|looplogo\.copy)$)[^/]+|cmutune/radio-native\.md5',
     "what CMU TUNE edits the car's own files with, what the diagnostic module is made from, the md5 the selector's stock path is held to"),
    (r'SHA256SUMS|(libmx5dr(-vimtap|-ldstap)?\.so|mx5dr-(collector|guard|sha256)|tunnels-v1\.bin|waa-recovery)\.sha256',
     'checksums INSTALL checks the stick with'),
    (r'(INSTALL_KO|SHELL_INSTALL_KO|USB_ENTRY_NOTICE)\.md|LICENSE\.txt|build-info\.json|bundle-(version|default-mode)'
     r'|cmutune/(build-info|release)\.txt|third_party/oem-aa-mod/(LICENSE|SOURCE\.txt)|third_party/touchtune/BUNDLED\.txt',
     'guides, licences and the labels INSTALL reads (the versions it leaves on the car have their own checks)'),
    (r'mx5dr\.conf|third_party/oem-aa-mod/resources/libpatch\.conf',
     "settings as shipped: INSTALL writes AA DR's anew for the mode, and AA TOUCH's stay the car's own over an update (its own check)"),
    (r'third_party/touchtune/(LAUNCHER\.(NAME|bin)|LICENSE|NOTICE|PAYLOAD\.SHA256|SOURCE\.txt|TOUCHTUNE\.ID|VERSION|install-patches\.sh|lib/.+|patches/.+)',
     "touch while driving: runs from a copy in the car's RAM (/tmp) and leaves only edits of the car's own files"),
)
def unlisted():   # the release ZIP's files that are in neither list
    with zipfile.ZipFile(REL_ZIP) as z:
        return [n for n in z.namelist() if n[-1] != '/' and not any(re.fullmatch(pat, n) for pat, _ in PLACES + USB_ONLY)]

def release_files(when):
    """One check for all of them: each file the release installs is on the car with the release's
    bytes. What the car writes into those folders itself is not this check's business."""
    with zipfile.ZipFile(REL_ZIP) as z:
        want = {m.expand(to): z.read(n) for n in z.namelist() for pat, to in PLACES for m in [re.fullmatch(pat, n)] if m and n[-1] != '/'}
    stale = sorted(t for t, b in want.items() if not (F / t).is_file() or (F / t).read_bytes() != b)
    check(f"{when}: all {len(want)} files the release installs are the release's on the car (AA DR, wireless AA, CMU TUNE, AA TOUCH)",
          not stale, f"not the release's: {stale}")

def ct_version():
    p = F / 'data_persist/cmu-tune/installed-version'
    return p.read_text().strip() if p.exists() else ''

print(f'car root {F}', flush=True)
# The clean car is the owner's car with the traces removed: the car's own files (the 2026-10-25
# export) without the AA TOUCH lines and AA DR's two autostart blocks are the stock root's.
SM_FILES = ('jci/sm/sm.conf', 'jci/sm/sm_WCP.conf')
def car_without_traces(rel):
    out, block = [], False
    for l in (EXPORT / rel).read_text().splitlines(True):
        block = block or l.startswith('# MX5DR ONE-BOOT BEGIN')
        if not block and '/data_persist/oem-aa-mod/' not in l:
            out.append(l)
        block = block and not l.startswith('# MX5DR ONE-BOOT END')
    return ''.join(out)
check("start: the owner's car without the AA TOUCH lines and AA DR's autostart blocks is the stock root (sm.conf, sm_WCP.conf, autostart)",
      all(car_without_traces(n) == (ROOTFS / n).read_text() for n in (*SM_FILES, 'usr/bin/autostart')))
check('start: clean stock car (nothing on the persistent partitions but the stock syslog-ng.conf; no AA TOUCH line, AA DR block, '
      'TouchTune patch or speed-restriction key)',
      not any((F / 'data_persist').iterdir()) and [str(q.relative_to(F / 'data')) for q in (F / 'data').rglob('*')] == ['log', 'log/syslog-ng.conf']
      and all('/data_persist/' not in (F / n).read_text() for n in SM_FILES) and 'MX5DR' not in (F / 'usr/bin/autostart').read_text()
      and 'MZD_TOUCH_WHILE_DRIVING' not in cj.read_text() and not any((nv / 'keys').iterdir()))
if CASE == 'partial':
    # AA TOUCH as on the owner's car: its lines in the car's own sm files, its files as the release has them
    for n in SM_FILES:
        shutil.copy(EXPORT / n, F / n)
    oa.mkdir()
    with zipfile.ZipFile(REL_ZIP) as z:
        for m in z.namelist():
            if m.startswith('third_party/oem-aa-mod/') and m.endswith('.so'):
                (oa / Path(m).name).write_bytes(z.read(m))
            if m == 'third_party/oem-aa-mod/resources/libpatch.conf':
                (oa / 'libpatch.conf').write_bytes(z.read(m))
            if m.startswith('third_party/oem-aa-mod/resources/aap_system_attributes'):
                (F / 'etc' / Path(m).name).write_bytes(z.read(m))
    # touch while driving half set: only the diagnostic menu's LVDS key; Common.js stock, no BCM key
    (nv / 'keys/lvds_speed_restriction').write_text('disable\n')
    check('start (partial): AA TOUCH there (three lines in sm.conf), Common.js stock, LVDS key disable, BCM key not created',
          (F / 'jci/sm/sm.conf').read_text().count('/data_persist/oem-aa-mod/') == 3 and md5(cj) == STOCK_COMMON
          and [q.name for q in (nv / 'keys').iterdir()] == ['lvds_speed_restriction'])
# what REMOVE leaves (AA TOUCH stays): the stock sm.conf with the AA TOUCH lines, as on the owner's car
SM_CAR = md5(EXPORT / 'jci/sm/sm.conf')
VP = F / 'jci/vui/plugins'   # the satellite radio's two voice plugins (CMU TUNE item xmvoice renames them)
XM0 = {n: md5(VP / f'{n}.so') for n in ('vui_plugin_satradio', 'vui_plugin_xmaudio')}
# CMU TUNE items noradio, cpidle and usbquiet edit bytes of these three stock libraries (recipe kind bin)
BINS = {'noradio.bin': F / 'jci/mmui/uia/libjciuiasystem.so', 'cpidle.bin': F / 'jci/carplay/blmjcicarplay.so',
        'usbquiet.bin': F / 'jci/usbmgr/svcjciusbmgr.so'}
BIN0 = {r: md5(p) for r, p in BINS.items()}
# CMU TUNE item radio edits the Wi-Fi start scripts and makes the diagnostic wl12xx.ko from the stock module
RADIO_SCRIPTS = [F / 'jci/scripts/start_wifi.sh', F / 'jci/scripts/check-config.sh']
RADIO0 = [md5(p) for p in RADIO_SCRIPTS]
WG = F / 'data_persist/mx5-aa-dr/guard'


def car_files():
    """What an INSTALL leaves on the car for good, as md5 per file: the OEM files the parts edit, each
    part's version record, the installed guard, AA TOUCH's files and the speed-restriction keys."""
    files = [F / n for n in (*SM_FILES, 'usr/bin/autostart')] + [
        cj, *BINS.values(), *RADIO_SCRIPTS, *sorted(VP.glob('*')), F / 'data_persist/cmu-tune/installed-version',
        F / 'data_persist/mx5-aa-dr/installed.txt', WG / 'mx5dr-guard', *sorted(oa.glob('*')), *sorted((nv / 'keys').iterdir())]
    return {str(q.relative_to(F)): md5(q) for q in files if q.is_file()}


# touch.sh reads the wireless state from the installed guard (car/touch.sh waa_read). That file stays
# as the release installed it; GUARD_RUN, put in front of that call on the stick (put_usb), runs it
# as on the car: as root, the car root as /. Its two boot records come from the testing build that
# emulates the start here and name the trial under the fixture root, which the production build
# calls invalid (run of 2026-12-10 on v1.6.14's guard: verify=state_invalid; with the path as on
# the car every status line equals the testing build's), so it reads copies with the car's path.
GUARD_RUN = WORK / 'guard-run'
GUARD_RUN.write_text(f'''#!/bin/sh
PATH=/usr/bin:/bin; g=$1; shift
v={WORK}/guard-records; rm -rf "$v"; mkdir "$v"; b=
for n in persist-state waa-last; do
    [ -f "{WG}/$n" ] || continue
    sed 's|={F}/tmp/mx5dr-trial-|=/tmp/mx5dr-trial-|' "{WG}/$n" > "$v/$n"
    b="$b -b $v/$n:/data_persist/mx5-aa-dr/guard/$n"
done
PROOT_NO_SECCOMP=1 exec {PROOT} -0 -q {QEMU} -b /dev/null -w / -r {F} $b "${{g#{F}}}" "$@"
''')
GUARD_RUN.chmod(0o755)
GUARD_CALL = 'W_STATUS=$(MX5DR_GUARD_ROOT=$ROOT "$g" status 2>/dev/null)'


def guard_as_shipped(zip_path):
    """The installed guard is that release's own file, byte for byte, and executable."""
    with zipfile.ZipFile(zip_path) as z:
        return (WG / 'mx5dr-guard').read_bytes() == z.read('mx5dr-guard') and os.access(WG / 'mx5dr-guard', os.X_OK)


def wireless_start():
    """The trial the guard selected for the start that boot() just made: wireless or not."""
    attempt = dict(l.split('=', 1) for l in (WG / 'persist-state').read_text().splitlines()[1:])['attempt_trial']
    return '/data_persist/mx5-aa-dr/waa/libwaa-jciaapa.so' in Path(attempt).read_text()


boot(enable=False)

# ---------------------------------------------------------------- the previous official release, onto the clean car
if PREV_ZIP:
    put_usb(PREV_ZIP)
    r, d, rb = run_touch('@INSTALL', label=f'v{OLD}-install')
    print(f'     reboots: {rb.strip()!r}; CMU TUNE {ct_version()!r}; AA DR {installed().splitlines()[-1:]}', flush=True)
    boot(enable=False)
    check(f'v{OLD} put CMU TUNE {OLD} on the car', ct_version() == OLD, ct_version())
    check(f'v{OLD} put AA DR {DR_OLD} on the car', dr_car() == DR_OLD, installed())
    rc, res = rebaseline_check()
    check(f'after v{OLD} and a restart: AA DR follows the files (check = match)', (rc, res) == (0, 'result=match'), f'{rc} {res}')
SM_OLD = md5(F / 'jci/sm/sm.conf')
DT_BEFORE = 'MZD_TOUCH_WHILE_DRIVING' in cj.read_text()   # the previous release already ran TouchTune
if PREV_ZIP:
    check(f'v{OLD}: DRIVE TOUCH on (TouchTune ran)', DT_BEFORE)
# a car the previous release left wireless: the update's screens read that from the installed guard
WAS_WIRELESS = (WG / 'waa-on').exists()

# ---------------------------------------------------------------- the new release
def update_row(name, old, new):
    """The first-screen UPDATE row as car/touch.sh row() prints it: at most 36 columns, so
    "<old> > <new>" when that fits and only <new> when a test build makes it longer (README.md "시험판")."""
    text = f'{old} > {new}'
    if 14 + len(text) + len('UPDATE') > 36:
        text = new
    return f'{name:<12} {text:<15} UPDATE'


check(f'v{NEW} ZIP: each of its files is either compared with the car after INSTALL (PLACES) or known as used from the stick only (USB_ONLY)',
      not unlisted(), f'in neither list: {unlisted()}')
put_usb(REL_ZIP)
CAR_OLD = car_files()
r, d, rb = run_touch(0, 0, label=f'v{NEW}-first-screen-more-close')
if CASE == 'partial':
    check(f'v{NEW} first screen: AA TOUCH installed OK, DRIVE TOUCH not set ADD (the LVDS key alone is not "set")',
          all('%-12s %-15s %s' % row in d for row in (('AA TOUCH', 'installed', 'OK'), ('DRIVE TOUCH', 'not set', 'ADD'))), d)
elif not PREV_ZIP:
    check(f'v{NEW} first screen on the clean car: CMU TUNE, AA DR and AA TOUCH not installed, DRIVE TOUCH not set, each ADD',
          all('%-12s %-15s ADD' % row in d for row in (('CMU TUNE', 'not installed'), ('AA DR', 'not installed'),
                                                      ('AA TOUCH', 'not installed'), ('DRIVE TOUCH', 'not set'))), d)
else:
    # the whole row, action word included: a part the release carries newer is an UPDATE, the rest is current
    for name, old, new in (('CMU TUNE', OLD, NEW), ('AA DR', DR_OLD, DR_NEW), ('AA TOUCH', AT_OLD, AT_NEW)):
        if name in MUST:
            check(f'v{NEW} first screen: {name} {old} > {new} UPDATE', update_row(name, old, new) in d, d)
        else:
            row = (name, 'installed' if name == 'AA TOUCH' else new, 'OK')
            check(f'v{NEW} first screen: {" ".join(row)}', '%-12s %-15s %s' % row in d, d)
    check(f'v{NEW} first screen: DRIVE TOUCH set OK', '%-12s %-15s %s' % ('DRIVE TOUCH', 'set', 'OK') in d, d)
# AA TOUCH's settings file: kept as it is over an update, the stick's own when INSTALL adds AA TOUCH
AT_KEPT = (oa / 'libpatch.conf').exists()
AT_CONF = md5(oa / 'libpatch.conf' if AT_KEPT else USB / 'third_party/oem-aa-mod/resources/libpatch.conf')
check('MORE, CLOSE changes nothing', md5(F / 'jci/sm/sm.conf') == SM_OLD and not rb.strip())
if WAS_WIRELESS:
    check(f'v{NEW} first screen: WIRELESS AA on, as v{OLD} left it (a real reading)', 'WIRELESS AA  on' in d and "can't tell" not in d, d)
    check(f"that reading ran the guard v{OLD} installed: still that release's file byte for byte, and executable", guard_as_shipped(PREV_ZIP))

if OFFERED:
    r, d, rb = run_touch('@INSTALL', label=f'v{NEW}-install')
    STEP = 'INSTALL'
    check(f'v{NEW} first screen has the INSTALL button', 'NO_LABEL' not in d, d)
    check('INSTALL: exactly one SafeReboot request', rb.count('SafeReboot') == 1, rb)
else:
    # Nothing on the stick is newer than what the car has (a release that changed only its
    # packaging): no INSTALL on the first screen. ?@INSTALL would press it if it were there.
    r, d, rb = run_touch('?@INSTALL', '@MORE', '@CLOSE', label=f'v{NEW}-nothing-to-install')
    STEP = 'no INSTALL'
    now = car_files()
    check(f'nothing newer on the stick: no INSTALL offered; the car keeps CMU TUNE {OLD}, AA DR {DR_OLD} and every file, no restart',
          'NO_ANSWER' not in d and 'NO_LABEL' not in d and now == CAR_OLD and ct_version() == OLD and dr_car() == DR_OLD and not rb.strip(),
          f'{sorted(n for n in set(now) | set(CAR_OLD) if now.get(n) != CAR_OLD.get(n))} {rb!r}')
check(f'{STEP}: no failure screen', 'Stopped at' not in d and 'Stopped: ' not in d and 'Cannot install' not in d, d)
check(f'{STEP}: CMU TUNE {NEW}', ct_version() == NEW, ct_version())
pins = {r: [l.split()[1:] for l in (USB / 'cmutune/recipes' / r).read_text().splitlines() if l.startswith('md5 ')][0] for r in BINS}
check(f'{STEP}: the MMUI, CarPlay and USB manager libraries carry their byte edits (each recipe\'s pinned result; each was the pinned stock file)',
      all(BIN0[r] == pins[r][0] and md5(p) == pins[r][1] for r, p in BINS.items()), {r: md5(p) for r, p in BINS.items()})
check(f'{STEP}: the two XM voice plugins are renamed (same bytes, no .so name left for the voice service)',
      all(not (VP / f'{n}.so').exists() and md5(VP / f'{n}.cmutune-off') == h for n, h in XM0.items()), sorted(x.name for x in VP.glob('*radio*')))
RD = F / 'data_persist/cmu-tune/radio'
check(f'{STEP}: the Wi-Fi start asks the radio selector; the diagnostic module made from the stock one (pinned md5), the record armed',
      all(md5(p) != m for p, m in zip(RADIO_SCRIPTS, RADIO0)) and (RD / 'pick').exists() and
      md5(RD / 'wl12xx-diag.ko') == [l.split()[2] for l in (USB / 'cmutune/recipes/wl12xx-diag.grow').read_text().splitlines() if l.startswith('md5 ')][0] and
      (RD / 'state').read_text().splitlines()[2:4] == ['out=0', 'retired=-'], sorted(x.name for x in RD.glob('*')))
check(f'{STEP}: AA DR {DR_NEW}', dr_car() == DR_NEW, installed())
release_files(STEP)
rc, res = rebaseline_check()
check(f'{STEP}: AA DR follows the new files (check = match)', (rc, res) == (0, 'result=match'), f'{rc} {res}')
check(f'{STEP}: the three AA TOUCH lines in sm.conf', (F / 'jci/sm/sm.conf').read_text().count('/data_persist/oem-aa-mod/') == 3)
with zipfile.ZipFile(REL_ZIP) as z:
    new_so = {Path(m).name: hashlib.md5(z.read(m)).hexdigest() for m in z.namelist()
              if m.startswith('third_party/oem-aa-mod/') and m.endswith('.so')}
def at_new():
    return len(new_so) == 3 and all(md5(oa / n) == h for n, h in new_so.items())
check(f'{STEP}: AA TOUCH libraries are {AT_NEW}', at_new())
check(f'{STEP}: AA TOUCH libpatch.conf ' + ('untouched' if AT_KEPT else "is the stick's"), md5(oa / 'libpatch.conf') == AT_CONF)
check(f'{STEP}: TouchTune ' + ('not run (already on)' if DT_BEFORE else 'ran (its own log on the stick)'),
      (USB / 'third_party/touchtune/touchtune.log').exists() != DT_BEFORE)
check(f'{STEP}: DRIVE TOUCH on (Common.js patched, BCM and LVDS keys disable)',
      'MZD_TOUCH_WHILE_DRIVING' in cj.read_text() and (nv / 'keys/bus_bcm_speed_restriction').read_text().strip() == 'disable'
      and (nv / 'keys/lvds_speed_restriction').read_text().strip() == 'disable', cj.read_text().count('MZD_TOUCH'))
check('TouchTune kept its backup on the persistent partition', any((F / 'data/touchtune/backups').glob('**/Common.js')))
check(f'{STEP}: root read-only again', ' / ext3 ro' in (proc / 'self/mounts').read_text(), (proc / 'self/mounts').read_text())
if CASE == 'partial':   # the short case ends here: what follows an INSTALL is the two full cases' part
    finish()
if OFFERED:
    boot(enable=False)
    rc, res = rebaseline_check()
    check('after the restart: AA DR still matches', (rc, res) == (0, 'result=match'), f'{rc} {res}')
    check(f"after the restart: the car has exactly the release's CMU TUNE {NEW}, AA DR {DR_NEW} and AA TOUCH {AT_NEW}",
          ct_version() == NEW and dr_car() == DR_NEW and at_new(), f'{ct_version()!r} {dr_car()!r}')
    release_files('after the restart')

# The wireless AA parts (an AA DR bundle with waa_arm.sh): INSTALL prepares them and turns them on,
# and the start after it is wireless (owner 2026-11-22). Then the owner's real presses: TURN OFF
# once (kept over an update: REINSTALL), TURN ON once (RESTART offered).
WIRELESS = (USB / 'waa_arm.sh').exists()

if WIRELESS:
    prep = (WG / 'waa-prepare').read_text() if (WG / 'waa-prepare').exists() else 'missing'
    check('INSTALL (wireless stick): the wireless parts are prepared on the car', 'prepared=yes\nreason=ok' in prep, prep)
    check('INSTALL (wireless stick): INSTALL turned wireless on (no owner choice was recorded)',
          (WG / 'waa-on').exists() and not (WG / 'waa-owner-off').exists())
    check('the start right after INSTALL is wireless, with no further press', wireless_start())
    SM_W, AUTO_W = md5(F / 'jci/sm/sm.conf'), md5(F / 'usr/bin/autostart')
    r, d, rb = run_touch('@WIRELESS AA', '@BACK', '@MORE', '@CLOSE', label=f'v{NEW}-wireless-status')
    # the screen after the first screen (CMU TUNE 1.2.10 shows a progress line before the first screen)
    dl = [x.lstrip('-') for x in d.split('\n--')]
    fi = next((k for k, x in enumerate(dl) if x.startswith('3-button-dialog|CMU TUNE')), len(dl))
    st = dl[fi + 1] if fi + 1 < len(dl) else ''
    print(f'     wireless status screen: {st[:200]!r}', flush=True)
    check('wireless stick: the first screen offers WIRELESS AA (pressed by its label)', 'NO_LABEL' not in d and 'NO_ANSWER' not in d, d)
    check('wireless stick: the first screen has the row WIRELESS AA on (five rows, no info line)',
          'WIRELESS AA  on' in d and 'INSTALL: marked items' not in d and 'Everything is up to date' not in d, d)
    sf = ' '.join(st.replace('\\n', '\n').split())   # one spaced line, whichever echo wrote the log
    check("wireless stick: the status screen is a real reading of a wireless start (not the unsure one)",
          "Can't tell if wireless Android Auto is on" not in sf
          and ('Wireless Android Auto is on' in sf or "Can't tell if wireless Android Auto started" in sf), st)
    check("the status screen read the guard this release installed: still its file byte for byte, and executable", guard_as_shipped(REL_ZIP))
    check('wireless status run changed nothing: on, sm.conf and autostart as before',
          (WG / 'waa-on').exists() and md5(F / 'jci/sm/sm.conf') == SM_W and md5(F / 'usr/bin/autostart') == AUTO_W
          and not rb.strip())
    rc, res = rebaseline_check()
    check('wireless status run: AA DR still matches', (rc, res) == (0, 'result=match'), f'{rc} {res}')
    # TURN OFF once (no question), in a start that runs wireless: off at once, RESTART offered
    r, d, rb = run_touch('@WIRELESS AA', '@TURN OFF', '@LATER', '@BACK', '@MORE', '@CLOSE',
                         label=f'v{NEW}-wireless-turn-off')
    flat = d.replace('\\n', ' ')
    check('TURN OFF: one press, off, the owner choice recorded, "Restart now for wired Android Auto?" (LATER)',
          not (WG / 'waa-on').exists() and (WG / 'waa-owner-off').exists() and 'Turn wireless Android Auto off?' not in flat
          and 'Restart now' in flat and not rb.strip(), d)
    boot(enable=False)
    check('the start after TURN OFF is not wireless', not wireless_start())
else:
    print('     (no wireless parts on this stick: the wireless checks do not apply)', flush=True)

collector_ack()
r, d, rb = run_touch('@SAVE LOGS', '?@SAVE LOGS', '@LATER', label=f'v{NEW}-again-save-logs')
if WIRELESS:
    check('second run: WIRELESS AA off (the owner turned it off), nothing to install', 'WIRELESS AA  off ' in d
          and 'WIRELESS AA  off >' not in d, d)
else:
    check('second run: Everything is up to date', 'Everything is up to date' in d, d)
logs = sorted(USB.glob('logs-*'))
check('SAVE LOGS: one logs folder with cmu-tune/ and aa-dr/', len(logs) == 1 and (logs[0] / 'cmu-tune').is_dir()
      and any((logs[0] / 'aa-dr').glob('mx5dr-logs-*.sha256')), [str(p) for p in logs])
check('SAVE LOGS: LATER did not restart', not rb.strip(), rb)
gi = (logs[0] / 'cmu-tune/gps-receiver.txt') if logs else None
check('SAVE LOGS: GPS receiver info with the location service\'s answer',
      gi is not None and gi.exists() and 'GetGPSFirmwareVersion' in gi.read_text() and 'int32 100' in gi.read_text())
if logs:
    arch = [p for p in (logs[0] / 'aa-dr').glob('mx5dr-logs-*') if not p.name.endswith('.sha256')]
    ok = len(arch) == 1 and hashlib.sha256(arch[0].read_bytes()).hexdigest() == \
        (arch[0].parent / (arch[0].name + '.sha256')).read_text().split()[0]
    check('SAVE LOGS: AA DR archive matches its .sha256', ok)
boot(enable=False)

# REINSTALL (an update of what is installed): on a wireless stick it keeps the owner's TURN OFF.
r, d, rb = run_touch('@MORE', '@TOOLS', '@REINSTALL', 1, label=f'v{NEW}-reinstall')
check("REINSTALL: not held for an unreadable guard", "Can't tell" not in d, d)
check('REINSTALL: no failure screen', 'Stopped at' not in d and 'Stopped: ' not in d and 'Cannot install' not in d, d)
check('REINSTALL: one SafeReboot request', rb.count('SafeReboot') == 1, rb)
boot(enable=False)
rc, res = rebaseline_check()
check('REINSTALL: AA DR matches after the restart', (rc, res) == (0, 'result=match'), f'{rc} {res}')
if WIRELESS:
    check('REINSTALL kept the owner\'s TURN OFF: still off, the start after it not wireless',
          not (WG / 'waa-on').exists() and (WG / 'waa-owner-off').exists() and not wireless_start())
    # TURN ON once (no question): on, RESTART offered in every state; RESTART restarts
    r, d, rb = run_touch('@WIRELESS AA', '@TURN ON', '@RESTART', label=f'v{NEW}-wireless-turn-on')
    flat = d.replace('\\n', ' ')
    check('TURN ON: one press, on, the owner record gone, "Restart now to use it?", RESTART restarts',
          (WG / 'waa-on').exists() and not (WG / 'waa-owner-off').exists() and 'Turn wireless Android Auto on?' not in flat
          and 'Restart now to use it?' in flat and rb.count('SafeReboot') == 1, d + rb)
    boot(enable=False)
    check('the start after TURN ON is wireless', wireless_start())

logs_before = set(USB.glob('logs-*'))
r, d, rb = run_touch('@MORE', '@TOOLS', '@REMOVE', 1, '?@RESTART', label=f'v{NEW}-remove')
check('REMOVE: no failure screen', 'did not finish' not in d and 'could not' not in d, d)
check("REMOVE: CMU TUNE off (sm.conf is the stock file with the AA TOUCH lines only, byte for byte the owner's car's)",
      md5(F / 'jci/sm/sm.conf') == SM_CAR, f'{md5(F / "jci/sm/sm.conf")} vs {SM_CAR}')
check('REMOVE: the MMUI, CarPlay and USB manager libraries are the stock files again', all(md5(p) == BIN0[r] for r, p in BINS.items()))
check('REMOVE: the two Wi-Fi start scripts are the stock files again, the radio record gone',
      [md5(p) for p in RADIO_SCRIPTS] == RADIO0 and not (F / 'data_persist/cmu-tune/radio/state').exists())
check('REMOVE: the two XM voice plugins are back under their names',
      all(md5(VP / f'{n}.so') == h and not (VP / f'{n}.cmutune-off').exists() for n, h in XM0.items()))
check('REMOVE: AA DR uninstalled', not (F / 'data_persist/mx5-aa-dr/installed.txt').exists())
check('REMOVE: autostart back to stock', md5(F / 'usr/bin/autostart') == STOCK_AUTOSTART)
check('REMOVE: AA TOUCH and DRIVE TOUCH stay', (F / 'jci/sm/sm.conf').read_text().count('/data_persist/oem-aa-mod/') == 3
      and 'MZD_TOUCH_WHILE_DRIVING' in cj.read_text())
check('REMOVE: one SafeReboot request', rb.count('SafeReboot') == 1, rb)
# REMOVE's first half left a mark; logs and files on the car wait for the restart
CT_DIR = F / 'data_persist/cmu-tune'; DR_DIR = F / 'data_persist/mx5-aa-dr'; MARK = USB / 'cmutune-remove-pending.txt'
check('REMOVE: the mark for the second half is on the stick, the files still on the car',
      MARK.exists() and (CT_DIR / 'logs').is_dir() and (DR_DIR / 'logs').is_dir())
boot(enable=False)

# REMOVE's second half: the stick is still in after the restart, the screen starts by itself
collector_ack()
r, d, rb = run_touch(0, label=f'v{NEW}-remove-after-restart')
saved = [p for p in sorted(USB.glob('logs-*')) if p not in logs_before]
check('after REMOVE and the restart: the logs of both went to the USB before the deletion',
      len(saved) == 1 and (saved[0] / 'cmu-tune').is_dir() and any((saved[0] / 'aa-dr').glob('mx5dr-logs-*.sha256')),
      [str(p) for p in saved])
if saved:
    arch = [p for p in (saved[0] / 'aa-dr').glob('mx5dr-logs-*') if not p.name.endswith('.sha256')]
    check('after REMOVE: the AA DR archive (exported while uninstalled) matches its .sha256',
          len(arch) == 1 and hashlib.sha256(arch[0].read_bytes()).hexdigest()
          == (arch[0].parent / (arch[0].name + '.sha256')).read_text().split()[0])
check('after REMOVE and the restart: said finished, nothing left of either',
      'Removal finished' in d and 'CMU TUNE: nothing left on the car' in d and 'AA DR: nothing left on the car' in d, d)
check('after REMOVE: /data_persist/cmu-tune is gone', not CT_DIR.exists())
check('after REMOVE: /data_persist/mx5-aa-dr and its install lock are gone',
      not DR_DIR.exists() and not (F / 'data_persist/.mx5dr-install-lock').exists())
left = [str(q)[len(str(F)):] for pat in ('usr/bin/autostart.mx5dr-*', 'jci/sm/*.mx5dr-*', 'tmp/mx5dr-*', 'tmp/mx5-lds-*')
        for q in F.glob(pat)]
check('after REMOVE: AA DR left no file next to the OEM files or in /tmp', not left, left)
pr = USB / 'purge-result.txt'
check('after REMOVE: the AA DR deletion report on the stick says finished',
      pr.exists() and 'result=finished' in pr.read_text(), pr.read_text()[-300:] if pr.exists() else 'missing')
names = sorted(q.name for q in (F / 'data_persist').iterdir())
check('after REMOVE: /data_persist holds only AA TOUCH (oem-aa-mod)', names == ['oem-aa-mod'], names)
check('after REMOVE: no restart, the mark is gone', not rb.strip() and not MARK.exists(), rb)
check('after REMOVE: the OEM files are as REMOVE left them, AA TOUCH and DRIVE TOUCH stay',
      md5(F / 'jci/sm/sm.conf') == SM_CAR and md5(F / 'usr/bin/autostart') == STOCK_AUTOSTART
      and (F / 'jci/sm/sm.conf').read_text().count('/data_persist/oem-aa-mod/') == 3 and 'MZD_TOUCH_WHILE_DRIVING' in cj.read_text())
r, d, rb = run_touch(0, 0, label=f'v{NEW}-first-screen-clean-car')
check('clean car: both shown as not installed, and the screen leaves no file on the car',
      'CMU TUNE     not installed' in d and 'AA DR        not installed' in d and not CT_DIR.exists() and not DR_DIR.exists(), d)

r, d, rb = run_touch('@INSTALL', label=f'v{NEW}-install-after-remove')
check('INSTALL after REMOVE: no failure screen', 'Stopped at' not in d and 'Stopped: ' not in d and 'Cannot install' not in d, d)
check(f'INSTALL after REMOVE: CMU TUNE {NEW} and AA DR {DR_NEW}', ct_version() == NEW and dr_car() == DR_NEW, installed())
if WIRELESS:
    check('INSTALL after REMOVE: the first screen showed WIRELESS AA off > on ADD', 'WIRELESS AA  off > on' in d, d)
boot(enable=False)
if WIRELESS:
    check('INSTALL after REMOVE: wireless on again, the start after it wireless',
          (WG / 'waa-on').exists() and not (WG / 'waa-owner-off').exists() and wireless_start())
rc, res = rebaseline_check()
check('INSTALL after REMOVE: AA DR matches after the restart', (rc, res) == (0, 'result=match'), f'{rc} {res}')

finish()
