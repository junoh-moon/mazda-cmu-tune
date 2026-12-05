#!/usr/bin/env python3
"""Authorized-shell candidate handoff on the stock ash/ARM guard replica: INSTALL turns
wireless on and the start after it is wireless (owner 2026-11-22), SAVE LOGS, resets and the
latch, TURN OFF kept over an update, REMOVE."""
import argparse
import os
from pathlib import Path
import shutil
import sys
import tarfile

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / 'aa-dr/tests/gates'))
import emu


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--bundle', required=True)
    parser.add_argument('--supply-pending-install-hooks', action='store_true',
                        help='Test unit 3a while the unit-2 installer caller changes are pending')
    opts = parser.parse_args()
    stock, proot, qemu, work = emu.environment()
    bundle = emu.unpack(opts.bundle, work / 'bundle')
    r = emu.Replica(work, 'wireless-handoff', stock, proot, qemu)
    try:
        r.build(bundle)
        for lib in (stock / 'usr/lib').glob('libz.so*'):
            shutil.copy2(lib, r.root / 'usr/lib' / lib.name, follow_symlinks=False)
        for name in ('jci/bds/BdsConfiguration.xml', 'jci/bds/bds'):
            target = r.root / name
            target.parent.mkdir(exist_ok=True, parents=True)
            shutil.copy2(stock / name, target)
        rc, out = r.guest(['/bin/sh', '/tmp/mnt/sda1/install.sh'], label='Install shell candidate')
        if not r.check('real guard verified installed wireless candidate', rc == 0 and
                       (r.base / 'guard/waa-prepare').read_text().endswith('prepared=yes\nreason=ok\n')):
            return r.summary()
        # Unit 2 owns install.sh this round. Apply its documented tool-copy and
        # AWK argument on the guest filesystem until that caller lands. When it
        # lands require the actual installed block and copies instead.
        start = r.root / 'usr/bin/autostart'
        if 'start_waa.sh' not in start.read_text():
            if not opts.supply_pending_install_hooks:
                r.check('candidate installer enabled the wireless handoff', False)
                return r.summary()
            r.emit('Integration seam: supplying the pending install.sh tool-list and AWK argument')
            rc, out = r.sh('''cd /tmp/mnt/sda1 || exit 1
for f in start_waa.sh stop_waa.sh waa_arm.sh waa_export.sh; do
    cp "$f" "/data_persist/mx5-aa-dr/tools/$f" || exit 1
done
awk -v action=add -v wireless=1 -f edit_autostart.awk /usr/bin/autostart > /tmp/with-wireless &&
cat /tmp/with-wireless > /usr/bin/autostart''', 'Supply installer-owned caller for replica')
            if not r.check('integration caller installed', rc == 0):
                return r.summary()
        # Owner 2026-11-22: INSTALL turns wireless on (install.sh on the car path runs the
        # guard's enable, then its waa-on); the start right after it, AA DR's probation start,
        # is already wireless with no further press.
        if not r.check('INSTALL turned wireless on', (r.base / 'guard/waa-on').is_file() and
                       'Wireless AA (optional) prepared and turned on' in out):
            return r.summary()
        r.reboot('first start after the install')
        rc, out = r.sh(r'''trial=$(/data_persist/mx5-aa-dr/guard/mx5dr-guard select /jci/sm/sm.conf) || exit 1
rm -rf /proc/266; mkdir -p /proc/266/fd
printf '%s\000' /jci/sm/sm -f "$trial" -e /tmp/smevents.txt > /proc/266/cmdline
ln -s /jci/sm/sm /proc/266/exe; echo '[SM]MainThread' > /proc/266/comm; touch /proc/266/maps
/data_persist/mx5-aa-dr/guard/mx5dr-guard status | grep -e '^probation=' -e '^selected_this_boot=' -e '^confirmed_this_boot=' -e '^waa_this_boot=' ''',
                       'Select in the first start after the install')
        r.check('first start after INSTALL selected wireless, in probation, waiting for its confirm',
                rc == 0 and 'selected_this_boot=yes' in out and 'confirmed_this_boot=pending' in out
                and 'probation=yes' in out and 'waa_this_boot=yes:ok' in out)
        rc, out = r.guest(['/data_persist/mx5-aa-dr/guard/mx5dr-guard', 'confirm'], label='Confirm of the first start')
        r.check('first start confirmed', rc == 0)
        rc, out = r.guest(['/bin/sh', '/data_persist/mx5-aa-dr/tools/waa_arm.sh'], label='TURN ON again: already on')
        if not r.check('the setting stayed on', rc == 0 and 'waa_arm_result=already_pending' in out):
            return r.summary()
        r.reboot('selected boot')
        # The normal SM branch executes before there is an SM process. Proc is
        # authored exactly as in emu.py. Preserve every byte of the owned block.
        # comm as on the car (owner's process listings): the SM main thread is
        # "[SM]MainThread", bds "BdsMainThread"; the launcher must select by exe.
        shutil.rmtree(r.root / 'proc/266')
        block = start.read_text().split(emu.BEGIN + 'SMCFG_NORMALMODE\n', 1)[1].split(emu.END, 1)[0]
        (r.root / 'dev/urandom').write_bytes(os.urandom(64))
        (r.root / 'var/run').mkdir(parents=True, exist_ok=True)
        # Collector evidence is covered separately. Keep its startup path
        # absent in this guest so a 24-hour collector cannot outlive the case.
        collector = r.base / 'tools/start_collector.sh'
        collector.rename(collector.with_suffix('.held'))
        proc_view = r'''
mkdir -p /proc/266/fd /proc/311/fd
printf '%s\000' /jci/sm/sm -f "$SMCFG_NORMALMODE" -e /tmp/smevents.txt > /proc/266/cmdline
ln -s /jci/sm/sm /proc/266/exe
echo '[SM]MainThread' > /proc/266/comm
printf '%s\000' /jci/bds/bds -interface dbus -configFilePath /data_persist/mx5-aa-dr/waa/BdsConfiguration.xml > /proc/311/cmdline
ln -s /jci/bds/bds /proc/311/exe
echo '311 (BdsMainThread) S 1 1 1 0 0 0 0 0 0 0 0 0 0 0 0 0 1 0 3456 0' > /proc/311/stat
echo BdsMainThread > /proc/311/comm
touch /proc/266/maps /proc/311/maps
'''
        damaged = r.clone('changed-payload')
        try:
            # Positive selection first, change one byte before the launcher
            # observes BDS. Both the receipt and argv still match the trial.
            rc, out = damaged.sh('SMCFG_NORMALMODE=$(/data_persist/mx5-aa-dr/guard/mx5dr-guard '
                                 'select /jci/sm/sm.conf) || exit 1\n' + proc_view +
                                 'echo changed >> /data_persist/mx5-aa-dr/waa/ap/lib.sh\n'
                                 'sh /data_persist/mx5-aa-dr/tools/start_waa.sh --worker "$SMCFG_NORMALMODE"\n'
                                 'cat /data_persist/waa/launch.log', 'Changed installed payload')
            r.check('real guard rejects changed payload at launch', rc == 0 and
                    'daemon was not started: waa_inputs' in out and
                    not (damaged.base.parent / 'waa/daemon.log').exists())
        finally:
            damaged.log.close()
        script = "SMCFG_NORMALMODE=/jci/sm/sm.conf\n" + block + proc_view + r'''
cd /data_persist/waa
for i in $(seq 1 40); do
    [ ! -e launch.log ] || { cat launch.log; exit 1; }
    [ ! -e credentials ] || break
    sleep 1
done
grep 'startup boot=' daemon.log && test -s credentials || exit 1
echo fixture-journal > /data_persist/mx5-aa-dr/logs/trace.0.jsonl
cat /proc/sys/kernel/random/boot_id > /data_persist/mx5-aa-dr/logs/capture.done
cp credentials /data_persist/mx5-aa-dr/backups/old-wireless/credentials || exit 1
cp credentials /data_persist/mx5-aa-dr/backups/old-wireless/autostart.before || exit 1
# The branch the car always takes (adv3 opus-b R1): jciAAPA's control FIFO
# exists, so stop_waa.sh runs the installed waa-daemon --reconcile-stop under
# the stock BusyBox "timeout -t". A stand-in for the shim publishes an armed
# attempt and answers the reconciling "end" the way the shim does.
mkdir -m 700 /tmp/waa && mkfifo -m 600 /tmp/waa/ctl || exit 1
st() {  # the daemon reads only a 0600 state file in the 0700 directory
    umask 077
    printf 'aap_session=1 activated=0 pairreq=0 cleanup=confirmed future=ignored ready=0 why=busy drain=ok retired=0 overflow=0 gen=replica-1 seq=%s state=%s pin=ok wired_busy=0 teardown=0 serial=WAA-BCA1 ended=%s last_end=%s last_detail=0 cmd_seq=%s last_cmd=%s\n' "$@" > /tmp/waa/state.new &&
        mv /tmp/waa/state.new /tmp/waa/state
}
st 1 armed 0 none 0 arm-ok
(
    exec 3<>/tmp/waa/ctl
    while IFS= read -r line <&3; do
        echo "$line" >> /tmp/standin.log
        [ "$line" != end ] || st 2 idle 1 stop 1 end
    done
) &
standin=$!
# The menu's own sequence (trial, choice 3), two processes under the real menu
# lock: on the car (v1.6.0) the export that followed the stop found the lock
# still held by the watcher of the stop's "busybox timeout".
/bin/sh /tmp/mnt/sda1/finish_capture.sh
finish=$?
echo "finish_exit=$finish"
MX5DR_FINISH_RC=$finish /bin/sh /tmp/mnt/sda1/export_logs.sh /tmp/mnt/sda1
rc=$?
kill "$standin" 2>/dev/null
echo "standin_commands=$(tr '\n' ',' < /tmp/standin.log 2>/dev/null)"
echo "daemon_startups=$(grep -c 'startup boot=' /data_persist/waa/daemon.log) daemon_exits=$(grep -c 'exit reason=stop-marker' /data_persist/waa/daemon.log)"
exit "$rc"
'''
        backup = r.base / 'backups/old-wireless'
        backup.mkdir()
        leaked = backup / 'credentials'
        rc, out = r.sh(script, 'Guard -> owned block -> detached launcher -> ARM daemon -> stop/export',
                       timeout=220)
        r.check('the export right after the stop finds the menu lock free',
                'finish_exit=0' in out and 'Another installer or USB export is active' not in out)
        if not r.check('real daemon starts, freezes and exports its final row',
                       rc == 0 and 'wireless_export=verified' in out):
            return r.summary()
        r.check('SAVE LOGS took the reconcile branch: the stand-in got "end", a second startup/exit pair',
                'standin_commands=end,' in out and 'daemon_startups=2 daemon_exits=2' in out)
        archive, = [p for p in (r.root / 'tmp/mnt/sda1').glob('mx5dr-logs-*.tar*')
                    if not p.name.endswith('.sha256')]
        key = leaked.read_bytes().splitlines()[1]
        with tarfile.open(archive) as tar:
            files = {m.name: tar.extractfile(m).read() for m in tar if m.isfile()}
        r.check('no key or private configuration in any archive member',
                all(key not in data and Path(name).name not in ('credentials', 'hostapd.conf',
                    'dhcp.conf', 'leases', 'environ', 'waa-arm', 'waa-consumed', 'waa-last')
                    for name, data in files.items()))
        r.check('the capture finish joined the running session, the export found it settled',
                'waa_stop=stopped' in out
                and any(k.endswith('/wireless-stop.txt') and b'waa_stop=not_running' in v for k, v in files.items())
                and any(k.endswith('/wireless/decision-startup.txt') and
                        v == b'boot=' + (r.root / 'proc/sys/kernel/random/boot_id').read_bytes().strip() +
                        b' launching\n' for k, v in files.items())
                and any(k.endswith('/wireless/daemon.log') and b'exit reason=stop-marker' in v
                        for k, v in files.items()))
        # The ordinary freeze acknowledgement above is a fixture. Both the
        # wireless stop and the export verification exercised here are real.
        rc, out = r.sh('cd /tmp/mnt/sda1 || exit 1\n'
                       'sh prune_logs.sh "/tmp/mnt/sda1/' + archive.name + '"',
                       'Prune ordinary journal after wireless export')
        r.check('prune leaves private state and removes the exported ordinary journal',
                rc == 0 and 'prune=done' in out and not (r.base / 'logs/trace.0.jsonl').exists()
                and (r.base.parent / 'waa/daemon.log').is_file())
        # Owner decision 2026-11-21: SAVE LOGS stopped wireless for the rest of
        # this boot only; the setting stays until TURN OFF or menu 4.
        r.check('SAVE LOGS kept the wireless setting', (r.base / 'guard/waa-on').is_file()
                and not (r.base / 'guard/waa-arm').exists())

        # The starts that follow, each with the real guard as the owned autostart block runs it:
        # select, the SM with that trial, confirm about 90 s later. "wireless=1": the trial
        # carries the shim (the candidate), "wireless=0": the canonical product.
        def start(label):
            r.reboot(label)
            return r.sh(r'''trial=$(/data_persist/mx5-aa-dr/guard/mx5dr-guard select /jci/sm/sm.conf) || exit 1
rm -rf /proc/266; mkdir -p /proc/266/fd
printf '%s\000' /jci/sm/sm -f "$trial" -e /tmp/smevents.txt > /proc/266/cmdline
ln -s /jci/sm/sm /proc/266/exe; echo '[SM]MainThread' > /proc/266/comm; touch /proc/266/maps
echo "wireless=$(grep -c /data_persist/mx5-aa-dr/waa/libwaa-jciaapa.so "$trial")"
/data_persist/mx5-aa-dr/guard/mx5dr-guard confirm''', label)
        stop = r.base.parent / 'waa/daemon.stop'
        latch = r.base.parent / 'waa/disable-next-start'
        rc, out = start('start after SAVE LOGS')
        r.check('the next start is wireless again by itself; SAVE LOGS\' stop is retired',
                rc == 0 and 'wireless=1' in out and not stop.exists())
        # The CMU resets itself in that wireless start: the SM writes a reset report (/data/*.out)
        # before it stops the watchdog, as on the car (guard report_fingerprint).
        # Owner 2026-12-05 ("'항상' 무선 동작시키라고"): a reset in a wireless
        # start is a record mark only; every next start is wireless again and
        # no latch is written (the reset latch of v1.6.13 is gone).
        rc, out = r.sh('echo "replica reset report" > /data/replica-reset.out', 'SM reset report')
        rc, out = start('start after one reset in a wireless start')
        r.check('one reset in a wireless start: wireless again, nothing latched',
                rc == 0 and 'wireless=1' in out and not latch.exists())
        rc, out = r.sh('echo "replica reset report 2" > /data/replica-reset.out', 'second SM reset report')
        rc, out = start('start after the second reset in a wireless start')
        r.check('after two resets in wireless starts: still wireless, nothing latched',
                rc == 0 and 'wireless=1' in out and not latch.exists())
        # A reset latch that v1.6.13 left on the car: it no longer stops a start.
        latch.write_text('reason=reset-in-wireless-boot boot=v1613-incident\n')
        latch.chmod(0o600)
        rc, out = start('start with an older release\'s reset latch')
        r.check('an older release\'s latch does not stop wireless', rc == 0 and 'wireless=1' in out)
        # SAVE LOGS in this ordinary start: finish, export, then prune of the verified archive.
        before = {p.name for p in (r.root / 'tmp/mnt/sda1').glob('mx5dr-logs-*')}
        rc, out = r.sh('''echo fixture-journal > /data_persist/mx5-aa-dr/logs/trace.0.jsonl
cat /proc/sys/kernel/random/boot_id > /data_persist/mx5-aa-dr/logs/capture.done
/bin/sh /tmp/mnt/sda1/finish_capture.sh
MX5DR_FINISH_RC=$? /bin/sh /tmp/mnt/sda1/export_logs.sh /tmp/mnt/sda1''', 'SAVE LOGS with the latch', timeout=220)
        new = [p for p in (r.root / 'tmp/mnt/sda1').glob('mx5dr-logs-*.tar*')
               if p.name not in before and not p.name.endswith('.sha256')]
        ok = rc == 0 and 'wireless_export=verified' in out and len(new) == 1
        if ok:
            rc, out = r.sh('cd /tmp/mnt/sda1 || exit 1\nsh prune_logs.sh "/tmp/mnt/sda1/' + new[0].name + '"',
                           'Prune after the save with the latch')
            ok = rc == 0 and 'prune=done' in out
        r.check('a verified SAVE LOGS preserves the earlier reset record',
                ok and latch.is_file() and latch.read_text() == 'reason=reset-in-wireless-boot boot=v1613-incident\n')
        rc, out = start('start after the verified save')
        r.check('wireless again without a new TURN ON', rc == 0 and 'wireless=1' in out)
        rc, out = r.guest(['/bin/sh', '/data_persist/mx5-aa-dr/tools/waa_arm.sh', '--cancel'], label='TURN OFF')
        r.check('TURN OFF', rc == 0 and 'waa_arm_result=canceled' in out and not (r.base / 'guard/waa-on').exists())
        r.check('TURN OFF records the owner choice', (r.base / 'guard/waa-owner-off').is_file())
        rc, out = start('start after TURN OFF')
        r.check('after TURN OFF the next start is normal', rc == 0 and 'wireless=0' in out)
        # Owner 2026-11-22: an update (INSTALL again) keeps the owner's TURN OFF.
        rc, out = r.guest(['/bin/sh', '/tmp/mnt/sda1/install.sh'], label='Update with wireless turned off')
        r.check('an update keeps wireless off', rc == 0 and 'it stays off' in out
                and not (r.base / 'guard/waa-on').exists())
        rc, out = start('start after the update')
        r.check('the start after that update is normal', rc == 0 and 'wireless=0' in out)
        rc, out = r.guest(['/bin/sh', '/tmp/mnt/sda1/uninstall.sh'], label='Disarm and remove policy')
        r.check('uninstalled, wireless turned off, the owner record gone', rc == 0 and not (r.base / 'guard/waa-on').exists()
                and not (r.base / 'guard/waa-owner-off').exists())
        r.reboot('off boot')
        # Menu 4's stop wrote daemon.stop again (the starts since SAVE LOGS retired it): the
        # private state changed after the last verified save, so menu 6 needs a new one first,
        # as the touch REMOVE does after its restart (save, then delete).
        rc, out = r.sh('/bin/sh /tmp/mnt/sda1/export_logs.sh /tmp/mnt/sda1', 'Save after the removal', timeout=220)
        r.check('the save after the removal is verified', rc == 0 and 'wireless_export=verified' in out)
        state_log = r.base.parent / 'waa/daemon.log'
        saved_log = state_log.read_bytes()
        state_log.write_bytes(b'x' + saved_log[1:])
        rc, out = r.guest(['/bin/sh', '/tmp/mnt/sda1/purge.sh', '/tmp/mnt/sda1'],
                          label='Refuse equal-length unexported state')
        r.check('changed evidence keeps both roots', rc != 0 and r.base.is_dir() and state_log.is_file())
        state_log.write_bytes(saved_log)
        proc = r.root / 'proc/266/cmdline'
        saved_argv = proc.read_bytes()
        proc.write_bytes(b'/jci/sm/sm\0-f\0/data_persist/waa/in-use\0')
        rc, out = r.guest(['/bin/sh', '/tmp/mnt/sda1/purge.sh', '/tmp/mnt/sda1'],
                          label='Refuse live sibling reference')
        r.check('kernel reference keeps both roots', rc != 0 and r.base.is_dir() and state_log.is_file())
        proc.write_bytes(saved_argv)
        rc, out = r.guest(['/bin/sh', '/tmp/mnt/sda1/purge.sh', '/tmp/mnt/sda1'], label='Verified purge')
        r.check('both roots absent after off boot', rc == 0 and not r.base.exists()
                and not (r.base.parent / 'waa').exists())
        return r.summary()
    finally:
        r.log.close()


if __name__ == '__main__':
    sys.exit(main())
