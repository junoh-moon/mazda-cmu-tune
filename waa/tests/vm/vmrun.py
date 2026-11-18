#!/usr/bin/env python3
"""Boot the ORIGINAL CMU zImage + a waa initramfs on qemu-system-arm sabrelite and drive it.
Runs INSIDE the disposable cmutune-qemu container (root, NET_ADMIN, /dev/net/tun): creates tap0
(10.0.2.1/24) for the board's FEC ethernet, sets the CMU machine id at the zImage entry through the
GDB stub exactly like aa-dr/tests/packaging/oem_system_emulation.py (imported from there), then runs
a scenario function against the guest's TCP shell (10.0.2.15:2323).
Usage: vmrun.py --kernel K --initrd I --out DIR --seconds N [--append ARGS] --scenario mod:func [--smp 2]
"""
import argparse
import fcntl
import importlib
import os
import socket
import struct
import subprocess
import sys
import time
from pathlib import Path

sys.path.insert(0, os.environ.get('WAA_OEM_EMU', '/aadr-pack'))
from oem_system_emulation import select_cmu_machine  # noqa: E402

GUEST = '10.0.2.15'


def tap_up(name='tap0', addr='10.0.2.1', mask='255.255.255.0'):
    TUNSETIFF, TUNSETPERSIST, IFF_TAP, IFF_NO_PI = 0x400454ca, 0x400454cb, 0x0002, 0x1000
    fd = os.open('/dev/net/tun', os.O_RDWR)
    fcntl.ioctl(fd, TUNSETIFF, struct.pack('16sH', name.encode(), IFF_TAP | IFF_NO_PI))
    fcntl.ioctl(fd, TUNSETPERSIST, 1)
    os.close(fd)
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    SIOCSIFADDR, SIOCSIFNETMASK, SIOCGIFFLAGS, SIOCSIFFLAGS = 0x8916, 0x891c, 0x8913, 0x8914

    def sa(ip):
        return struct.pack('16sH2s4s8s', name.encode(), socket.AF_INET, b'\0\0', socket.inet_aton(ip), b'\0' * 8)
    fcntl.ioctl(s, SIOCSIFADDR, sa(addr))
    fcntl.ioctl(s, SIOCSIFNETMASK, sa(mask))
    flags = struct.unpack('16sH', fcntl.ioctl(s, SIOCGIFFLAGS, struct.pack('16sH', name.encode(), 0))[:18])[1]
    fcntl.ioctl(s, SIOCSIFFLAGS, struct.pack('16sH', name.encode(), flags | 1))
    s.close()


class VM:
    def __init__(self, args):
        self.args = args
        self.out = Path(args.out)
        self.console = self.out / 'console.log'
        self.t0 = time.monotonic()
        self.lock = __import__('threading').Lock()
        self.shell = None
        self.seq = 0

    def log(self, *a):
        line = f'[{time.monotonic() - self.t0:7.1f}] ' + ' '.join(str(x) for x in a)
        print(line, flush=True)
        with open(self.out / 'driver.log', 'a') as f:
            f.write(line + '\n')

    def start(self):
        a = self.args
        gdb = self.out / 'gdb.sock'
        cmd = ['nice', '-n', '10', 'qemu-system-arm', '-machine', 'sabrelite', '-smp', str(a.smp), '-m', str(a.mem),
               '-accel', 'tcg,thread=' + a.tcg, '-display', 'none', '-monitor', 'none', '-no-reboot',
               '-nic', 'tap,ifname=tap0,script=no,downscript=no',
               '-serial', f'unix:{self.out}/shell.sock,server=on,wait=off', '-serial', 'file:' + str(self.console),
               '-serial', 'null', '-serial', f'unix:{self.out}/phone.sock,server=on,wait=off', '-serial', 'null', '-S', '-gdb', f'unix:{gdb},server=on,wait=off',
               '-kernel', a.kernel, '-initrd', a.initrd, '-append',
               'console=ttymxc1,115200 lpj=8495104 ldb=sin0 loglevel=7 usbcore.authorized_default=0 panic=0 '
               'mxc_vpu_mempool.max_instances=3 rdinit=/init ' + a.append]
        if a.icount:
            cmd[cmd.index('-accel'):cmd.index('-accel') + 2] = ['-icount', a.icount]
        self.log('qemu', ' '.join(cmd))
        self.proc = subprocess.Popen(cmd, stdin=subprocess.DEVNULL, stdout=open(self.out / 'qemu.log', 'wb'),
                                     stderr=subprocess.STDOUT, start_new_session=True)
        rec = {}
        select_cmu_machine(gdb, self.proc, time.monotonic() + 30, rec)
        self.log('machine id', rec.get('before'), '->', rec.get('after'))

    def alive(self):
        return self.proc.poll() is None

    def console_text(self):
        return self.console.read_text(errors='replace') if self.console.exists() else ''

    def wait_console(self, marker, timeout):
        end = time.monotonic() + timeout
        while time.monotonic() < end and self.alive():
            if marker in self.console_text():
                return True
            time.sleep(1)
        return marker in self.console_text()

    def sh(self, command, timeout=60):
        """Run one command in the guest root shell on UART1 (ttymxc0); returns its combined output.
        The emulated ENET transmits but never receives with this kernel (README), so the TCP shell is unused."""
        with self.lock:
            try:
                if self.shell is None:
                    self.shell = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                    self.shell.connect(str(self.out / 'shell.sock'))
                self.seq += 1
                marker = f'__WAA_END_{self.seq}__'
                self.shell.settimeout(timeout)
                self.shell.sendall(f'( {command}\n) </dev/null 2>&1; echo "{marker}"\n'.encode())
                buf = b''
                end = time.monotonic() + timeout
                while marker.encode() not in buf:
                    if time.monotonic() > end:
                        raise socket.timeout('no end marker')
                    d = self.shell.recv(65536)
                    if not d:
                        raise OSError('shell closed')
                    buf += d
                return buf.split(marker.encode())[0].decode(errors='replace')
            except OSError as e:
                if self.shell is not None:
                    self.shell.close()
                self.shell = None
                return f'__SH_ERROR__ {e}'

    def idle(self, seconds):
        """Sleep, but run ad-hoc guest commands dropped by the operator into <out>/cmd.txt (-> cmd.out)."""
        end = time.monotonic() + seconds
        while time.monotonic() < end:
            c = self.out / 'cmd.txt'
            if c.exists():
                cmd = c.read_text()
                c.unlink()
                (self.out / 'cmd.out').write_text(self.sh(cmd, 300))
            time.sleep(min(2, max(0, end - time.monotonic())))

    def phone_connect(self, port):
        """Start the guest-side bridge ttymxc3 <-> TCP 10.0.2.15:port (busybox nc) and return the host end
        of that UART as a stream socket. The receiver sees an ordinary TCP peer; closing = kill the bridge."""
        self.sh('kill $(cat /tmp/waa-vm/bridge.pid 2>/dev/null) 2>/dev/null; stty -F /dev/ttymxc3 raw -echo 115200; '
                'timeout -t 1 cat /dev/ttymxc3 > /dev/null 2>&1', 30)
        # Host end first: the receiver closes a socket that stays silent for 5 s (SO_RCVTIMEO), so the
        # phone must already be listening when nc connects and the VersionRequest goes out.
        s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        s.connect(str(self.out / 'phone.sock'))
        self.sh(f'(exec nc 10.0.2.15 {port} <>/dev/ttymxc3 >&0 2>/dev/null) & echo $! > /tmp/waa-vm/bridge.pid', 30)
        return s

    def phone_drop(self):
        self.sh('kill $(cat /tmp/waa-vm/bridge.pid 2>/dev/null) 2>/dev/null; rm -f /tmp/waa-vm/bridge.pid', 30)

    def wait_shell(self, timeout):
        end = time.monotonic() + timeout
        while time.monotonic() < end and self.alive():
            if self.sh('echo ok', 15).strip().endswith('ok'):
                return True
            time.sleep(3)
        return False

    def stop(self):
        if self.alive():
            self.sh('touch /tmp/waa-vm/stop', 10)
            try:
                self.proc.wait(timeout=60)
            except subprocess.TimeoutExpired:
                self.proc.terminate()
                try:
                    self.proc.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    self.proc.kill()
        self.log('qemu exit', self.proc.returncode)


def main():
    p = argparse.ArgumentParser()
    p.add_argument('--kernel', required=True)
    p.add_argument('--initrd', required=True)
    p.add_argument('--out', required=True)
    p.add_argument('--seconds', type=int, default=900)
    p.add_argument('--append', default='')
    p.add_argument('--scenario', default='scenarios:idle')
    p.add_argument('--smp', type=int, default=2)
    p.add_argument('--mem', type=int, default=1024)
    p.add_argument('--tcg', default='single')
    p.add_argument('--icount', default='')
    a = p.parse_args()
    Path(a.out).mkdir(parents=True, exist_ok=True)
    tap_up()
    vm = VM(a)
    vm.start()
    mod, func = a.scenario.split(':')
    sys.path.insert(0, str(Path(__file__).parent))
    deadline = time.monotonic() + a.seconds
    try:
        rc = getattr(importlib.import_module(mod), func)(vm, deadline)
    finally:
        vm.stop()
    sys.exit(rc or 0)


if __name__ == '__main__':
    main()
