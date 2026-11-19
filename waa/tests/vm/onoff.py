"""On/off boot scenarios for vmrun.py (driver side; see README "On/off boots").
Plan from the kernel argument waa_plan=<plan> (also read by nobody in the guest):
  install   menu 1 of the bundle on the stick (at uptime >= 240 s), then menu 5 (real reboot command)
  measure   evidence at uptime 360 and 600 s, then power off (state carried)
  arm       = measure, then the installed waa_arm.sh, then menu 5
  wireless  evidence at 360/480/600 s, then menu 3 (SAVE LOGS) and an in-guest archive check, then menu 5
  after     = measure, then menu 4 (uninstall), then menu 5
  final     evidence at 240 s, then power off
  armnew    evidence at 240 s, plain waa_arm.sh (expected refusal) then waa_arm.sh --new, menu 5
  stopsvc   wireless boot; when the daemon is up, SM stops jciAAPA (smctl), evidence, then menu 3 + menu 5
Every guest output is written to the run directory (private: OEM logs)."""
import re
import time

STICK = '/tmp/mnt/sda1'


def plan_of(vm):
    m = re.search(r'waa_plan=(\S+)', vm.args.append)
    return m.group(1) if m else 'measure'


def uptime(vm):
    # The UART shell is interactive (prompt on the output): take the marked value.
    m = re.search(r'UPT=(\d+\.\d+)', vm.sh('echo "UPT=$(cut -d" " -f1 /proc/uptime)"', 30))
    return float(m.group(1)) if m else -1.0


def wait_uptime(vm, target, deadline):
    while vm.alive() and time.monotonic() < deadline:
        u = uptime(vm)
        if u >= target:
            return True
        vm.idle(min(20, max(2, target - u)))
    return False


def save(vm, name, text):
    (vm.out / name).write_text(text)
    return text


def evidence(vm, tag):
    host = open('/proc/loadavg').read().strip()  # the container sees the host's load (TCG timing noise)
    text = save(vm, f'ev-{tag}.txt', vm.sh(f'sh /waa/evidence.sh {tag}', 400) + f'\nHOST_LOADAVG {host}\n')
    m = re.search(r'FREE_BUF_CACHED_KB (\d+)', text)
    p = re.search(r'PING_FAILURE_LINES (\d+)', text)
    vm.log(f'evidence {tag}: free+buf+cached={m and m.group(1)} ping_lines={p and p.group(1)}')
    return text


def menu(vm, choice, tag, timeout=1500):
    vm.log(f'menu {choice} ({tag})')
    return save(vm, f'menu-{tag}.txt', vm.sh(f'sh /waa/mkstick.sh; cd {STICK} && printf "{choice}\\n0\\n" | sh {STICK}/trial; '
                                             f'echo "menu_rc=$?"', timeout))


def reboot_menu(vm, tag):
    """Menu 5: the bundle's reboot_cmu.sh -> original /sbin/reboot -> PID 1 shutdown + state dump."""
    vm.log('menu 5 (reboot)')
    out = vm.sh(f'sh /waa/mkstick.sh; cd {STICK} && printf "5\\n" | sh {STICK}/trial; echo "menu_rc=$?"', 120)
    save(vm, f'menu-5-{tag}.txt', out)
    return finish(vm, 'reboot')


def finish(vm, what):
    """The guest's reset/power-off path is not emulated for this board (the kernel prints
    "Restarting system." and QEMU keeps running), so end QEMU once PID 1 has dumped the state."""
    end = time.monotonic() + 900
    while time.monotonic() < end and vm.alive() and 'WAA_PERSIST_END' not in vm.console_text():
        time.sleep(3)
    ok = 'WAA_PERSIST_END' in vm.console_text()
    time.sleep(5)
    if vm.alive():
        vm.proc.terminate()
        try:
            vm.proc.wait(timeout=20)
        except Exception:  # noqa: BLE001
            vm.proc.kill()
    vm.log(f'{what}: state dump {"complete" if ok else "MISSING"}; qemu ended')
    return 0 if ok else 1


def poweroff(vm):
    vm.sh('touch /tmp/waa-vm/stop', 10)
    return finish(vm, 'poweroff')


ARCHIVE_CHECK = r'''
cd /tmp/mnt/sda1 || exit 1
key=$(sed -n 2p /data_persist/waa/credentials 2>/dev/null)
ssid=$(sed -n 1p /data_persist/waa/credentials 2>/dev/null)
echo "key_known=$([ -n "$key" ] && echo yes || echo no)"
ls -la
for a in mx5dr-logs-*.tar*; do
    case "$a" in *.sha256) continue;; esac
    echo "== archive $a $(wc -c < "$a") B"
    rm -rf /tmp/waa-vm/x; mkdir -p /tmp/waa-vm/x
    case "$a" in *.gz) tar -xzf "$a" -C /tmp/waa-vm/x;; *) tar -xf "$a" -C /tmp/waa-vm/x;; esac
    echo "extract_rc=$?"
    find /tmp/waa-vm/x -type f | sed 's#^/tmp/waa-vm/x/##' | sort
    echo "KEY_HITS $( [ -n "$key" ] && grep -r -l -F "$key" /tmp/waa-vm/x | wc -l || echo n/a)"
    echo "SSID_HITS $( [ -n "$ssid" ] && grep -r -l -F "$ssid" /tmp/waa-vm/x | wc -l || echo n/a)"
    echo "FORBIDDEN_NAMES $(find /tmp/waa-vm/x -type f | grep -c -E '/(credentials|hostapd.conf|dhcp.conf|leases|environ|waa-arm|waa-consumed|waa-last)$')"
    for f in $(find /tmp/waa-vm/x -type f | grep -E '/wireless'); do
        if [ -n "$key" ] && grep -q -F "$key" "$f"; then echo "--- $f REDACTED"; continue; fi
        echo "--- $f"; tail -n 60 "$f"
    done
done
'''


def run(vm, deadline):
    plan = plan_of(vm)
    vm.log('plan', plan)
    if not vm.wait_shell(900):
        vm.log('guest shell never came up')
        return 2
    vm.log('shell up, uptime', uptime(vm))
    if plan == 'install':
        wait_uptime(vm, 240, deadline)
        evidence(vm, 'pre-install')
        out = menu(vm, 1, '1-install')
        vm.log('install output tail:', out.strip().splitlines()[-3:] if out.strip() else out)
        save(vm, 'post-install.txt', vm.sh(
            'diff /tmp/waa-vm/pristine.list /dev/null >/dev/null; '
            'B=/data_persist/mx5-aa-dr; ls -la $B $B/guard $B/waa $B/tools /data_persist/waa 2>&1; '
            'cat $B/guard/waa-prepare 2>&1; sha256sum /usr/bin/autostart; '
            'sed -n "/MX5DR ONE-BOOT BEGIN SMCFG_NORMALMODE/,/MX5DR ONE-BOOT END SMCFG_NORMALMODE/p" /usr/bin/autostart; '
            '$B/guard/mx5dr-guard status', 300))
        return reboot_menu(vm, 'install')
    if plan == 'armnew':  # after a SAVE LOGS stop: the operator's explicit new decision
        wait_uptime(vm, 240, deadline)
        evidence(vm, 'u240')
        out = save(vm, 'arm.txt', vm.sh('/bin/sh /data_persist/mx5-aa-dr/tools/waa_arm.sh; echo "arm_rc=$?"; '
                                        '/bin/sh /data_persist/mx5-aa-dr/tools/waa_arm.sh --new; echo "armnew_rc=$?"', 300))
        vm.log('arm:', [ln for ln in out.splitlines() if 'waa_arm' in ln or '_rc' in ln])
        return reboot_menu(vm, 'arm')
    if plan in ('measure', 'arm', 'after'):
        wait_uptime(vm, 360, deadline)
        evidence(vm, 'u360')
        wait_uptime(vm, 600, deadline)
        evidence(vm, 'u600')
        if plan == 'measure':
            return poweroff(vm)
        if plan == 'arm':
            out = save(vm, 'arm.txt', vm.sh('/bin/sh /data_persist/mx5-aa-dr/tools/waa_arm.sh; echo "arm_rc=$?"; '
                                            'ls -la /data_persist/mx5-aa-dr/guard', 300))
            vm.log('arm:', [ln for ln in out.splitlines() if 'waa_arm' in ln or 'arm_rc' in ln])
            return reboot_menu(vm, 'arm')
        out = menu(vm, 4, '4-uninstall')
        vm.log('uninstall tail:', out.strip().splitlines()[-4:])
        save(vm, 'post-uninstall.txt', vm.sh('sha256sum /usr/bin/autostart; ls -la /data_persist /data_persist/mx5-aa-dr '
                                             '/data_persist/waa 2>&1; grep -c MX5DR /usr/bin/autostart', 120))
        return reboot_menu(vm, 'uninstall')
    if plan == 'final':
        wait_uptime(vm, 240, deadline)
        evidence(vm, 'u240')
        return poweroff(vm)
    if plan in ('wireless', 'stopsvc'):
        if plan == 'wireless':
            for t in (240, 360, 480, 600):
                wait_uptime(vm, t, deadline)
                evidence(vm, f'u{t}')
        else:
            wait_uptime(vm, 300, deadline)
            evidence(vm, 'u300-before-stop')
            out = save(vm, 'smctl-stop.txt', vm.sh(
                'date +%s.%N 2>/dev/null; cat /proc/uptime; '
                'timeout -t 60 /jci/sm/smctl -s -n jciAAPA 2>&1; echo "smctl_rc=$?"; cat /proc/uptime', 120))
            vm.log('smctl stop:', out.strip().splitlines()[-3:])
            vm.idle(30)
            evidence(vm, 'after-stop')
        out = menu(vm, 3, '3-savelogs', 900)
        vm.log('save logs tail:', out.strip().splitlines()[-4:])
        save(vm, 'archive-check.txt', vm.sh(ARCHIVE_CHECK, 600))
        evidence(vm, 'after-savelogs')
        return reboot_menu(vm, 'savelogs')
    vm.log('unknown plan', plan)
    return 2
