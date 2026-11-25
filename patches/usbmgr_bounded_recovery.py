#!/usr/bin/env python3
"""Bounded root-hub recovery in /jci/usbmgr/svcjciusbmgr.so (the optional "usbquiet" item).

Stock: every ping of the USB manager (about every 1.1 s) counts down a root hub that has no hub
under it; at zero it asks the connection health manager to recover that root hub, which unbinds
it, waits three cycles and binds it again; then the countdown starts over, for ever. This car's
second bus (usb2) has nothing on it, so the stock manager unbinds and binds it every 5.5 s for as
long as the unit runs: about 670 times an hour, 74 % of the kept kernel log and 56 % of the flash
error log of the 2026-11-24 drive.

Patched (the owner's rule, 2026-11-25: "try a few times at the start, then stop"; a replaced unit
must behave normally; nothing is remembered across boots), inside CUsbMgrUSBLogicalDeviceHubRoot::Ping:
- a root hub other than bus 1 without a hub gets the stock recovery three times (3 is the stock
  hub's own attempts constant, the second counter every root hub already carries and stock
  refills without ever reading it);
- when its countdown runs out a fourth time the manager writes one line in place of the stock
  "[%d] %s has inconsistent children, recovery is needed ..." (same level, tag and source line):
      "<root hub> still has no hub after 3 tries, recovery stopped ..."
  and leaves that root hub alone;
- a hub appearing under it (a healthy ping), ACC off (PingStop) and a new boot refill both
  counters: stock behaviour again. While recovery mode is off (USBSetRcvrMode) no attempt is
  counted, since stock would queue nothing either. Bus 1 (the sockets) is never counted.
The state is the two counters the root hub object already has; no file, no new storage.

The new code is patches/usbmgr_bounded_recovery.S, assembled into the function's own space (the
words it replaces); the healthy path's "is dirty" test jumps to its routine "dirty" (counters not
full -> stock's re-appeared line and refill); the four pc-relative literals of its log call are
rewritten; the stock format string is replaced in place (same length). rebuild() reproduces EDITS
from the .S with the m3 toolchain (tests/usbquiet_test.py checks it), and the same test runs the
real ping, recovery manager and unbind strategy of the stock and of the patched library side by
side under qemu-user. Design and proof: private/research/cmutune-improve-20261125/usb/fable.

Fail-closed: the input must be the pinned stock file, every place its old bytes, and the result
the pinned result. The old bytes stay in the recipe because REMOVE of an older stick that lost the
record rebuilds the stock file from the edited one (car/lib.sh bin_adopt reverses every row).
Usage: usbmgr_bounded_recovery.py <in svcjciusbmgr.so> <out svcjciusbmgr.so>
"""
import hashlib, os, struct, subprocess, sys, tempfile

EDITS = [  # (file offset = address, old bytes, new bytes); ascending, only bytes that change, at most 16 a row (car/lib.sh bin_edit)
    (0x9ec88, 'c6', 'd0'),
    (0x9ec8c, '8c204be294329fe503308fe003', '000050e38700001a90401be57c'),
    (0x9ec9a, 'a0e10210a0e1aa3401eb0030a0e1', '84e2c10200eb7c0084e2c90200eb'),
    (0x9ecaa, '53', '50'),
    (0x9ecac, '0030a0130130a003ff3003e2000053e3', '8000000afd38ffeb8734ffeb8c32d0e5'),
    (0x9ecbc, '24', '00'),
    (0x9ecbe, '000a06', '53e309'),
    (0x9ecc2, 'a0e39ee6feeb0030a0e100', '000a10001be50fd5ffeb01'),
    (0x9ecce, '53', '50'),
    (0x9ecd0, '0030a0030130a013ff3003e2', '0500000a940084e2bc0200eb'),
    (0x9ecde, '53', '50'),
    (0x9ece0, '1b', '07'),
    (0x9ece3, '0a90301be57c3083e20300a0e1c20200', '1a940084e2ae0200eb94301be50120a0'),
    (0x9ecf3, 'eb', 'e3'),
    (0x9ecf5, '30a0e10340a0e110001be5dbc7ffeb00', '2083e57c0084e26f0200eb210000ea05'),
    (0x9ed05, '30', '00'),
    (0x9ed07, 'e10320a0e11c329fe503308fe000308d', 'e38de6feeb000050e36700000a10001b'),
    (0x9ed18, 'b93fa0e30430', 'd5c7ffeb0c00'),
    (0x9ed20, '0c329f', 'a03094'),
    (0x9ed24, '03', '10'),
    (0x9ed26, '8fe008308d', '8de500329f'),
    (0x9ed2c, '0c408de51020', '03308fe00030'),
    (0x9ed34, '0600', 'b93f'),
    (0x9ed38, 'dc119f', '04308d'),
    (0x9ed3c, 'f4', 'f0'),
    (0x9ed44, '0320a0e1ec319fe503308fe0d2e6feeb', '08308de50500a0e3c8119fe5e0219fe5'),
    (0x9ed54, '90301be57c3083e2', '02208fe0dc319fe5'),
    (0x9ed5d, '00a0e19a0200', '308fe0cee6fe'),
    (0x9ed64, '0030a0e100', '520000ea02'),
    (0x9ed6a, '53e350', '50e124'),
    (0x9ed6f, '0a', '1a'),
    (0x9ed71, '301be50120a0e300', '0084e2a10200eba0'),
    (0x9ed7a, '83', '94'),
    (0x9ed7c, '90301be503', '020050e11f'),
    (0x9ed82, 'a0e10510a0e3', '001a400000ea'),
    (0x9edf4, '51', '81'),   # healthy path -> dirty
    (0x9edf8, '0030a0e1000053e32100000a', '90401be5882094e5d8ffffea'),
    (0x9ef30, 'c0', 'a4'),   # log call literals
    (0x9ef34, '70', '54'),
    (0x9ef38, 'd8', 'c4'),
    (0x9ef3c, 'd8', 'c8'),
    (0xf499c, '5b25645d202573206861732069', '2573207374696c6c2068617320'),   # the format string
    (0xf49aa, '636f6e73697374656e74206368696c64', '6f206875622061667465722025642074'),
    (0xf49bb, '656e2c207265636f766572792069', '6965732c207265636f7665727920'),
    (0xf49ca, '206e656564656420', '746f70706564202e'),
    (0xf49d4, '2e', '00'),
]
STOCK_MD5 = '413a2569b6528d11a00eb8773a60de80'   # NA 74.00.324A
NEW_MD5 = 'a698ff92d3643f2eb1a689d1a0bd3539'
STOP_FORMAT = b'%s still has no hub after %d tries, recovery stopped ...'

# rebuild(): where the .S goes and the stock entry points it calls (file offsets = addresses)
ORG, END = 0x9ec88, 0x9ed8c
SYMS = dict(PROC_GetInstance=0x6d0ac, PROC_GetUsbManager=0x6bed8, RD_IsEmpty=0x9f7d0, RD_Pop=0x9f7a8, RD_Init=0x9f6c0,
            RD_Size=0x9f800, DEV_ToStringShort=0x90c74, DEV_GetBus=0x9410c, LOG_Acceptable=0x58744, LOG_Write=0x588a0,
            EXIT=0x9eeb4, CONT=0x9ed8c, DIRTY_YES=0x9ee04, DIRTY_NO=0x9ee8c)
LITS = dict(func=(0x9ef30, 0xf4bd8), fmt=(0x9ef34, 0xf499c), tag=(0x9ef38, 0xf4320), file=(0x9ef3c, 0xf432c))
HEALTHY = 0x9edf4


def patch(data):
    if hashlib.md5(data).hexdigest() != STOCK_MD5:
        raise SystemExit('not the pinned stock svcjciusbmgr.so')
    out = bytearray(data)
    for off, old, new in EDITS:
        old, new = bytes.fromhex(old), bytes.fromhex(new)
        if data[off:off + len(old)] != old:
            raise SystemExit(f'expected {old.hex()} at {off:#x}')
        out[off:off + len(old)] = new
    if hashlib.md5(out).hexdigest() != NEW_MD5:
        raise SystemExit('result is not the pinned result')
    return bytes(out)


def rebuild(data, prefix):
    """The patched library made from the .S (prefix: the m3 toolchain's arm-...- tool prefix)."""
    if hashlib.md5(data).hexdigest() != STOCK_MD5:
        raise SystemExit('not the pinned stock svcjciusbmgr.so')
    src = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'usbmgr_bounded_recovery.S')
    with tempfile.TemporaryDirectory() as t:
        o, elf, bin_ = (os.path.join(t, n) for n in ('b.o', 'b.elf', 'b.bin'))
        subprocess.check_call([prefix + 'as', '-march=armv7-a', '-o', o, src])
        subprocess.check_call([prefix + 'ld', '-Ttext=%#x' % ORG, '-o', elf, o] + ['--defsym=%s=%#x' % kv for kv in SYMS.items()]
                              + ['--defsym=lit_%s=%#x' % (k, v[0]) for k, v in LITS.items()])
        subprocess.check_call([prefix + 'objcopy', '-O', 'binary', '-j', '.text', elf, bin_])
        nm = subprocess.run([prefix + 'nm', elf], capture_output=True, text=True, check=True).stdout
        code = open(bin_, 'rb').read()
    sym = {f[2]: int(f[0], 16) for f in (ln.split() for ln in nm.splitlines()) if len(f) == 3}
    if len(code) > END - ORG:
        raise SystemExit(f'code too long: {len(code)} > {END - ORG}')
    out = bytearray(data)
    out[ORG:ORG + len(code)] = code   # the rest of the stock words up to END is no longer reached
    for k, (lit, target) in LITS.items():   # pc-relative literals of the four "add rX, pc, rX"
        out[lit:lit + 4] = struct.pack('<I', (target - (sym['a_' + k] + 8)) & 0xffffffff)

    def br(link, at, to):
        return struct.pack('<I', (0xeb000000 if link else 0xea000000) | (((to - (at + 8)) >> 2) & 0xffffff))
    # healthy path: bl Size(&C); ldr r4,[fp,#-0x90]; ldr r2,[r4,#0x88]; b dirty (in place of the stock IsDirty test)
    out[HEALTHY:HEALTHY + 16] = (br(1, HEALTHY, SYMS['RD_Size']) + struct.pack('<2I', 0xe51b4090, 0xe5942088)
                                 + br(0, HEALTHY + 12, sym['dirty']))
    fmt = LITS['fmt'][1]
    old_len = data.index(b'\0', fmt) - fmt
    if len(STOP_FORMAT) > old_len:
        raise SystemExit('the stop line is longer than the stock format string')
    out[fmt:fmt + old_len + 1] = STOP_FORMAT + b'\0' * (old_len + 1 - len(STOP_FORMAT))
    return bytes(out)


if __name__ == '__main__':
    src, dst = sys.argv[1:3]
    open(dst, 'wb').write(patch(open(src, 'rb').read()))
    print('bounded root-hub recovery: three tries for a root hub without a hub (bus 1 untouched), then one line')
