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

EDITS = [  # (file offset = address, old bytes, new bytes); ascending, at most 16 bytes each (car/lib.sh bin_edit)
    (0x9ec88, 'c60200eb8c204be294329fe503308fe0', 'd00200eb000050e38700001a90401be5'),
    (0x9ec98, '0300a0e10210a0e1aa3401eb0030a0e1', '7c0084e2c10200eb7c0084e2c90200eb'),
    (0x9ecaa, '53e30030a0130130a003ff3003e20000', '50e38000000afd38ffeb8734ffeb8c32'),
    (0x9ecba, '53e32400000a0600a0e39ee6feeb0030', 'd0e5000053e30900000a10001be50fd5'),
    (0x9ecca, 'a0e1000053e30030a0030130a013ff30', 'ffeb010050e30500000a940084e2bc02'),
    (0x9ecda, '03e2000053e31b00000a90301be57c30', '00eb000050e30700001a940084e2ae02'),
    (0x9ecea, '83e20300a0e1c20200eb0030a0e10340', '00eb94301be50120a0e3002083e57c00'),
    (0x9ecfa, 'a0e110001be5dbc7ffeb0030a0e10320', '84e26f0200eb210000ea0500a0e38de6'),
    (0x9ed0a, 'a0e11c329fe503308fe000308de5b93f', 'feeb000050e36700000a10001be5d5c7'),
    (0x9ed1a, 'a0e304308de50c329fe503308fe00830', 'ffeb0c008de5a03094e510308de50032'),
    (0x9ed2a, '8de50c408de510208de50600a0e3dc11', '9fe503308fe000308de5b93fa0e30430'),
    (0x9ed3a, '9fe5f4', '8de5f0'),
    (0x9ed44, '0320a0e1ec319fe503308fe0d2e6feeb', '08308de50500a0e3c8119fe5e0219fe5'),
    (0x9ed54, '90301be57c3083e20300a0e19a0200', '02208fe0dc319fe503308fe0cee6fe'),
    (0x9ed64, '0030a0e1000053e35000000a94301be5', '520000ea020050e12400001a940084e2'),
    (0x9ed74, '0120a0e3002083e590301be50300a0e1', 'a10200eba02094e5020050e11f00001a'),
    (0x9ed84, '0510a0e3', '400000ea'),
    (0x9edf4, '510200eb0030a0e1000053e32100000a', '810200eb90401be5882094e5d8ffffea'),   # healthy path -> dirty
    (0x9ef30, 'c05e0500705c0500d8550500d8', 'a45e0500545c0500c4550500c8'),               # log call literals
    (0xf499c, '5b25645d2025732068617320696e636f', '2573207374696c6c20686173206e6f20'),   # the format string
    (0xf49ac, '6e73697374656e74206368696c647265', '68756220616674657220256420747269'),
    (0xf49bc, '6e2c207265636f76657279206973206e', '65732c207265636f766572792073746f'),
    (0xf49cc, '6565646564202e2e2e', '70706564202e2e2e00'),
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
