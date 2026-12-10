#!/usr/bin/env python3
"""End-to-end emulation of a car for a unified release ZIP: the two upgrade cases of a release.

  stock     a clean stock car -> the release
  previous  a clean stock car -> the previous official release -> the release

The clean stock car is a full copy of the stock NA 74.00.324A rootfs with nothing on the persistent
partitions and the factory NVRAM: no trace of AA DR, CMU TUNE, AA TOUCH or TouchTune. It is the
owner's car with those traces removed: the car's own export of 2026-10-25 (sm files with the AA
TOUCH lines, autostart with AA DR's two blocks) without them is the stock root's files byte for
byte, which the start checks. The previous official release is the newest release tag vX.Y.Z
below the release's own number (a test build X.Y.Z.N is never one), and its ZIP is the one GitHub
published (tools/release_build.py previous_release_zip: kept in out/previous-release once
fetched). No list of earlier releases is kept by hand.

Car side runs exactly as shipped: the release ZIP's files, the CMU's own BusyBox 1.19 (ash, awk,
sed, md5sum ... every applet) and openssl under qemu-arm, the real mazda-aa-dr scripts (trial,
install.sh, rebaseline.sh, export_logs.sh, uninstall.sh) in their fixture mode, AA TOUCH added by
the release's own installer.

Stand-ins (things a PC cannot run as on the car), each said in the report:
  - jci-dialog: answers from a script, logs every screen
  - dbus-send (SafeReboot): logs the request
  - mx5dr-guard: the same source built with MX5DR_GUARD_TESTING (the production build refuses a
    non-root user); the boot is emulated as autostart does it: enable after menu 1, then
    select on the next boot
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
Usage: python3 tests/e2e_release_test.py <release ZIP> stock|previous [work dir]
"""
import contextlib, hashlib, os, shutil, subprocess, sys, tempfile, time, zipfile
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
if len(sys.argv) not in (3, 4) or sys.argv[2] not in ('stock', 'previous'):
    sys.exit(__doc__.strip().splitlines()[-1])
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
WORK = Path(sys.argv[3] if len(sys.argv) == 4 else tempfile.mkdtemp(prefix='cmutune-e2e-')).resolve()
# E2E_ROOTFS, E2E_EXPORT, E2E_QEMU: the private inputs when they are elsewhere (release.sh sets them)
ROOTFS = Path(os.path.abspath(os.environ.get('E2E_ROOTFS') or REPO / 'private/firmware/na-74.00.324A/rootfs'))
EXPORT = Path(os.path.abspath(os.environ.get('E2E_EXPORT') or REPO / 'aa-dr/private-data/vehicle-logs/cmu-20261025/logs'))
QEMU = Path(os.path.abspath(os.environ.get('E2E_QEMU') or REPO / 'private/tools/qemu/bin/qemu-arm'))
missing = [str(p) for p in (ROOTFS / 'bin/busybox', EXPORT / 'jci/sm/sm.conf', QEMU) if not p.exists()]
if missing:
    print('SKIP: private inputs missing: ' + ', '.join(missing)); sys.exit(0)
PREV_ZIP = None   # the previous official release, found from the release's own number
if sys.argv[2] == 'previous':
    sys.path.insert(0, str(REPO / 'tools'))
    import release_build
    with zipfile.ZipFile(REL_ZIP) as f:
        number = dict(l.split('=', 1) for l in f.read('cmutune/build-info.txt').decode().splitlines())['release']
    PREV_ZIP = Path(release_build.previous_release_zip(number, REPO / 'out/previous-release'))
    OLD, DR_OLD, AT_OLD = zip_version(PREV_ZIP), dr_version(PREV_ZIP), at_version(PREV_ZIP)
    print(f'previous official release of {number}: {PREV_ZIP.name} (CMU TUNE {OLD}, AA DR {DR_OLD}, oem-aa-mod {AT_OLD})', flush=True)

results = []
def check(name, cond, detail=''):
    results.append((bool(cond), name))
    print(('ok   ' if cond else 'FAIL ') + name + ('' if cond or not detail else f'\n     {detail}'), flush=True)

def sh(cmd, **kw):
    return subprocess.run(cmd, shell=True, text=True, capture_output=True, **kw)

def md5(p):
    return hashlib.md5(Path(p).read_bytes()).hexdigest()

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


@contextlib.contextmanager
def readable_guard():
    """touch.sh reads the wireless state from the installed guard. That is the production ARM build:
    it refuses a non-root user, and this emulation's shell cannot start an ARM program anyway, so a
    run without this reads "unusable". For the runs that read it, the installed file is a wrapper
    around GUARD (the same guard.cpp, the testing build every boot() here uses); the installed bytes
    are put back right after (unless the run installed its own, as REINSTALL does)."""
    g = WG / 'mx5dr-guard'; keep = g.read_bytes(); mode = g.stat().st_mode
    g.unlink(); g.write_text(f'#!/bin/sh\nexec {GUARD} "$@"\n'); g.chmod(0o755)
    try:
        yield
    finally:
        if g.exists() and g.read_text(errors='replace').startswith('#!/bin/sh\nexec '):
            g.unlink(); g.write_bytes(keep); os.chmod(g, mode)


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
    check(f'v{OLD} put AA DR {DR_OLD} on the car', f'version={DR_OLD}' in installed(), installed())
    rc, res = rebaseline_check()
    check(f'after v{OLD} and a restart: AA DR follows the files (check = match)', (rc, res) == (0, 'result=match'), f'{rc} {res}')
SM_OLD = md5(F / 'jci/sm/sm.conf')
DT_BEFORE = 'MZD_TOUCH_WHILE_DRIVING' in cj.read_text()   # the previous release already ran TouchTune
if PREV_ZIP:
    check(f'v{OLD}: DRIVE TOUCH on (TouchTune ran)', DT_BEFORE)
# a car the previous release left wireless: the update's screens read that from the installed guard
WAS_WIRELESS = (WG / 'waa-on').exists()

# ---------------------------------------------------------------- the new release
put_usb(REL_ZIP)
with readable_guard() if WAS_WIRELESS else contextlib.nullcontext():
    r, d, rb = run_touch(0, 0, label=f'v{NEW}-first-screen-more-close')
if not PREV_ZIP:
    check(f'v{NEW} first screen on the clean car: CMU TUNE, AA DR and AA TOUCH not installed, DRIVE TOUCH not set, each ADD',
          all('%-12s %-15s ADD' % row in d for row in (('CMU TUNE', 'not installed'), ('AA DR', 'not installed'),
                                                      ('AA TOUCH', 'not installed'), ('DRIVE TOUCH', 'not set'))), d)
else:
    if NEW != OLD:
        check(f'v{NEW} first screen: CMU TUNE {OLD} > {NEW} UPDATE', f'CMU TUNE     {OLD} > {NEW}' in d and 'UPDATE' in d, d)
    else:
        check(f'v{NEW} first screen: CMU TUNE {NEW} OK', f'CMU TUNE     {NEW}' in d, d)
    if DR_NEW != DR_OLD:
        check(f'v{NEW} first screen: AA DR {DR_OLD} > {DR_NEW} UPDATE', f'AA DR        {DR_OLD} > {DR_NEW}' in d, d)
    else:
        check(f'v{NEW} first screen: AA DR {DR_NEW} OK', f'AA DR        {DR_NEW}' in d, d)
    if AT_OLD != AT_NEW:
        check(f'v{NEW} first screen: AA TOUCH {AT_OLD} > {AT_NEW} UPDATE, DRIVE TOUCH set',
              f'AA TOUCH     {AT_OLD} > {AT_NEW}' in d and 'DRIVE TOUCH  set' in d, d)
    else:
        check(f'v{NEW} first screen: AA TOUCH installed OK, DRIVE TOUCH set', 'AA TOUCH     installed' in d and 'DRIVE TOUCH  set' in d, d)
# AA TOUCH's settings file: kept as it is over an update, the stick's own when INSTALL adds AA TOUCH
AT_CONF = md5(oa / 'libpatch.conf' if PREV_ZIP else USB / 'third_party/oem-aa-mod/resources/libpatch.conf')
check('MORE, CLOSE changes nothing', md5(F / 'jci/sm/sm.conf') == SM_OLD and not rb.strip())
if WAS_WIRELESS:
    check(f'v{NEW} first screen: WIRELESS AA on, as v{OLD} left it (a real reading)', 'WIRELESS AA  on' in d and "can't tell" not in d, d)

with readable_guard() if WAS_WIRELESS else contextlib.nullcontext():
    r, d, rb = run_touch('@INSTALL', label=f'v{NEW}-install')
check('INSTALL: no failure screen', 'Stopped at' not in d and 'Stopped: ' not in d and 'Cannot install' not in d, d)
check(f'INSTALL: CMU TUNE {NEW}', ct_version() == NEW, ct_version())
check('INSTALL: exactly one SafeReboot request', rb.count('SafeReboot') == 1, rb)
pins = {r: [l.split()[1:] for l in (USB / 'cmutune/recipes' / r).read_text().splitlines() if l.startswith('md5 ')][0] for r in BINS}
check('INSTALL: the MMUI, CarPlay and USB manager libraries carry their byte edits (each recipe\'s pinned result; each was the pinned stock file)',
      all(BIN0[r] == pins[r][0] and md5(p) == pins[r][1] for r, p in BINS.items()), {r: md5(p) for r, p in BINS.items()})
check('INSTALL: the two XM voice plugins are renamed (same bytes, no .so name left for the voice service)',
      all(not (VP / f'{n}.so').exists() and md5(VP / f'{n}.cmutune-off') == h for n, h in XM0.items()), sorted(x.name for x in VP.glob('*radio*')))
RD = F / 'data_persist/cmu-tune/radio'
check('INSTALL: the Wi-Fi start asks the radio selector; the diagnostic module made from the stock one (pinned md5), the record armed',
      all(md5(p) != m for p, m in zip(RADIO_SCRIPTS, RADIO0)) and (RD / 'pick').exists() and
      md5(RD / 'wl12xx-diag.ko') == [l.split()[2] for l in (USB / 'cmutune/recipes/wl12xx-diag.grow').read_text().splitlines() if l.startswith('md5 ')][0] and
      (RD / 'state').read_text().splitlines()[2:4] == ['out=0', 'retired=-'], sorted(x.name for x in RD.glob('*')))
rc, res = rebaseline_check()
check('INSTALL: AA DR follows the new files (check = match)', (rc, res) == (0, 'result=match'), f'{rc} {res}')
check('INSTALL: the three AA TOUCH lines in sm.conf', (F / 'jci/sm/sm.conf').read_text().count('/data_persist/oem-aa-mod/') == 3)
with zipfile.ZipFile(REL_ZIP) as z:
    new_so = {Path(m).name: hashlib.md5(z.read(m)).hexdigest() for m in z.namelist()
              if m.startswith('third_party/oem-aa-mod/') and m.endswith('.so')}
check(f'INSTALL: AA TOUCH libraries are {AT_NEW}', len(new_so) == 3 and all(md5(oa / n) == h for n, h in new_so.items()))
check('INSTALL: AA TOUCH libpatch.conf ' + ('untouched' if PREV_ZIP else "is the stick's"), md5(oa / 'libpatch.conf') == AT_CONF)
check('INSTALL: TouchTune ' + ('not run (already on)' if DT_BEFORE else 'ran (its own log on the stick)'),
      (USB / 'third_party/touchtune/touchtune.log').exists() != DT_BEFORE)
check('INSTALL: DRIVE TOUCH on (Common.js patched, BCM and LVDS keys disable)',
      'MZD_TOUCH_WHILE_DRIVING' in cj.read_text() and (nv / 'keys/bus_bcm_speed_restriction').read_text().strip() == 'disable'
      and (nv / 'keys/lvds_speed_restriction').read_text().strip() == 'disable', cj.read_text().count('MZD_TOUCH'))
check('TouchTune kept its backup on the persistent partition', any((F / 'data/touchtune/backups').glob('**/Common.js')))
check('INSTALL: root read-only again', ' / ext3 ro' in (proc / 'self/mounts').read_text(), (proc / 'self/mounts').read_text())
boot(enable=False)
rc, res = rebaseline_check()
check('after the restart: AA DR still matches', (rc, res) == (0, 'result=match'), f'{rc} {res}')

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
    with readable_guard():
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
    check('wireless status run changed nothing: on, sm.conf and autostart as before',
          (WG / 'waa-on').exists() and md5(F / 'jci/sm/sm.conf') == SM_W and md5(F / 'usr/bin/autostart') == AUTO_W
          and not rb.strip())
    rc, res = rebaseline_check()
    check('wireless status run: AA DR still matches', (rc, res) == (0, 'result=match'), f'{rc} {res}')
    # TURN OFF once (no question), in a start that runs wireless: off at once, RESTART offered
    with readable_guard():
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
if WIRELESS:
    with readable_guard():
        r, d, rb = run_touch('@SAVE LOGS', '?@SAVE LOGS', '@LATER', label=f'v{NEW}-again-save-logs')
    check('second run: WIRELESS AA off (the owner turned it off), nothing to install', 'WIRELESS AA  off ' in d
          and 'WIRELESS AA  off >' not in d, d)
else:
    r, d, rb = run_touch('@SAVE LOGS', '?@SAVE LOGS', '@LATER', label=f'v{NEW}-again-save-logs')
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
if WIRELESS:
    with readable_guard():
        r, d, rb = run_touch('@MORE', '@TOOLS', '@REINSTALL', 1, label=f'v{NEW}-reinstall')
else:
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
    with readable_guard():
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
check(f'INSTALL after REMOVE: CMU TUNE {NEW} and AA DR {DR_NEW}', ct_version() == NEW and f'version={DR_NEW}' in installed())
if WIRELESS:
    check('INSTALL after REMOVE: the first screen showed WIRELESS AA off > on ADD', 'WIRELESS AA  off > on' in d, d)
boot(enable=False)
if WIRELESS:
    check('INSTALL after REMOVE: wireless on again, the start after it wireless',
          (WG / 'waa-on').exists() and not (WG / 'waa-owner-off').exists() and wireless_start())
rc, res = rebaseline_check()
check('INSTALL after REMOVE: AA DR matches after the restart', (rc, res) == (0, 'result=match'), f'{rc} {res}')

bad = [n for okk, n in results if not okk]
print(f'\n{len(results) - len(bad)}/{len(results)} passed')
sys.exit(1 if bad else 0)
