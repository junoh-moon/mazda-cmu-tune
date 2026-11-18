"""R2(b/c) helper: kernel TCP cost of the ORIGINAL 3.0.35 kernel per MB, and,
in the same boot, the per-MB cost of the AES-GCM decryption every AA byte gets anyway (stock openssl).
Run with --icount so CPU ticks are proportional to guest instructions (1 insn = 2^shift ns virtual)."""
import socket
import time

SNAP = 'head -3 /proc/stat; cat /proc/PID/stat 2>/dev/null; grep -E "fec|enet|eth0" /proc/interrupts'


def stat(vm, pid):
    out = vm.sh(SNAP.replace('PID', str(pid)), 60)
    rows = {}
    for line in out.splitlines():
        p = line.split('> ')[-1].split()  # the interactive shell prefixes its prompt
        if p and p[0].startswith('cpu'):
            rows[p[0]] = [int(x) for x in p[1:8]]  # user nice system idle iowait irq softirq
        elif p and p[0] == str(pid):
            rows['proc'] = (int(p[13]), int(p[14]))
    return rows, out


def send(mb, rate_mbit, rcvbuf):
    data = b'\0' * 65536
    s = socket.create_connection(('10.0.2.15', 5001), timeout=60)
    t0 = time.monotonic()
    sent = 0
    while sent < mb * 1048576:
        s.sendall(data)
        sent += len(data)
        if rate_mbit:
            ahead = sent * 8 / (rate_mbit * 1e6) - (time.monotonic() - t0)
            if ahead > 0:
                time.sleep(ahead)
    s.close()
    return time.monotonic() - t0


def tcp_rx(vm, deadline):
    if not vm.wait_shell(900):
        vm.log('no shell')
        return 2
    vm.log('shell up')
    vm.sh('cat /proc/cmdline; grep -E "^(MemTotal|MemFree)" /proc/meminfo; sysctl net.core.rmem_max net.ipv4.tcp_rmem 2>&1', 30)
    res = []
    # The emulated ENET does not receive (README), so sender and receiver are both in the guest: stock iperf
    # over the guest's own address (loopback path). The figure therefore holds TCP TX + RX stack work and
    # no NIC driver; it is an upper bound for the RX-side TCP/IP work only.
    for label, mb in (('loop-32M', 32), ('loop-32M-2', 32)):
        vm.sh('killall iperf 2>/dev/null; (iperf -s -p 5001 -w 256K > /tmp/iperf-s.log 2>&1 &); sleep 2', 30)
        a, _ = stat(vm, 1)
        out = vm.sh(f'iperf -c 10.0.2.15 -p 5001 -w 256K -n {mb}M 2>&1 | tail -2', 900)
        b, _ = stat(vm, 1)
        d = {k: [y - x for x, y in zip(a[k], b[k])] for k in a if k.startswith('cpu')}
        row = dict(label=label, mb=mb, cpu_all_user_nice_sys_idle_iow_irq_sirq=d.get('cpu'), iperf=out.strip()[-160:])
        res.append(row)
        vm.log('tcp', row)
    # AES-GCM decrypt reference (the receiver's TLS suite is ECDHE-RSA-AES256-GCM-SHA384), same boot, same clock
    ssl = vm.sh('openssl version; openssl speed -elapsed -evp aes-256-gcm 2>&1 | tail -4; '
                'openssl speed -elapsed aes-256-cbc 2>&1 | tail -3', 900)
    vm.log('openssl', ssl[-600:])
    (vm.out / 'netcost.txt').write_text('\n'.join(map(str, res)) + '\n\n' + ssl)
    return 0
