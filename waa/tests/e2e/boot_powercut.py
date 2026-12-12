#!/usr/bin/env python3
"""Cut ACC on an installed wireless replica. Every recovery uses the untouched installed boot block."""
import argparse
import ctypes
import os
from pathlib import Path
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time
from contextlib import contextmanager

sys.path.insert(0, str(Path(__file__).resolve().parent))
from installer import ROOT, PROC_VIEW, emu, install

PAUSE = ': > /tmp/acc-cut; exec /bin/sleep 600'
START = 'tools/start_waa.sh'
# Pause the actual operation in a private copy. The shell redirections and
# the flock/fsync calls on either side of the pause still run on stock ash.
LAUNCH = {
    'before-launch-lock': ('{ exec 8>&3; }', False),
    'after-launch-lock': ('flock -n 8 || refuse stop_in_progress\n', True),
    'before-startup-record': ('{ exec 4>&3; }', False),
    'startup-before-fsync': ('fsync "$startup" "$guard" || refuse startup_record', False),
    'startup-after-fsync': ('export WAA_STARTUP_FD=4', False),
}
POINTS = ['guard-select', *LAUNCH, 'daemon-start', 'ap-up', 'first-session',
          'save-export', 'save-prune', 'turn-on-dialog']

AWAIT_DAEMON = '''
boot=$(cat /proc/sys/kernel/random/boot_id)
state=/data_persist/waa
for i in $(seq 1 30); do
    if grep -Fq " startup boot=$boot " "$state/daemon.log" 2>/dev/null &&
       grep -q "^$boot " "$state/state" 2>/dev/null &&
       ! (exec 7<"$state/lock"; flock -n 7); then break; fi
    [ "$i" != 30 ] || { cat "$state/launch.log" 2>/dev/null; exit 1; }
    sleep 1
done
'''


def kill_descendants():
    """This standalone Linux driver is a subreaper. AP workers make their own
    process groups. Kill and reap them too, before examining the cut disk."""
    children = Path(f'/proc/self/task/{os.getpid()}/children')
    deadline = time.monotonic() + 10
    while True:
        for pid in map(int, children.read_text().split()):
            try:
                # Kill every traced guest. Let the host PRoot tracer reap it
                # and unbind the shared firmware root like the verifier does.
                proc = Path('/proc') / str(pid)
                if (proc / 'exe').readlink().name.startswith('proot'):
                    for child in (proc / f'task/{pid}/children').read_text().split():
                        os.kill(int(child), signal.SIGKILL)
                else:
                    os.kill(pid, signal.SIGKILL)
            except (FileNotFoundError, ProcessLookupError):
                pass
        try:
            if os.waitpid(-1, os.WNOHANG)[0]:
                continue
        except ChildProcessError:
            return
        if time.monotonic() >= deadline:
            raise RuntimeError('boot processes survived SIGKILL')
        time.sleep(.01)


@contextmanager
def probe(path, anchor, after=False, action=PAUSE):
    source = path.read_text()
    if source.count(anchor) != 1:
        raise AssertionError(f'{path.name}: expected one checkpoint at {anchor!r}')
    # At startup-before-fsync the printf and && precede this command.
    stop = '{ ' + action + '; }\n'
    path.write_text(source.replace(anchor, anchor + stop if after else stop + anchor))
    try:
        yield
    finally:
        path.write_text(source)


def boot(r):
    # The owned autostart block is the car's caller, including its detached
    # launcher. SM and bds are the kernel views used by the installer gate.
    start = (r.root / 'usr/bin/autostart').read_text()
    block = start.split(emu.BEGIN + 'SMCFG_NORMALMODE\n', 1)[1].split(emu.END, 1)[0]
    return 'rm -rf /proc/266\nmkdir -p /var/run\nSMCFG_NORMALMODE=/jci/sm/sm.conf\n' + block + PROC_VIEW


def cut_guest(r, script, point):
    mark = r.root / 'tmp/acc-cut'
    assert not mark.exists(), point
    try:
        rc, screen = r.sh(script, point, timeout=100, watch=mark)
        if rc is not None or not mark.exists():
            raise AssertionError(f'{point}: never reached the cut (rc={rc})\n{screen[-1500:]}')
    finally:
        kill_descendants()


def selected(r):
    boot_id = (r.root / 'proc/sys/kernel/random/boot_id').read_text().strip()
    receipt = (r.base / 'guard/waa-last').read_text().splitlines()
    trial = receipt[-1].removeprefix('trial=')
    return (receipt == ['mx5dr-waa-v1', 'boot_id=' + boot_id, 'requested=yes',
                        'committed=yes', 'reason=ok', 'trial=' + trial]
            and r.trial_complete(trial)
            and '/data_persist/mx5-aa-dr/waa/libwaa-jciaapa.so' in (r.root / trial[1:]).read_text())


def recover(r, label):
    r.reboot(label)
    cut_guest(r, boot(r) + AWAIT_DAEMON + PAUSE, 'recovery ' + label)
    if not selected(r):
        raise AssertionError('next boot did not select its wireless trial: ' + label)
    r.emit('PASS next boot selected wireless and ran its daemon: ' + label)


def turn_on_menu(r):
    # Start this boot with the owner's choice OFF. Drive the shipping touch
    # menu and waa_arm.sh. Only the unrelated CMU TUNE status and physical
    # touchscreen are stand-ins (the menu's three buttons return 0/1/2).
    rc, out = r.guest(['/bin/sh', '/tmp/mnt/sda1/waa_arm.sh', '--cancel'], label='Owner turns wireless off')
    assert rc == 0 and 'waa_arm_result=canceled' in out, out
    r.reboot('owner opens WIRELESS AA')
    ui = r.root / 'tmp/mnt/sda1/cmutune'
    ui.mkdir()
    for name in ('touch.sh', 'lib.sh'):
        shutil.copy2(ROOT / 'car' / name, ui / name)
    (ui / 'version.txt').write_text('fixture\n')
    (ui / 'menu').write_text("printf '%s\\n' 'firmware  : ok' 'phase1    : off' 'profiler  : off'\n")
    emu.h.put(r.root, 'test-bin/dialog', '''#!/bin/sh
case "$*" in
    --info*) exit 0;;
    *--cancel-label="WIRELESS AA"*) exit 1;;
    *--button3-label="TURN ON"*) exit 2;;
    *"Restart now to use it?"*"--ok-label=LATER --cancel-label=RESTART"*) ''' + PAUSE + ''';;
esac
exit 9
''', 0o755)
    return boot(r) + '\nCMUTUNE_DIALOG=/test-bin/dialog sh /tmp/mnt/sda1/cmutune/touch.sh'


def radio_cut(r, point, args, artifacts):
    # The joined rig drives the stock receiver, the real AP script and ARM
    # daemon with its radio commands and test phone. Give it the installed
    # replica's state directory and boot ID. Run the installed boot through
    # the final daemon exec, which the radio rig supplies with its service bus.
    import joined
    build, shim, product = artifacts
    kernel_boot = Path('/proc/sys/kernel/random/boot_id').read_text()
    (r.root / 'proc/sys/kernel/random/boot_id').write_text(kernel_boot)
    with probe(r.base / START, 'exec "$BASE/waa/waa-daemon"\n', action='exit 0'):
        rc, out = r.sh(boot(r) + 'wait', 'installed launcher handoff for ' + point)
    assert rc == 0 and selected(r), out
    assert (r.base / 'guard/waa-startup').read_text() == f'boot={kernel_boot.strip()} launching\n'
    # The rig's radio holds the AP's control socket, and a socket path has at most 107 bytes: under
    # the release stage's work directory (out/aadr-gates/<commit>-<n>/gates/...) it is longer and
    # the radio's hostapd exits at bind. The rig gets a short temporary directory, as joined.py's.
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as lease, \
            tempfile.TemporaryDirectory(prefix='waa-acc-') as short:
        lease.bind(('127.0.0.1', 0))
        port = lease.getsockname()[1]
        args.ap_ip = f'127.{port >> 8}.{port & 255}.1'
        rig = joined.Trial(args, Path(short), build, shim, r.out, joined.blm['Rig'],
                           joined.blm['preload'], joined.product_env, joined.blm['Fail'], point)
        rig.fault = rig.hf_plan = None
        with rig.stack:
            try:
                rig.setup(args, product, cold=False)
                rig.private = r.base.parent / 'waa'
                rig.env['WAA_STATE'] = str(rig.private)
                rig.env['WAA_STREAM_MODE'] = str(r.base / 'waa/stream-mode')
                rig.daemon_cmd[-1] = r.base / 'waa/waa-daemon'
                rig.stock(args)
                rig.start_daemon()
                joined.wait_for((rig.radio / 'ap/ready').is_file, 'real AP ready', 40, rig)
                if point == 'first-session':
                    rig.wait_state(lambda s: s.get('last_cmd') == 'listen-ok', 'receiver listener')
                    joined.Actor(rig).session()
                    rig.wait_state(lambda s: s.get('state') == 'active' and s.get('activated') == '1',
                                   'first activated session')
                assert (rig.private / 'state').read_text().split()[0] == kernel_boot.strip()
                r.emit('ACC cut at ' + point)
            finally:
                kill_descendants()


def run_point(base, point, args, radio, lose_write=False):
    label = point + ('-write-lost' if lose_write else '')
    r = base.clone(label)
    try:
        r.reboot(point)
        start = boot(r)
        guard = r.base / 'guard'
        startup = guard / 'waa-startup'
        unsynced = None
        if point == 'guard-select':
            unsynced = guard / 'persist-state'
            previous = unsynced.read_bytes()
            cut_guest(r, 'export LD_PRELOAD=/test-bin/cut-select.so\n' + start + 'wait', point)
            assert previous != unsynced.read_bytes()
        elif point in LAUNCH:
            anchor, after = LAUNCH[point]
            if point == 'startup-before-fsync':
                unsynced = startup
                previous = startup.read_bytes() if startup.exists() else None
            with probe(r.base / START, anchor, after):
                cut_guest(r, start + 'wait', point)
            if point in ('startup-before-fsync', 'startup-after-fsync'):
                boot_id = (r.root / 'proc/sys/kernel/random/boot_id').read_text().strip()
                assert startup.read_text() == f'boot={boot_id} launching\n'
        elif point in ('ap-up', 'first-session'):
            radio_cut(r, point, args, radio)
        elif point == 'turn-on-dialog':
            cut_guest(r, turn_on_menu(r), point)
            assert (guard / 'waa-on').is_file() and not (guard / 'waa-owner-off').exists()
        elif point.startswith('save-'):
            usb = r.root / 'tmp/mnt/sda1'
            # The collector is outside this rig. Its real finish helper reads
            # its per-boot freeze acknowledgement (as in installer.py).
            save = '''
logs=/data_persist/mx5-aa-dr/logs
echo one > "$logs/trace.0.jsonl"
echo two > "$logs/trace.1.jsonl"
echo "$boot" > "$logs/capture.done"
printf '3\\n' | sh /tmp/mnt/sda1/trial
'''
            if point == 'save-export':
                script, anchor, after = 'export_logs.sh', 'mv "$name.partial" "$name"', False
            else:
                script, anchor, after = 'prune_logs.sh', '    deleted=$((deleted + 1))\n', True
            with probe(usb / script, anchor, after):
                cut_guest(r, start + AWAIT_DAEMON + save, point)
            assert (r.base.parent / 'waa/daemon.stop').exists()
            if point == 'save-export':
                partial, = usb.glob('mx5dr-logs-*.tar*.partial')
                assert partial.stat().st_size > 0
                # The checksum was written after sync and before publishing the USB archive.
                partial.with_suffix('.sha256').unlink()
            else:
                first = r.base / 'logs/trace.0.jsonl'
                assert not first.exists() and (r.base / 'logs/trace.1.jsonl').exists()
                # prune has not reached its final sync. Model loss of the first unlink.
                first.write_bytes(b'one\n')
        else:
            cut_guest(r, start + AWAIT_DAEMON + PAUSE, point)
        if lose_write:
            # At the guard's rename the directory has not been fsynced yet.
            # At the launcher's printf the file has not been fsynced yet.
            # Boot once with the visible write and once with its old contents.
            if previous is None:
                unsynced.unlink()
            else:
                unsynced.write_bytes(previous)
        recover(r, label)
    finally:
        r.log.close()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--bundle', help='wireless candidate (default: package the supplied ARM build)')
    parser.add_argument('points', nargs='*', help='default: ' + ', '.join(POINTS))
    args = parser.parse_args()
    points = args.points or POINTS
    if set(points) - set(POINTS):
        parser.error('unknown cut point')
    # PR_SET_CHILD_SUBREAPER. Reap orphaned guest and radio workers even
    # when the real AP starts a new process group inside the replica.
    if ctypes.CDLL(None, use_errno=True).prctl(36, 1, 0, 0, 0):
        raise OSError(ctypes.get_errno(), 'PR_SET_CHILD_SUBREAPER')
    stock, proot, qemu, work = emu.environment()
    base = emu.Replica(work, 'acc-install', stock, proot, qemu)
    try:
        if args.bundle:
            bundle = emu.unpack(args.bundle, work / 'bundle')
        else:
            bundle = work / 'wireless-bundle'
            subprocess.run(['sh', ROOT / 'aa-dr/packaging/make_bundle.sh', '--wireless', '--shell-only',
                            '--default-mode=BETA', Path(os.environ['MX5DR_ARM_BUILD']) / 'libmx5dr.so',
                            bundle], check=True)
        rc, out = install(base, bundle)
        assert rc == 0 and (base.base / 'guard/waa-on').is_file(), out
        # As in the installer gate, omit the 8-hour collector and supply
        # entropy and /var/run for the actual ARM daemon.
        (base.base / 'tools/start_collector.sh').unlink()
        (base.root / 'dev/urandom').write_bytes(os.urandom(64))
        # Firmware 74.00.324A has /var -> /tmp/var. AP runtime files
        # disappear on a cut just like the launcher's once-per-boot directory.
        (base.root / 'var').symlink_to('tmp/var')
        cross = os.environ['CROSS_COMPILE']
        if 'guard-select' in points:
            subprocess.run([cross + 'gcc', '-shared', '-fPIC', str(Path(__file__).with_name('cut_select.c')),
                            '-ldl', '-o', base.root / 'test-bin/cut-select.so'], check=True)
        radio = None
        if set(points) & {'ap-up', 'first-session'}:
            import joined
            args.stock, args.proot, args.qemu, args.cross = stock, proot, qemu, cross
            args.mx5dr = Path(os.environ['MX5DR_ARM_BUILD']) / 'libmx5dr.so'
            args.libpatch = Path(os.environ.get('WAA_LIBPATCH', ROOT / 'private/research/oem-aa-mod/pkg-0.10.0/libpatch-blmjciaapa.so'))
            radio = (*joined.blm['build'](args, work), joined.build_product(args, work, None))
        for point in points:
            run_point(base, point, args, radio)
            if point in ('guard-select', 'startup-before-fsync'):
                run_point(base, point, args, radio, lose_write=True)
        print(f'PASS wireless after ACC loss at {len(points)} boot points', flush=True)
    finally:
        kill_descendants()
        base.log.close()


if __name__ == '__main__':
    main()
