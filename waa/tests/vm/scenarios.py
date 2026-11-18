"""Scenarios for vmrun.py. Each takes (vm, deadline) and returns an exit code.
All raw guest output goes to the run's out dir (private: OEM logs)."""
import time

SNAP = r'''
echo "== uptime $(cat /proc/uptime) load $(cat /proc/loadavg)"
cat /proc/meminfo
echo "== stat"; head -3 /proc/stat
echo "== smctl"; timeout -t 15 /jci/sm/smctl -g 2>&1
echo "== procs (pid rss_kB pss_kB utime stime threads name cmd)"
for d in /proc/[0-9]*; do
  p=${d#/proc/}
  [ -r $d/smaps ] || continue
  n=$(awk '/^Name:/{print $2}' $d/status)
  r=$(awk '/^VmRSS:/{print $2}' $d/status)
  [ -n "$r" ] || continue
  pss=$(awk '/^Pss:/{s+=$2} END{print s+0}' $d/smaps)
  th=$(awk '/^Threads:/{print $2}' $d/status)
  st=$(cut -d')' -f2 $d/stat | awk '{print $12, $13}')
  c=$(tr '\000' ' ' < $d/cmdline | cut -c1-90)
  echo "P $p $r $pss $st $th $n $c"
done
'''


def collect(vm, tag):
    text = vm.sh(SNAP, 120)
    (vm.out / f'snap-{tag}.txt').write_text(text)
    return text


def sm_states(text):
    """Parse smctl -g output into {service: state} (format learned from the first run)."""
    states = {}
    cur = None
    for line in text.split('== smctl', 1)[-1].split('== procs', 1)[0].splitlines():
        line = line.strip()
        if line.startswith('Name:') or line.startswith('Service name:'):
            cur = line.split(':', 1)[1].strip()
        elif line.startswith('State:') and cur:
            states[cur] = line.split(':', 1)[1].strip()
    return states


def final(vm):
    out = vm.sh('cat /tmp/smevents.txt; echo ==== SMLOG; tail -c 200000 /tmp/waa-vm/sm.log; '
                'echo ==== DMESG; dmesg | tail -c 60000; echo ==== SYSLOG; tail -c 300000 /tmp/waa-vm/syslog.log', 180)
    (vm.out / 'final-logs.txt').write_text(out)


def probe(vm, deadline):
    """V1: boot, let the original SM run the graph, snapshot every 120 s until the deadline."""
    if not vm.wait_shell(600):
        vm.log('guest shell never came up')
        return 2
    vm.log('shell up')
    i = 0
    while time.monotonic() < deadline - 150 and vm.alive():
        vm.idle(120 if i else 60)
        text = collect(vm, f'{i:02d}')
        vm.log(f'snap {i}', text.split('\n', 2)[1][:100] if '\n' in text else text[:100])
        i += 1
    final(vm)
    return 0


def uarttest(vm, deadline):
    """Phone-bridge UART check: bytes host->guest on ttymxc4 with and without RTS/CTS flow control."""
    import socket as so
    if not vm.wait_shell(600):
        return 2
    s = so.socket(so.AF_UNIX, so.SOCK_STREAM)
    s.connect(str(vm.out / 'phone.sock'))
    for flags in ('raw -echo', 'raw -echo -crtscts', 'raw -echo -crtscts -ixon -ixoff clocal'):
        vm.sh(f'stty -F /dev/ttymxc4 {flags} 115200; stty -F /dev/ttymxc4 -a | head -4; rm -f /tmp/rx.bin; '
              '(timeout -t 15 cat /dev/ttymxc4 > /tmp/rx.bin &) ; sleep 2', 30)
        s.sendall(bytes(range(256)) * 4)
        time.sleep(15)
        out = vm.sh('wc -c < /tmp/rx.bin; stty -F /dev/ttymxc4 -a | grep -o -- "-*crtscts"', 30)
        vm.log('uart', flags, '->', out.strip().replace('\n', ' '))
    return 0


def uarttest2(vm, deadline):
    """Full phone bridge: host -> ttymxc4 -> guest nc -> TCP -> guest nc -l (file), and back."""
    if not vm.wait_shell(600):
        return 2
    vm.sh('(tcpsvd 0 6000 sh -c "cat > /tmp/got.bin" 2>/tmp/ncl.err &); sleep 1', 30)
    s = vm.phone_connect(6000)
    time.sleep(3)
    vm.log('after connect', vm.sh('ps | grep -v grep | grep nc; netstat -tan | grep 6000', 30).strip().replace('\n', ' | '))
    s.sendall(b'\x00\x03\x00\x08\x00\x02\x00\x01\x00\x05\x00\x00' + bytes(range(256)))
    time.sleep(10)
    vm.log('got', vm.sh('wc -c < /tmp/got.bin; cat /tmp/ncl.err', 30).strip().replace('\n', ' '))
    vm.phone_drop()
    return 0


def uarttest3(vm, deadline):
    """guest -> host volume on ttymxc4 (the phone direction for ClientHello and media)."""
    import socket as so
    if not vm.wait_shell(600):
        return 2
    s = so.socket(so.AF_UNIX, so.SOCK_STREAM)
    s.connect(str(vm.out / 'phone.sock'))
    for flags in ('raw -echo', 'raw -echo -crtscts clocal'):
        vm.sh(f'stty -F /dev/ttymxc4 {flags} 115200; (head -c 3000 /dev/urandom > /dev/ttymxc4 &); sleep 1', 30)
        s.settimeout(20)
        got = 0
        try:
            while got < 3000:
                d = s.recv(65536)
                if not d:
                    break
                got += len(d)
        except OSError:
            pass
        vm.log('g2h', flags, got)
    return 0


def v3(vm, deadline):
    """V3: waa/ap/ap.sh non-radio parts against the image's own iptables/BusyBox/D-Bus/BLM NMS."""
    import re
    if not vm.wait_shell(600):
        return 2
    end = time.monotonic() + 420
    st = {}
    while time.monotonic() < end:
        st = dict(re.findall(r'Svc: (\S+), State: (\S+)', vm.sh('timeout -t 15 /jci/sm/smctl -g 2>&1', 40)))
        if st.get('blm_nms_svc') == 'RUNNING' and st.get('start_network') in ('RUNNING', 'STOPPED'):
            break
        vm.idle(20)
    vm.log('services', {k: v for k, v in st.items() if 'nms' in k.lower() or k.startswith(('start_', 'stage_w'))})
    collect(vm, 'v3-up')
    out = vm.sh('sh /waa/v3_guest.sh /tmp/v3.out; cat /tmp/v3.out', 900)
    (vm.out / 'v3.txt').write_text(out)
    vm.log('v3 done', len(out))
    final(vm)
    return 0
