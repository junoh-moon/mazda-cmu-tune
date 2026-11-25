#!/usr/bin/env python3
"""The two patched Wi-Fi firmware images (item radio, patches/wl128x_fw.py) against the car's stock image, executed
(unicorn, Cortex-M3 Thumb) on the same inputs. The stock image is read from the private stock root at test time and
the images are made from it here exactly as the recipes do; nothing of either is kept. The fixture is ours: it lays
out a fabricated association (one station), an idle scheduler and fabricated queues, then calls the image's own
receive, enqueue, release and beacon routines by address (the research fixture normal_ps.py of 2026-11-25,
reduced to what these claims need).
  psi: a PM=1 data, null, QoS data and QoS null frame leave the station awake (stock: asleep); PM=0 and PS-Poll
       paths give byte-identical RAM to stock; a PM=1 frame changes nothing but the station's sleep state.
  tim: with the gate set (0x800, 0x1000, 0x1800) and a frame waiting, the beacon's traffic indication carries the
       station's bit for AIDs 1-8 in both DTIM phases (stock: empty); with the gate clear, byte-identical to stock.
Also: the address -> file offset of both patches from the image's load records, and the recipes' old bytes.
Usage: python3 tests/wl128x_fw_test.py <stock rootfs>   (unicorn: a user site package; a server test)
"""
import hashlib, os, sys
from struct import unpack_from
from unicorn import Uc, UcError, UC_ARCH_ARM, UC_MODE_MCLASS, UC_MODE_THUMB
from unicorn.arm_const import UC_ARM_REG_SP, UC_ARM_REG_LR, UC_ARM_REG_PC, UC_ARM_REG_R0, UC_ARM_REG_R1
from unicorn.arm_const import UC_CPU_ARM_CORTEX_M3
import unicorn.arm_const as A
REGS = [getattr(A, f'UC_ARM_REG_R{i}') for i in range(13)] + [A.UC_ARM_REG_SP]

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(REPO, 'patches'))
import wl128x_fw as fw  # noqa: E402

STOCK = open(os.path.join(sys.argv[1], 'lib/firmware/ti-connectivity/wl128x-fw-4-sr.bin'), 'rb').read()
passed = failed = 0


def check(name, cond, detail=''):
    global passed, failed
    print(('ok   ' if cond else 'FAIL ') + name + ('' if cond else f' {detail}'), flush=True)
    passed, failed = passed + bool(cond), failed + (not cond)


def image(name):
    b = bytearray(STOCK)
    for off, old, new in fw.IMAGES[name][0]:
        assert b[off:off + len(old) // 2] == bytes.fromhex(old)
        b[off:off + len(new) // 2] = bytes.fromhex(new)
    return bytes(b)


def offset_of(blob, address):
    pos = 4
    for _ in range(int.from_bytes(blob[:4], 'big')):
        base, size = unpack_from('>II', blob, pos)
        if base <= address < base + size:
            return pos + 8 + address - base
        pos += 8 + size
    return None


check('the stock image is the pinned one', hashlib.md5(STOCK).hexdigest() == fw.STOCK_MD5)
for name, addr in (('tim', 0x19318), ('psi', 0xde5c)):
    off, old, new = fw.IMAGES[name][0][0]
    check(f'{name}: address {addr:#x} is file offset {off:#x} by the load records, holding the recipe\'s old bytes',
          offset_of(STOCK, addr) == off and STOCK[off:off + len(old) // 2] == bytes.fromhex(old))
    check(f'{name}: the image has the pinned md5', hashlib.md5(image(name)).hexdigest() == fw.IMAGES[name][1])

# ---- the fixture
AP, PS, TABLE = 0x20007ec8, 0x20007b28, 0x20003618
SLOT, HOST_LINK = 3, 1
PEER = PS + 16 + SLOT * 16
MASK = 1 << SLOT
LISTP, BLOCK, CMD, RX, STATUS, TX, DESC, TXBLOCK = range(0x20013000, 0x20013800, 0x100)
BCN = 0x200064dc
IE = BLOCK + 4 + 36
STOP = 0x30000000


class Case:
    def __init__(self, blob, aid=1, delivery=(), sp=0):
        self.regs = []                        # (routine, r0-r12 sp lr) at the end of every routine called
        m = self.m = Uc(UC_ARCH_ARM, UC_MODE_THUMB | UC_MODE_MCLASS)
        m.ctl_set_cpu_model(UC_CPU_ARM_CORTEX_M3)
        for base, size in [(0, 0x50000), (0x20000000, 0x20000), (STOP, 0x10000), (0x80304000, 0x2000),
                           (0x80000000, 0x1000)]:
            m.mem_map(base, size)
        pos = 4
        for _ in range(int.from_bytes(blob[:4], 'big')):
            base, size = unpack_from('>II', blob, pos)
            pos += 8
            if base < 0x50000 or base == 0x20000000:
                m.mem_write(base, blob[pos:pos + size])
            pos += size
        for src, dst in [(0x42914, 0x2000a164), (0x42924, 0x2000a16c)]:   # initialized constants of add-peer
            m.mem_write(dst, bytes(m.mem_read(src, 5)))
        for a, n in [(PS, 0xac), (AP, 0x84), (TABLE, 13 * 126)]:
            m.mem_write(a, bytes(n))
        self.put(0x2000991c, 0, 4)          # the gate word: clear
        self.put(0x20009b14, 0)
        self.put(0x2000a094, STATUS, 4)
        for flid, hlid in [(SLOT, HOST_LINK), (10, 2)]:
            self.put(TABLE + 126 * flid, 1)
            self.put(TABLE + 126 * flid + 0x6a, hlid)
        self.put(TABLE + 126 * SLOT + 0x6b, aid)
        self.put(TABLE + 126 * 10 + 0x39, PS + 0xa0, 4)
        self.put(0x200087b6, 10)
        for tid in range(8):
            self.put(0x20007035 + 3 * (8 * 10 + tid), 0xff)
        for ac in delivery:                   # U-APSD: the access categories the phone negotiated
            self.put(CMD + 8 + ac, 1)
        self.put(CMD + 0x11, sp)
        self.call(0xe71e, SLOT, CMD)          # the station joins (add-peer)
        self.put(AP + 0x2a, 100, 2)
        self.put(AP + 0x36, 1)
        self.put(AP + 0x44, LISTP, 4)
        self.put(LISTP, 1)
        self.put(LISTP + 3, SLOT)
        self.put(0x2000a290, TX, 4)
        self.put(0x2000a298, 4, 4)
        self.put(TX + 1, SLOT)
        self.put(TX + 0xc, DESC, 4)
        self.put(DESC + 4, TXBLOCK, 4)
        self.put(DESC + 0x18, 1, 4)
        self.put(0x20001670, 0x80304ef0, 4)  # an idle queue-head register for the fixture's dispatch table

    def put(self, addr, value, size=1):
        self.m.mem_write(addr, value.to_bytes(size, 'little'))

    def val(self, addr, size=1):
        return int.from_bytes(self.m.mem_read(addr, size), 'little')

    def call(self, a, x=0, y=0):
        m = self.m
        for reg, value in [(UC_ARM_REG_SP, STOP + 0x8000), (UC_ARM_REG_LR, STOP | 1), (UC_ARM_REG_R0, x),
                           (UC_ARM_REG_R1, y)]:
            m.reg_write(reg, value)
        try:
            m.emu_start(a | 1, STOP, count=200000)
        except UcError as err:
            raise RuntimeError(f'entry {a:x}, stopped at {m.reg_read(UC_ARM_REG_PC):x}') from err
        assert m.reg_read(UC_ARM_REG_PC) == STOP
        self.regs.append((a, tuple(m.reg_read(r) for r in REGS)))
        return m.reg_read(UC_ARM_REG_R0)

    def receive(self, fc, pm, tid=0):      # a frame from the station: the receive path, then its status update
        self.put(RX + 6, 3)
        self.put(RX + 0x13, SLOT)
        self.put(RX + 0x14, fc)
        self.put(RX + 0x15, 0x10 * pm)
        self.put(RX + 0x2c, tid, 2)
        self.call(0xddf0, RX)
        self.call(0xe436, SLOT, RX + 0x14)

    def enqueue(self, tid=0):              # a frame for the station
        self.put(TX + 0x3e, tid)
        self.call(0xe1d8, TX)

    def beacon(self, prior=bytes([5, 4, 0, 1, 0, 0])):   # the beacon update: its traffic indication element
        frame = bytes([0x80]) + bytes(35) + prior
        self.m.mem_write(BLOCK + 4, frame)
        self.put(BCN, BLOCK + 4, 4)
        self.put(BCN + 4, len(frame), 2)
        self.call(0x1929c, BCN)
        return bytes(self.m.mem_read(IE, 2 + self.val(IE + 1)))

    def prepare(self, tid=0):              # the release of one frame: its More Data and end-of-service-period bits
        self.put(TX + 0x3e, tid)
        self.put(TXBLOCK + 4, 0x88)
        self.put(TXBLOCK + 5, 2)
        self.put(TXBLOCK + 4 + 24, tid, 2)
        self.call(0xdff8, TX, 5)
        return (self.val(TXBLOCK + 5) >> 5) & 1, (self.val(TXBLOCK + 28) >> 4) & 1

    def asleep(self):                      # the station's sleep bit, the host-visible map bit, "awake" in the PS map
        return self.val(PEER + 4) & 1, self.val(STATUS + 0x2c, 4) >> HOST_LINK & 1, bool(self.val(PS, 4) & MASK)

    def ram(self):
        # the compared window: all data RAM, 0x20000000-0x2001ffff (the fixture's association, queues, frames and
        # beacon live there). Not compared: the image itself (0x0-0x4ffff: the patch bytes differ by design), the
        # fixture's stack (0x30000000: dead after each return; the registers at the end are compared instead) and
        # the peripheral windows (0x80304000, 0x80000000: idle registers the fixture never reads back).
        return bytes(self.m.mem_read(0x20000000, 0x20000))

    def same(self, other, but=(), pm_r0=False):
        """RAM equal but the addresses in but, and the registers at the end of every routine equal; with pm_r0,
        r0 after the receive routine may differ (psi returns the value stock returns for PM=1, see RECV_R0 below)"""
        d = [0x20000000 + i for i, (x, y) in enumerate(zip(self.ram(), other.ram())) if x != y]
        mask = lambda regs: [(a, r[1:] if pm_r0 and a == 0xddf0 else r) for a, r in regs]
        return d == list(but) and mask(self.regs) == mask(other.regs)


def bl_callers(blob, target):
    """every Thumb-2 BL/B.W in the code record whose target is target, as code addresses"""
    code, out = blob[0xc:0xc + 0x2f43c], []
    for a in range(0, len(code) - 4, 2):
        h1, h2 = int.from_bytes(code[a:a + 2], 'little'), int.from_bytes(code[a + 2:a + 4], 'little')
        if h1 & 0xf800 == 0xf000 and h2 & 0x9000 == 0x9000:
            s_ = h1 >> 10 & 1
            off = s_ << 24 | (1 - (h2 >> 13 & 1 ^ s_)) << 23 | (1 - (h2 >> 11 & 1 ^ s_)) << 22 | \
                (h1 & 0x3ff) << 12 | (h2 & 0x7ff) << 1
            if a + 4 + off - (s_ << 25) == target:
                out.append(a)
    return out


STOCK_IMG, PSI, TIM = STOCK, image('psi'), image('tim')

# ---- psi: a PM=1 frame is received as the stock image receives a PM=0 frame
# The receive routine's return value is the one register that differs: psi returns what stock returns for a PM=1
# frame (it leaves by the PM=1 exit's flag). It is dead: the routine has one caller in the whole image, no pointer
# to it exists, and the caller's next instruction loads r0 from memory (a 16-bit LDRH into r0), never reading it.
callers = bl_callers(STOCK, 0xddf0)
nxt = int.from_bytes(STOCK[0xc + callers[0] + 4:0xc + callers[0] + 6], 'little') if len(callers) == 1 else 0
check('the receive routine: one caller, no pointer to it, and the caller overwrites r0 at once (its return is unused)',
      len(callers) == 1 and nxt >> 11 == 0b10001 and nxt & 7 == 0 and nxt >> 3 & 7 != 0 and
      all(STOCK.find((0xddf0 | t).to_bytes(4, 'little')) < 0 for t in (0, 1)), [hex(c) for c in callers])
RECV_R0 = []
for blob, pm in ((STOCK_IMG, 0), (STOCK_IMG, 1), (PSI, 1), (PSI, 0)):
    c = Case(blob); c.receive(0x08, pm); RECV_R0.append(c.regs[0][1][0])
check('the receive routine returns for psi PM=1 what stock returns for PM=1; PM=0 the same in both',
      RECV_R0[2] == RECV_R0[1] and RECV_R0[3] == RECV_R0[0], RECV_R0)
# "the same" below: all data RAM byte for byte and the registers at the end of every routine called (Case.same),
# but r0 after the receive routine where the frame had PM=1 (dead, checked above)
REJECTED = bytearray(STOCK)   # the four bytes at 0xde62 that clear only the sleep bit: kept as a negative case
REJECTED[0xde6e:0xde72] = bytes.fromhex('00bf00bf')
for fc, kind in ((0x08, 'data'), (0x48, 'null'), (0x88, 'QoS data'), (0xc8, 'QoS null')):
    s0, p1, s1, r1 = Case(STOCK_IMG), Case(PSI), Case(STOCK_IMG), Case(bytes(REJECTED))
    s0.receive(fc, 0); p1.receive(fc, 1); s1.receive(fc, 1); r1.receive(fc, 1)
    for c in (s0, p1, s1, r1):
        c.enqueue(); c.enqueue()
    check(f'psi: {kind} PM=1: the same as stock after the same frame with PM=0, but the frame\'s own PM byte',
          p1.same(s0, [RX + 0x15], pm_r0=True))
    ts0, tp1 = s0.beacon(), p1.beacon()
    check(f'psi: {kind} PM=1: the station keeps its awake-map bit, the TIM as stock PM=0\'s',
          p1.asleep() == s0.asleep() == (0, 0, True) and tp1 == ts0, (p1.asleep(), tp1.hex()))
    check(f'psi: {kind}: stock PM=1 puts it to sleep (map bit off, its bit in the TIM)',
          s1.asleep() == (1, 1, False) and s1.beacon()[-1] == 2, (s1.asleep(), s1.beacon().hex()))
    r0 = Case(STOCK_IMG); r0.receive(fc, 0); r0.enqueue(); r0.enqueue()
    rdiff = [0x20000000 + i for i, (x, y) in enumerate(zip(r0.ram(), r1.ram())) if x != y]
    check(f'psi negative ({kind}): the 4 bytes at 0xde62: sleep bit 0 and no host report, yet the awake-map bit '
          'cleared and the sleep-entry counters (PS+0xa0, +0xa1) still stepped as stock PM=1 steps them; nothing '
          'else: neither served as awake nor announced in the TIM, worse than stock',
          rdiff == [PS, PS + 0xa0, PS + 0xa1, RX + 0x15] and
          r1.val(PS + 0xa0, 2) == s1.val(PS + 0xa0, 2) != r0.val(PS + 0xa0, 2) and
          r1.asleep() == (0, 0, False) and r1.beacon()[-1] == 0, [hex(x) for x in rdiff])
    s, p = Case(STOCK_IMG), Case(PSI)
    for c in (s, p):
        c.enqueue(); c.receive(fc, 0)
    check(f'psi: {kind} PM=0: the same as stock', p.same(s))
# any received frame with PM=1, management frames too (association and re-association request, probe, action,
# authentication, disassociation, deauthentication): stock puts the station to sleep, psi receives it as PM=0
mg = []
for fc in (0x00, 0x20, 0x40, 0xb0, 0xd0, 0xa0, 0xc0):
    s1, s0, p = Case(STOCK_IMG), Case(STOCK_IMG), Case(PSI)
    s1.receive(fc, 1); s0.receive(fc, 0); p.receive(fc, 1)
    for c in (s1, s0, p):
        c.enqueue()
    mg.append((s1.asleep() == (1, 1, False), p.same(s0, [RX + 0x15], pm_r0=True), p.asleep() == (0, 0, True),
               p.beacon() == s0.beacon()))
check('psi: a management frame with PM=1 (7 kinds): stock puts the station to sleep; psi: the same as stock PM=0 '
      '(awake-map bit kept, the TIM as stock PM=0\'s)', all(all(x) for x in mg), mg)
# a station already asleep (the state stock enters on PM=1, put into the psi machine as it is): the wake-up by a
# PM=0 frame is the stock one, byte for byte. Under psi no received frame can bring a station into that state
# (all frame kinds above), so this is the only way it could be asleep: an earlier boot never carries over.
for fc, kind in ((0x08, 'data'), (0xc8, 'QoS null')):
    s, p = Case(STOCK_IMG), Case(PSI)
    s.receive(0x48, 1); s.enqueue(); s.enqueue()
    p.m.mem_write(0x20000000, s.ram())
    s.regs, p.regs = [], []
    for c in (s, p):
        c.receive(fc, 0)
    check(f'psi: a station already asleep wakes on a PM=0 {kind} exactly as with stock', p.same(s) and s.asleep() == (0, 0, True))
# PS-Poll and U-APSD trigger under psi: the station is awake in both images (psi cannot put it to sleep), so these
# show only that both images do the same in a case without power save: no service period, nothing pending.
for name, delivery in (('legacy', ()), ('all ACs delivery-enabled', (0, 1, 2, 3))):
    s, p = Case(STOCK_IMG, delivery=delivery, sp=1), Case(PSI, delivery=delivery, sp=1)
    s.receive(0x48, 0); p.receive(0x48, 1)    # stock: awake by PM=0; psi: the same by PM=1
    for c in (s, p):
        for _ in range(3):
            c.enqueue()
    s.receive(0xc8, 0); p.receive(0xc8, 1)     # a QoS null: under psi with PM=1, what would be a U-APSD trigger
    outs = [[c.prepare() for _ in range(4)] for c in (s, p)]
    check(f'psi ({name}): a QoS null with PM=1 from an awake station: no service period opened, nothing pending, '
          'the same as stock\'s PM=0 (but that frame\'s PM byte)',
          outs[0] == outs[1] and p.val(PEER + 12) == 0 and p.val(PEER + 6) == 0 and p.same(s, [RX + 0x15], pm_r0=True), outs)
    s2, p2 = Case(STOCK_IMG, delivery=delivery, sp=1), Case(PSI, delivery=delivery, sp=1)
    for c in (s2, p2):
        c.enqueue()
        c.receive(0xa4, 1)
    a, b = [c.prepare() for c in (s2, p2)]
    check(f'psi ({name}): a PS-Poll from an awake station: the same as stock, nothing pending', p2.same(s2) and a == b
          and p2.val(PEER + 6) == 0)
# the reference psi cannot reach: stock's legacy service, a station asleep by PM=1 with two frames held, two PS-Polls
r = Case(STOCK_IMG)
r.receive(0x48, 1); r.enqueue(); r.enqueue()
seq = [r.val(PEER + 6)]
for _ in range(2):
    r.receive(0xa4, 1)
    seq.append(r.prepare()); seq.append(r.val(PEER + 6))
check('stock reference: asleep with two held, PS-Poll -> (MD 1, EOSP 1), pending 1, PS-Poll -> (0, 1), pending 0 '
      '(the power-save service psi never enters)', seq == [2, (1, 1), 1, (0, 1), 0], seq)
for seq2, kind in (([(0xa4, 1)], 'PS-Poll from an awake station'),
                   ([(0x48, 0), (0xa4, 1), (0x08, 0)], 'PS-Poll between PM=0 frames')):
    s, p = Case(STOCK_IMG), Case(PSI)
    for c in (s, p):
        c.enqueue()
        for fc, pm in seq2:
            c.receive(fc, pm)
    check(f'psi: {kind}: the same as stock', p.same(s) and s.beacon() == p.beacon())

# ---- tim
same_clear, bit_set, stock_empty = True, True, True
for aid in range(1, 9):
    for gate in (0, 0x800, 0x1000, 0x1800):
        for dtim_elapsed in (0, 102400):
            out, machines = [], []
            for blob in (STOCK_IMG, TIM):
                c = Case(blob, aid)
                c.receive(0x08, 1)
                c.enqueue()
                c.put(0x20007035 + 3 * 8 * 10, 2)
                c.put(AP + 0x36, 2)
                c.put(0x2000991c, gate, 4)
                c.put(AP + 0x38, dtim_elapsed, 4)
                t = c.beacon()
                bm = t[5:] if len(t) > 5 else b''
                has = len(t) > 5 and (aid // 8 - (t[4] & 0xfe)) >= 0 and \
                    (aid // 8 - (t[4] & 0xfe)) < len(bm) and bm[aid // 8 - (t[4] & 0xfe)] >> (aid % 8) & 1
                out.append((t, bool(has)))
                machines.append(c)
            (st, sh), (tt, th) = out
            if gate == 0:
                same_clear &= st == tt and machines[0].same(machines[1])
            else:
                bit_set &= th
                stock_empty &= not sh
check('tim: gate clear: the same as stock: the traffic indication, all data RAM and the registers (AIDs 1-8, both DTIM phases)', same_clear)
check('tim: gate set (0x800, 0x1000, 0x1800), a frame waiting: the station\'s bit is in it (AIDs 1-8, both phases)', bit_set)
check('tim: the same with the stock image: the bit is missing (what tim changes)', stock_empty)

print(f'{passed} passed, {failed} failed')
sys.exit(1 if failed else 0)
