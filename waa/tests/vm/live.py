"""V2 scenarios: the real jciAAPA (+ shim from sm.conf LD_PRELOAD) and the real aap_service under the
original SM in the system VM; the fake phone runs in the container and connects over the emulated
ethernet. Phone helpers are the existing gate code (../receiver/peer.py, ../blm/phone.py)."""
import re
import socket
import sys
import time

sys.path[:0] = ['/waatests/receiver', '/waatests/blm']
from scenarios import collect, final  # noqa: E402

PKI = '/out/overlay/waa/pki'  # fixture identities (host-generated); the guest reads ca/receiver from /waa/pki
MAC = '02:00:00:00:00:0a'
PORT = 5288
AA = ('jciAAPA', 'aap_service', 'devicemanager', 'jciCDRP')
HMI = 'unix:path=/tmp/dbus_hmi_socket'


def smctl(vm):
    out = vm.sh('timeout -t 15 /jci/sm/smctl -g 2>&1', 40)
    return dict(re.findall(r'Svc: (\S+), State: (\S+)', out))


def pids(vm):
    out = vm.sh('for d in /proc/[0-9]*; do n=$(tr "\\000" " " < $d/cmdline 2>/dev/null | cut -c1-80); '
                'echo "${d#/proc/} $n"; done', 40)
    res = {}
    for line in out.splitlines():
        p = line.split(None, 1)
        if len(p) == 2:
            for name in AA:
                if (f' {name} ' in f' {p[1]} ') or p[1].startswith('/usr/bin/' + name):
                    res[name] = p[0]
    return res


def state(vm):
    out = vm.sh('cat /tmp/waa/state 2>/dev/null', 20)
    s = dict(kv.split('=', 1) for kv in out.split() if '=' in kv)  # drops the interactive prompt
    return s or {'raw': out.strip()}


def ctl(vm, line, timeout=30):
    before = int(state(vm).get('cmd_seq', '0'))
    vm.sh(f'[ -p /tmp/waa/ctl ] && echo "{line}" > /tmp/waa/ctl', 20)  # never create a regular file there
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        s = state(vm)
        if int(s.get('cmd_seq', '0')) > before:
            return s
        time.sleep(1)
    return state(vm)


def wait_state(vm, cond, timeout):
    end = time.monotonic() + timeout
    s = {}
    while time.monotonic() < end:
        s = state(vm)
        try:
            if cond(s):
                return True, s
        except KeyError:
            pass
        time.sleep(2)
    return False, s


def wait_up(vm, deadline, names=('jciAAPA', 'aap_service')):
    if not vm.wait_shell(900):
        vm.log('guest shell never came up')
        return None
    vm.log('shell up')
    while time.monotonic() < deadline:
        st = smctl(vm)
        if st and all(st.get(n) == 'RUNNING' for n in names):
            vm.log('services running', {n: st.get(n) for n in names})
            return st
        vm.idle(20)
    return None


def sm_health(vm, tag, ref_pids):
    st = smctl(vm)
    p = pids(vm)
    bad = {n: st.get(n) for n in AA if st.get(n) not in ('RUNNING', None)}
    changed = {n: (ref_pids.get(n), p.get(n)) for n in AA if ref_pids.get(n) != p.get(n)}
    running = sum(1 for v in st.values() if v == 'RUNNING')
    vm.log(f'health {tag}: running={running}/{len(st)} aa_not_running={bad} pid_changes={changed}')
    return st, p, bad, changed


def session(vm, phone_steps, label):
    """One wireless session from the container. Returns the furthest step reached and an error string."""
    from peer import version_request, client_hello, authenticate, discovery
    reached, err, sock = [], '', None
    try:
        sock = vm.phone_connect(PORT)
        sock.settimeout(180)
        version_request(sock)
        reached.append('VersionRequest')
        hello = client_hello(sock)
        reached.append('ClientHello')
        from pathlib import Path
        tls, incoming, outgoing, auth = authenticate(sock, hello, Path(PKI))
        reached.append(f'AuthComplete={auth.hex()}')
        if auth != b'\x08\x00':
            return reached, 'auth rejected', sock
        response = discovery(sock, tls, incoming, outgoing)
        reached.append(f'ServiceDiscoveryResponse {len(response)} B')
        if phone_steps:
            from phone import Phone
            ph = Phone(sock, tls, incoming, outgoing)
            ph.open_channel(1)
            reached.append('video channel open')
            ph.video_setup(1)
            reached.append('video Setup -> Config')
            ph.open_channel(9)
            ph.bt_pairing_request(9, MAC)
            reached.append('BluetoothPairingRequest sent')
            time.sleep(15)
            reached.append(f'phone saw {ph.seen[-12:]}')
    except Exception as e:  # noqa: BLE001 - the stopping point is the result
        err = f'{type(e).__name__}: {e}'
    vm.log(f'session {label}: reached={reached} err={err}')
    return reached, err, sock


def guest_logs(vm, tag):
    out = vm.sh('echo == shim; cat /tmp/waa/log 2>/dev/null | tail -c 20000; echo == state; cat /tmp/waa/state; '
                'echo == netstat; netstat -tan 2>/dev/null | head -30; '
                'echo == sm-ping-failures; grep -cE "not been answered|answer timeout has expired|reset_board=.yes. exited|stop pinging watchdog" /tmp/waa-vm/syslog.log*; '
                'echo == smlog-aap; grep -a -iE "aap|tls|ssl|verif|wifi|socket|accessory|version|recv|read" /tmp/waa-vm/sm.log | tail -c 40000; '
                'echo == syslog-aa; grep -iE "aapa|aap_|AAP|devmgr|waa|cdrp" /tmp/waa-vm/syslog.log | tail -c 60000', 120)
    (vm.out / f'guest-{tag}.txt').write_text(out)
    return out


def ensure_attrs(vm):
    """If jciAAPA has not registered with devicemanager yet, the missing input is BCA's vehicle BT MAC
    (no Bluetooth chip in the VM). Supply it the way BCA does (HMI bus call), and say so in the log."""
    r = vm.sh(f'. /tmp/dbus.env 2>/dev/null; dbus-send --address={HMI} --type=method_call --print-reply '
              f'--dest=com.jci.aapa /com/jci/aapa com.jci.aapa.SetVehicleBtMacAddress '
              f'string:02:00:00:00:00:02 uint32:17 2>&1', 40)
    vm.log('BCA stand-in SetVehicleBtMacAddress ->', r.strip()[:200])


def v2(vm, deadline, idle_minutes=6, cycles=20, phone_steps=True):
    st = wait_up(vm, deadline)
    if st is None:
        final(vm)
        return 2
    ref = pids(vm)
    vm.log('pids', ref)
    collect(vm, 'v2-00-up')
    guest_logs(vm, '00-up')
    vm.log('shim state at start', state(vm))
    # (a) idle pass-through: same SM states, jciAAPA alive and answering SM pings for several minutes
    t_end = time.monotonic() + idle_minutes * 60
    while time.monotonic() < t_end and vm.alive():
        vm.idle(60)
        sm_health(vm, 'idle', ref)
    collect(vm, 'v2-01-idle-end')
    if not vm.alive():
        return 3
    if state(vm).get('pin') != 'ok':
        vm.log('shim not pinned/ready:', state(vm))
    # (b) armed session. The current shim activates with jciAAPA's devicemanager registration, which
    # waits for BCA's vehicle BT MAC (no BT chip here): supply it first if the control files are absent.
    if 'seq' not in state(vm):
        ensure_attrs(vm)
        ok, s0 = wait_state(vm, lambda s: 'seq' in s, 180)
        vm.log('shim state after BT MAC', ok, s0)
    s = ctl(vm, f'arm bca:10 10.0.2.15 {PORT} Fixture phone', 60)
    vm.log('arm ->', s)
    if s.get('last_cmd', '').startswith('arm-refused:no-'):
        ensure_attrs(vm)
        for _ in range(20):
            vm.idle(15)
            s = ctl(vm, f'arm bca:10 10.0.2.15 {PORT} Fixture phone', 60)
            vm.log('arm ->', s)
            if s.get('last_cmd') == 'arm-ok' or not s.get('last_cmd', '').startswith('arm-refused:no-'):
                break
    guest_logs(vm, '01-armed')
    if s.get('last_cmd') != 'arm-ok':
        collect(vm, 'v2-02-arm-refused')
        final(vm)
        return 4
    reached, err, sock = session(vm, phone_steps, 'full')
    time.sleep(20)
    vm.log('state after session steps', state(vm))
    guest_logs(vm, '02-session')
    collect(vm, 'v2-02-session')
    sm_health(vm, 'in-session', ref)
    # hold the session for 2 minutes (pings answered by the Phone thread), then (c) teardown by socket drop
    time.sleep(120)
    sm_health(vm, 'held', ref)
    vm.phone_drop()
    if sock:
        sock.close()
    ok, s = wait_state(vm, lambda s: s['state'] == 'idle' and s['teardown'] == '0', 120)
    vm.log('after drop', ok, s)
    guest_logs(vm, '03-dropped')
    collect(vm, 'v2-03-dropped')
    sm_health(vm, 'after-drop', ref)
    # 20 cycles: arm (listener reused) -> connect -> version/TLS/discovery -> drop; watch RSS/fds/states
    rows = []
    for i in range(cycles):
        if time.monotonic() > deadline - 240 or not vm.alive():
            vm.log('stopping cycles early at', i)
            break
        wait_state(vm, lambda s: s['teardown'] == '0', 30)
        s = ctl(vm, f'arm bca:10 10.0.2.15 {PORT} Fixture phone', 60)
        if s.get('last_cmd') != 'arm-ok':
            vm.log(f'cycle {i} arm refused', s)
            rows.append((i, 'arm-refused', s.get('last_cmd')))
            continue
        reached, err, sock = session(vm, False, f'cycle-{i}')
        vm.phone_drop()
        if sock:
            sock.close()
        ok, s = wait_state(vm, lambda s: s['state'] == 'idle' and s['teardown'] == '0', 90)
        p = pids(vm)
        mem = vm.sh(' '.join(f'echo {n} $(grep -E "VmRSS|Threads" /proc/{pid}/status | tr -s " \\t" " "  | tr "\\n" " ") '
                             f'fds=$(ls /proc/{pid}/fd | wc -l);' for n, pid in p.items()), 40)
        rows.append((i, reached[-1] if reached else '-', err[:60], ok, s.get('last_end'), s.get('last_detail'),
                     ' | '.join(mem.split('\n'))))
        vm.log(f'cycle {i}', rows[-1])
    (vm.out / 'cycles.txt').write_text('\n'.join(map(str, rows)) + '\n')
    sm_health(vm, 'end', ref)
    collect(vm, 'v2-04-end')
    guest_logs(vm, '04-end')
    final(vm)
    return 0


def v2_idle(vm, deadline):
    """Idle pass-through only (no session)."""
    st = wait_up(vm, deadline)
    if st is None:
        final(vm)
        return 2
    ref = pids(vm)
    collect(vm, 'idle-00')
    i = 1
    while time.monotonic() < deadline - 200 and vm.alive():
        vm.idle(120)
        sm_health(vm, f'idle-{i}', ref)
        i += 1
    collect(vm, 'idle-end')
    guest_logs(vm, 'idle-end')
    final(vm)
    return 0


def v2_session(vm, deadline):
    """V1 states + V2 (a) idle 6 min + (b) one armed session as far as it goes + (c) one teardown."""
    return v2(vm, deadline, idle_minutes=6, cycles=0, phone_steps=True)


def v2_cycles(vm, deadline):
    """V2 (c) repeated: 20 x arm -> connect -> version/TLS/discovery -> drop, short idle check first."""
    return v2(vm, deadline, idle_minutes=1, cycles=20, phone_steps=False)


def v2_session_short(vm, deadline):
    """As v2_session with a 2-minute idle check (the 6-minute idle case is its own run)."""
    return v2(vm, deadline, idle_minutes=2, cycles=0, phone_steps=True)


def v2_quick(vm, deadline):
    """Straight to the armed session (idle cases are their own runs)."""
    return v2(vm, deadline, idle_minutes=0, cycles=0, phone_steps=True)


def v2_full_cycles(vm, deadline):
    """Armed session with all phone steps + held 2 min + drop, then up to 20 short sessions."""
    return v2(vm, deadline, idle_minutes=0, cycles=20, phone_steps=True)
