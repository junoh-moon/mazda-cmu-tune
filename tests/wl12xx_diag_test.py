#!/usr/bin/env python3
"""The diagnostic wl12xx.ko (item radio, patches/wl12xx_diag.py) against the car's stock module, at test
time only (nothing of either is kept): the ELF the kernel loader sees, then the stock and the copy's
own routines executed side by side on ARM (unicorn) with the same inputs:
  - TX id allocation, TX completion over 16 mixed results with the 32-bit counter wrapping: the same
    stock private data, skbs, calls and bus traffic (one 264-byte read, one 4-byte write);
  - the read-only node: registration (its file operations), one complete 132-byte record per open,
    host residence across the jiffies wrap, the oldest outstanding id's age, short buffer and fault
    keep the interval, the next read starts a new one; the cached-image witness (0x10f stock image);
  - the eleven fixed-field selectors and the request (CMD_READ_MEMORY, address, width) in the driver's
    own buffer, the reply's value kept; ACX ids outside the diagnostic range as stock; a role or
    image that is not admitted is refused before any bus access;
  - add-peer: all 256 WME/mask/max-SP/result cases build the same command bytes as stock; only a
    successful command reports HLID, AID, the four AC bytes, max SP and WME.
Stand-ins: kernel functions (stubs that return 0) and the SDIO bus (two function pointers). The
firmware's own reply to CMD_READ_MEMORY is not executed here (its layout: value at payload+8).
Usage: python3 tests/wl12xx_diag_test.py <stock rootfs>   (after tools/build_package.py --arm-cc)
"""
import hashlib, os, struct, sys
from unicorn import Uc, UC_ARCH_ARM, UC_MODE_ARM, UC_HOOK_CODE
from unicorn.arm_const import (UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3, UC_ARM_REG_R4,
                               UC_ARM_REG_R5, UC_ARM_REG_R6, UC_ARM_REG_R7, UC_ARM_REG_R8, UC_ARM_REG_SP,
                               UC_ARM_REG_LR, UC_ARM_REG_PC)

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(REPO, 'patches'))
import wl12xx_diag as wd  # noqa: E402

ROOTFS = sys.argv[1]
STOCK = os.path.join(ROOTFS, 'lib/modules/3.0.35/kernel/drivers/net/wireless/wl12xx/wl12xx.ko')
FW = os.path.join(ROOTFS, 'lib/firmware/ti-connectivity/wl128x-fw-4-sr.bin')
ORACLE = os.path.join(REPO, 'out/cmutune-oracle')
COPY, OBJ = os.path.join(ORACLE, 'wl12xx-diag.ko'), os.path.join(ORACLE, 'wl12xx_diag.o')
COMPARATOR = bytes.fromhex('09a90e8058b902e0')   # the later comparator's 8 bytes (ours), for the witness
passed = failed = 0


def check(name, cond, detail=''):
    global passed, failed
    if cond:
        passed += 1
        print('ok  ', name)
    else:
        failed += 1
        print('FAIL', name, detail)


def put(u, a, v, n=4):
    u.mem_write(a, (v % 2 ** (8 * n)).to_bytes(n, 'little'))


def get(u, a, n=4):
    return int.from_bytes(u.mem_read(a, n), 'little')


stock_b, copy_b, obj_b = (open(p, 'rb').read() for p in (STOCK, COPY, OBJ))
check('inputs: the pinned stock module and the pinned copy',
      hashlib.md5(stock_b).hexdigest() == wd.STOCK_MD5 and hashlib.md5(copy_b).hexdigest() == wd.RESULT_MD5)
S, C, O = wd.Elf(stock_b), wd.Elf(copy_b), wd.Elf(obj_b)
TEXT_LEN = S.sh[S.index('.text')][5]
LOC = {n: TEXT_LEN + v for n, v, sh, _ in O.symbols() if sh == O.index('.text') and n and not n.startswith('$')}

# ---- the ELF the kernel loader sees
def modinfo(e):
    return [x for x in e.section('.modinfo').split(b'\0') if x]
check('ELF: same .modinfo (vermagic 3.0.35 SMP preempt mod_unload ARMv7, name, depends)',
      modinfo(S) == modinfo(C) and any(x.startswith(b'vermagic=3.0.35 SMP preempt mod_unload ARMv7') for x in modinfo(C)))
check('ELF: same symbol table (no new undefined symbol for the loader to resolve)', S.symbols() == C.symbols())
check('ELF: every section but .text and .rel.text has its stock header',
      all(S.sh[i] == C.sh[i] for i in range(S.shnum) if S.names[i] not in ('.text', '.rel.text')))
ti, ri = C.index('.text'), C.index('.rel.text')
check('ELF: .text = stock .text + our code, .rel.text inside the file',
      C.section('.text')[:TEXT_LEN] != S.section('.text') and len(C.section('.text')) == TEXT_LEN + len(O.section('.text')) and
      C.sh[ri][4] + C.sh[ri][5] <= len(copy_b))
rels = C.rels('.rel.text')
nsym = len(C.symbols())
check('ELF: every relocation inside .text, a known symbol, a type the 3.0 ARM loader handles',
      all(off + 4 <= C.sh[ti][5] and 0 < info >> 8 < nsym and info & 255 in (2, 28, 29) for off, info in rels))
check('ELF: the testmode interrogate call has no relocation left (the loader cannot redirect it)',
      wd.CALL_SITE not in [off for off, _ in rels] and wd.CALL_SITE in [off for off, _ in S.rels('.rel.text')])
diff = [i for i in range(len(stock_b)) if stock_b[i] != copy_b[i]]
check('ELF: in the stock bytes, only section headers and two .devinit instructions changed',
      len(diff) <= 16 + 8 and all(S.shoff <= i < S.shoff + S.shnum * 40 or
                                    S.sh[S.index('.devinit.text')][4] <= i < S.sh[S.index('.devinit.text')][4] + 0x40 for i in diff))


# ---- side by side
def machine(e, stub_base, size):
    """the module's .text with its relocations applied; undefined symbols at stub addresses"""
    t = bytearray(e.section('.text'))
    syms = e.symbols()
    entries, stubs = {}, {}
    for off, info in e.rels('.rel.text'):
        name, value, shndx, _ = syms[info >> 8]
        addr = value if shndx == e.index('.text') else stub_base + (info >> 8) * 16
        entries[name] = addr
        if shndx == 0:
            stubs[addr] = name
        kind = info & 255
        if kind in (28, 29):
            op = struct.unpack_from('<I', t, off)[0]   # REL: the addend in place, in words
            addend = ((op & 0xffffff) ^ 0x800000) - 0x800000
            struct.pack_into('<I', t, off, (op & 0xff000000) | ((addend + (addr - off) // 4) & 0xffffff))
        elif kind == 2:
            struct.pack_into('<I', t, off, (addr + struct.unpack_from('<I', t, off)[0]) & 0xffffffff)
    u = Uc(UC_ARCH_ARM, UC_MODE_ARM)
    u.mem_map(0, size)
    u.mem_write(0, bytes(t))
    return u, entries, stubs


W = 0x500000; R = W + 0x2000; SK = W + 0x10000; H = W + 0x4000
USER = W + 0x5000; POS = W + 0x6000; FIL = W + 0x7000; IO = 0x300000; DONE = 0x310000


def tx_run(e, ours):
    u, entries, stubs = machine(e, 0x200000, 0x400000)
    u.mem_map(W, 0x40000)
    data = [[0, 1, 3, 8, 9, 4, 2, 5, 6, 7, 0, 3, 0, 0, 0, 0],
            [0x40000000, 0x40000001, 0x40000002, 0x40000003, 0xffffffff, 0, 0, 1, 3, 4, 100, 200, 45, 2, 5, 11]]
    first = 0xfffffff3; last = (first + 16) & 0xffffffff
    bus, calls, ok_read, steps = [], [], [True], [0]
    reg = u.reg_write
    rd = u.reg_read
    complete_during_copy = False
    copy_pc = None
    isolated_fold = False

    def hook(u, pc, size, _):
        nonlocal complete_during_copy, copy_pc
        if (isolated_fold or copy_pc is not None) and pc == wd.RETURNS['stock_fold_return']:
            u.emu_stop()
            return
        if ours and LOC['fold'] <= pc < LOC['submit']:
            steps[0] += 1
        n = stubs.get(pc)
        if pc == 0xc424:
            n = 'free_tx_id'
        if not n and pc not in (IO, IO + 4):
            return
        if pc == IO:
            assert rd(UC_ARM_REG_R3) == 264
            put(u, R, last)
            for i, (status, val) in enumerate(zip(*data)):
                u.mem_write(R + 8 + 16 * ((first + i) & 15), struct.pack('<BBHIIBBBB', i, status, 50, val, 0x22222222, 0, i, 9, 0))
            bus.append('read264')
        elif pc == IO + 4:
            assert rd(UC_ARM_REG_R3) == 4 and get(u, rd(UC_ARM_REG_R2)) == last
            bus.append('ack4')
        elif n == '__gnu_mcount_nc':
            reg(UC_ARM_REG_SP, rd(UC_ARM_REG_SP) + 4)
        elif n == 'simple_read_from_buffer':
            if complete_during_copy:
                assert calls[-1] == 'mutex_unlock'
                complete_during_copy = False
                copy_pc = pc
                u.emu_stop()
                return
            calls.append(n)
            a, c, o, b = (rd(x) for x in (UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3))
            size = get(u, rd(UC_ARM_REG_SP))
            assert size in (132, 1672, 1740) and c >= size and get(u, o) == 0
            if ok_read[0]:
                u.mem_write(a, bytes(u.mem_read(b, size)))
                put(u, o, size)
            reg(UC_ARM_REG_R0, size if ok_read[0] else 0xfffffff2)
            reg(UC_ARM_REG_PC, rd(UC_ARM_REG_LR))
            return
        elif n == 'debugfs_create_file':
            assert bytes(u.mem_read(rd(UC_ARM_REG_R0), 10)) == b'txdiag_v2\0'
            assert (rd(UC_ARM_REG_R1), rd(UC_ARM_REG_R2), rd(UC_ARM_REG_R3)) == (0o400, H, W)
            assert get(u, rd(UC_ARM_REG_SP)) == LOC['ops']
            calls.append(n)
        elif n in ('wl1271_rate_to_idx', 'skb_pull', 'skb_queue_tail', 'queue_work', 'free_tx_id', 'mutex_lock', 'mutex_unlock'):
            calls.append(n)
        else:
            raise AssertionError((hex(pc), n))
        if n != '__gnu_mcount_nc':
            reg(UC_ARM_REG_R0, 0)
        reg(UC_ARM_REG_PC, rd(UC_ARM_REG_LR))
    u.hook_add(UC_HOOK_CODE, hook)

    def call(begin, *args, end=DONE):
        nonlocal copy_pc
        reg(UC_ARM_REG_SP, W + 0x3f000)
        reg(UC_ARM_REG_LR, DONE)
        for k, v in zip((UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3), args):
            reg(k, v)
        u.emu_start(begin, end, count=50000)
        if copy_pc is not None:
            # Run the actual completion fold between unlock and copy return.
            context = u.context_save()
            result = R + 512
            u.mem_write(result, struct.pack('<BBHIIBBBB', 2, 0, 27, 53, 0, 0, 3, 1, 0))
            for key, value in ((UC_ARM_REG_R3, result - 8), (UC_ARM_REG_R4, W), (UC_ARM_REG_R5, SK + 2 * 0x200)):
                reg(key, value)
            reg(UC_ARM_REG_SP, W + 0x3e000)
            u.emu_start(LOC['fold'], DONE, count=200)
            assert rd(UC_ARM_REG_PC) == wd.RETURNS['stock_fold_return']
            u.context_restore(context)
            pc, copy_pc = copy_pc, None
            u.emu_start(pc, end, count=50000)
        assert rd(UC_ARM_REG_PC) == end, (hex(begin), hex(rd(UC_ARM_REG_PC)))
        return rd(UC_ARM_REG_R0)
    put(u, W + 0x354, R); put(u, W + 0x108, H); put(u, W + 0x344, H + 0x80)
    put(u, W + 0x10, H + 0x90); put(u, H + 0x90, IO); put(u, H + 0x94, IO + 4); put(u, W + 0x118, first)
    # AP station_hlid_map at vif+28 (stock .text+0x3aac). The TX descriptor
    # starts at skb->data until skb_pull(16); .text+0xd894 writes its HLID.
    vif = H + 0x400
    put(u, vif + 28, 8)
    if ours:
        reg(UC_ARM_REG_R4, W); reg(UC_ARM_REG_R7, vif)
        call(0x3aac, end=0x3ab0)
    for i in range(16):
        sk = SK + i * 0x200
        put(u, sk + 0x50, 64)
        put(u, sk + 0xa8, sk + 0x100)
        put(u, sk + 0x100 + 14, 3, 1)
        if i == 2:
            put(u, sk + 24, 4)  # IEEE80211_TX_CTL_NO_ACK
        if ours:   # the allocation hook stamps each id's jiffies (wrapping)
            put(u, entries['jiffies'], (0xfffffff0 + i) & 0xffffffff)
            for k, v in ((UC_ARM_REG_R3, 106 + i), (UC_ARM_REG_R4, W), (UC_ARM_REG_R5, sk), (UC_ARM_REG_R7, i)):
                reg(k, v)
            call(0xd65c, end=0xd660)
            assert get(u, W + (106 + i) * 4) == sk
        put(u, W + (106 + i) * 4, sk); put(u, sk + 0x30, H + 256)
    if ours:
        put(u, entries['jiffies'], 12)
    assert call(0xc974, W) == 0 and get(u, W + 0x118) == last and bus == ['read264', 'ack4']
    observed = (bytes(u.mem_read(W, 3312)), bytes(u.mem_read(SK, 8192)), list(bus), list(calls))
    if not ours:
        return observed, None
    out = {}
    out['ops'] = get(u, LOC['ops'] + 8) == LOC['reader'] and get(u, LOC['ops'] + 44) == entries['wl1271_open_file_generic']
    reg(UC_ARM_REG_R5, W); reg(UC_ARM_REG_R6, H)
    call(0x1a1ac, end=0x1a1b0)
    out['register'] = calls[-1] == 'debugfs_create_file' and rd(UC_ARM_REG_R4) == 0
    reg(UC_ARM_REG_R4, W); reg(UC_ARM_REG_R7, vif); put(u, entries['jiffies'], 115)
    put(u, W + 0xc68, 8)
    call(0x3aac, end=0x3ab0)
    put(u, entries['jiffies'], 118)
    call(0x3aac, end=0x3ab0)  # identical map, newer observation just before radio silence
    put(u, entries['jiffies'], 119)
    put(u, FIL + 128, W); put(u, W + 0xc68, 4)

    # A larger read of the same node carries a 32-bin host history along with
    # the same rotating interval. Old binaries still request the WTR2 prefix.
    def read(size=132):
        return call(LOC['reader'], FIL, USER, size, POS)
    out['short'] = read(131) == 0xffffffa6
    ok_read[0] = False
    complete_during_copy = True
    calls.clear()
    out['fault'] = read() == 0xfffffff2
    out['fault_calls'] = calls.copy()
    calls.clear()
    ok_read[0] = True
    out['once'] = read() == 132 and read() == 0
    out['read_calls'] = calls.copy()
    words = struct.unpack('<33I', u.mem_read(USER, 132))
    out['words'] = words
    put(u, POS, 0)
    out['next'] = read() == 132
    out['w2'] = struct.unpack('<33I', u.mem_read(USER, 132))
    # the witness: the pinned stock single-role image cached (role 1, its length, its bytes)
    fw = open(FW, 'rb').read()
    u.mem_map(0x700000, 0x100000)
    u.mem_write(0x700000, fw)
    put(u, W + 0x30, 1); put(u, W + 0xb4, 0x700000); put(u, W + 0xb8, len(fw))
    put(u, POS, 0); read()
    out['witness_stock'] = struct.unpack('<I', u.mem_read(USER + 12, 4))[0]
    u.mem_write(0x700000 + 0x19324, COMPARATOR)
    put(u, POS, 0); read()
    out['witness_cmp'] = struct.unpack('<I', u.mem_read(USER + 12, 4))[0]
    put(u, POS, 0)
    out['history_len'] = read(1672)
    out['history'] = bytes(u.mem_read(USER + 132, 1540))
    bins = list(struct.iter_unpack('<12I', out['history'][4:]))
    # The 16 results at tick 12 include retry exhaustion at retry 11.
    # The unacknowledged frame at tick 119 must not count as a good exchange.
    out['fold_bin'] = bins[0][:4]
    out['ps_bin'] = bins[1][:8]
    out['exceptions'] = bins[0][8:]
    out['steps'] = steps[0]

    # As in the stock completion loop above, feed real result records to
    # fold. Boot 68cd2c30, stall 140545, -28 ms shows one status 3/10 tick.
    # One vs nine records at that tick are synthetic alternatives.
    def complete(tick, count, status=3, attempts=10, ident=1):
        put(u, entries['jiffies'], tick)
        for _ in range(count):
            u.mem_write(R + 512, struct.pack('<BBHIIBBBB', ident, status, 27, 53, 0, 0, attempts, 1, 0))
            reg(UC_ARM_REG_R4, W)
            reg(UC_ARM_REG_R5, SK + ident * 0x200)
            call(LOC['fold'], 0, 0, 0, R + 504, end=wd.RETURNS['stock_fold_return'])

    isolated_fold = True  # stop even when the loader cached the entire stock completion block
    complete(128, 5)
    reg(UC_ARM_REG_R4, W); reg(UC_ARM_REG_R7, vif)
    put(u, W + 0xc68, 8)
    call(0x3aac, end=0x3ab0)
    complete(128, 4)   # the same run across a status snapshot
    for t in (145, 146, 147, 148):
        complete(t, 4)
    complete(150, 9)   # the later tick wins a tie, even with a full detail list
    complete(192, 6)
    complete(192, 1, 0, 0)
    complete(192, 4)
    complete(193, 8)
    complete(193, 3, ident=2)   # NO_ACK, never a peer result
    complete(193, 1, 3, 7)
    complete(193, 1)
    complete(255, 6)
    complete(256, 7)
    complete(256, 1, 4, 0)
    complete(256, 3)
    complete(320, 1)
    put(u, POS, 0)
    ok_read[0] = False
    assert read(1672) == 0xfffffff2
    complete(320, 8)   # an old-reader fault must not change the pending run
    ok_read[0] = True
    out['run_len'] = read(1740)
    out['run_raw'] = bytes(u.mem_read(USER + 1672, 68))
    out['run_ps'] = get(u, USER + 136 + 2 * 48 + 24)
    put(u, POS, 0)
    out['next_len'] = read(1740)
    out['later'] = struct.unpack('<32H', u.mem_read(USER + 1676, 64))
    out['before_short'] = bytes(u.mem_read(USER + 132, 1540))
    put(u, POS, 0)
    out['old_len'] = read(1739)
    out['old_ps'] = get(u, USER + 136 + 2 * 48 + 24)
    out['short_history'] = bytes(u.mem_read(USER + 132, 1540))
    complete(393, 256)   # synthetic counter saturation, not a claimed traffic rate
    put(u, POS, 0)
    read(1740)
    out['saturated'] = struct.unpack('<32H', u.mem_read(USER + 1676, 64))[6]
    complete(320 + 2048, 1)
    put(u, POS, 0)
    read(1740)
    out['reused'] = struct.unpack('<32H', u.mem_read(USER + 1676, 64))[5]
    return observed, out


stock_obs, _ = tx_run(S, False)
copy_obs, r = tx_run(C, True)
check('TX path: the same stock private data, skbs, calls and bus traffic (264-byte read, 4-byte ACK), wrapped',
      stock_obs == copy_obs)
check('node: read-only file registered with our reader and the stock open; stock init still succeeds', r['ops'] and r['register'])
check('node: copy to userspace runs outside the mutex, with a second lock only after success',
      r['fault_calls'] == ['mutex_lock', 'mutex_unlock', 'simple_read_from_buffer']
      and r['read_calls'] == ['mutex_lock', 'mutex_unlock', 'simple_read_from_buffer', 'mutex_lock', 'mutex_unlock'],
      (r['fault_calls'], r['read_calls']))
check('node: extended read includes the 20-second stall history',
      r['history_len'] == 1672 and r['history'][:4] == b'WSH1', r['history_len'])
check('node: WSR1 peak run of consecutive same-tick 3/10 peer results and its tick',
      r['run_len'] == r['next_len'] == 1740 and r['run_raw'][:4] == b'WSR1' and
      struct.unpack('<32H', r['run_raw'][4:])[:6] == (0, 0, 9*256+22, 8*256+1, 7*256, 256) and
      r['later'][5] == 9*256 and r['reused'] == 256 and r['saturated'] == 255*256+9,
      (r['run_len'], r['run_raw'].hex(), r['saturated']))
check('node: PS and short legacy reads are unchanged by run counts',
      r['old_len'] == 1672 and r['old_ps'] == r['run_ps'] == 1 and r['short_history'] == r['before_short'])
legacy_bin = struct.unpack_from('<12I', r['short_history'], 4 + 2*48)
check('node: 3/10 returns keep the WSH1 maximum, peer status and first four detail ticks',
      legacy_bin == (3, 0, 0, 0x030a0316, 4, 128, 1, 144, 0x030a0300, 0x030a0311, 0x030a0312, 0x030a0313),
      legacy_bin)
check('history: exact good ticks, exhausted retries, peer PS and oldest outstanding across wrap',
      r['fold_bin'] == (1, 1 << 12, 0, (3 << 24) | (11 << 16) | (3 << 8) | 12)
      and r['ps_bin'] == (2, 0, 0, 0, 3, 118, 1, 134), (r['fold_bin'], r['ps_bin']))
check('history: failures and retried successes at one tick keep its worst in one detail slot',
      r['exceptions'] == ((3 << 24) | (11 << 16) | (3 << 8) | 12, 0, 0, 0), r['exceptions'])
w = r['words']
check('node: short buffer -EMSGSIZE, fault -EFAULT (interval kept), one record per open', r['short'] and r['fault'] and r['once'])
check('node: header: magic, power-save bitmap, now, features (no witness without a cached image), serial, its time',
      w[:8] == (int.from_bytes(b'WTR2', 'little'), 4, 119, 15, 3, 118, 0, 16), w[:8])
check('node: host residence across the jiffies wrap (sum, max) and the oldest outstanding id age',
      w[24:29] == (sum(range(13, 29)), 0, 28, 0, 135), w[24:29])
check('node: completion buckets, value sum, max/invalid/ACKs', list(w[14:24]) == [[0, 1, 3, 8, 9, 4, 2, 5, 6, 7, 0, 3, 0, 0, 0, 0].count(i) for i in range(9)] + [1]
      and w[10:14] == (0x40000003, 1, 120, 8 + 3 * 256), w[10:24])
check('node: TX completion during a faulting copy is in the next interval', r['next'] and
      r['w2'][6:14] == (1, 1, 53, 0, 53, 0, 3, 3 << 8) and
      r['w2'][14:24] == (1,) + (0,) * 9 and r['w2'][29:32] == (27, 0, 27), r['w2'])
check('node: bits 2 and 3 advertise hold and power-save eligibility, with stock (0x10f) or comparator (0x20f) witness',
      r['witness_stock'] == 0x10f and r['witness_cmp'] == 0x20f, (hex(r['witness_stock']), hex(r['witness_cmp'])))
print(f'     (completion fold: {r["steps"]} instruction visits for 16 records)')


# ---- fixed fields: the testmode interrogate call site
def field_machine(e):
    u, entries, stubs = machine(e, 0x50000, 0x100000)
    u.mem_write(0x80030, struct.pack('<I', 1))
    fw = open(FW, 'rb').read()
    u.mem_write(0x800b4, struct.pack('<II', 0xb0000, len(fw)))
    u.mem_write(0xb0000 + 0x19324, fw[0x19324:0x1932c])
    return u, entries


def go(u, start, end):
    u.emu_start(start, end, count=10000)
    assert u.reg_read(UC_ARM_REG_PC) == end, hex(u.reg_read(UC_ARM_REG_PC))


def field(u, sel, stop, routes=()):
    for k, v in ((UC_ARM_REG_SP, 0x98000), (UC_ARM_REG_R5, 0x80000), (UC_ARM_REG_R8, sel), (UC_ARM_REG_R6, 0x90000)):
        u.reg_write(k, v)
    u.mem_write(0x90000, b'\xa5' * 576)
    if routes:
        def route(u, pc, size, _):
            if pc in routes:
                u.emu_stop()
        h = u.hook_add(UC_HOOK_CODE, route)
        try:
            u.emu_start(0x1bc0c, stop, count=10000)
        finally:
            u.hook_del(h)
    else:
        go(u, 0x1bc0c, stop)
    return tuple(u.reg_read(x) for x in (UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3))


su, se = field_machine(S)
cu, ce = field_machine(C)
INTERROGATE, SEND = 0x91a0, 0x7830
check('fields: an ordinary ACX id (7) reaches the stock interrogate exactly as stock', field(su, 7, INTERROGATE) == field(cu, 7, INTERROGATE))
def routed_to(u, selector, target):
    registers = field(u, selector, 0x1bc20, (INTERROGATE, SEND))
    return u.reg_read(UC_ARM_REG_PC) == target, registers


for lo, hi in ((0x48, 0xef), (0xfb, 0xff)):
    check(f'fields: ordinary ACX ids {lo:#04x}..{hi:#04x} follow stock',
          all((copy := routed_to(cu, sel, INTERROGATE))[0] and copy == routed_to(su, sel, INTERROGATE)
              for sel in range(lo, hi + 1)))

FIELDS = [0x2000991c, 0x80305560, 0x200079a0, 0x20009d14, 0x20007f4c, 0x20007980, 0x20009904]
good = True
for i, addr in enumerate(FIELDS):
    n = 1 if i == 4 else 4
    good &= field(su, 0xf0 + i, INTERROGATE)[1] == 0xf0 + i   # stock: just another id
    good &= field(cu, 0xf0 + i, SEND) == (0x80000, 10, 0x90000, 12)
    good &= get(cu, cu.reg_read(UC_ARM_REG_SP)) == 16
    good &= bytes(cu.mem_read(0x90004, 8)) == struct.pack('<II', addr, n) and bytes(cu.mem_read(0x9000c, 564)) == bytes(564)
    cu.mem_write(0x90000, b'\x0a\0\x01\0' + struct.pack('<II', addr, n) + (42).to_bytes(n, 'little'))
    cu.reg_write(UC_ARM_REG_R0, 0)
    go(cu, cu.reg_read(UC_ARM_REG_LR), 0x1bc20)
    good &= cu.reg_read(UC_ARM_REG_R0) == 0 and bytes(cu.mem_read(0x9000c, 564)) == b'*' + bytes(563)
check('fields: 0xf0-0xf6 send CMD_READ_MEMORY (10, 12 bytes) for the seven pinned addresses/widths; the value comes back', good)
for sel, addr in ((0xf7, 0xde5c), (0xf8, 0x19318)):
    reached, args = routed_to(cu, sel, SEND)
    check(f'fields: selector {sel:#04x} reads the first code word at {addr:#06x}',
          reached and args == (0x80000, 10, 0x90000, 12)
          and bytes(cu.mem_read(0x90004, 8)) == struct.pack('<II', addr, 4)
          and get(cu, cu.reg_read(UC_ARM_REG_SP)) == 16)

# Stock wl128x-fw-4-sr.bin 0x25cd0, 0x25dec: all eight AP slots fit through byte 63.
# Command 10 at 0x1cf38 returns address + length + data, plus the command header.
reached, args = routed_to(cu, 0xf9, SEND)
check('fields: 0xf9 reads just 64 bytes of AP failure state, 12-byte request, 76-byte response',
      reached and args == (0x80000, 10, 0x90000, 12)
      and bytes(cu.mem_read(0x90004, 572)) == struct.pack('<II', 0x20009104, 64) + bytes(564)
      and get(cu, cu.reg_read(UC_ARM_REG_SP)) == 76)


# AP firmware 7.3.10.0.142, 0xe71e/0xdd10 (registration), 0xddf0/0xde6c (eligibility).
# The command always returns a fixed range, regardless of any bytes from the caller.
reached, args = routed_to(cu, 0xfa, SEND)
check('fields: 0xfa reads only the 24-byte AP power-save masks, 12-byte request, 36-byte response',
      reached and args == (0x80000, 10, 0x90000, 12)
      and bytes(cu.mem_read(0x90004, 572)) == struct.pack('<II', 0x20007b28, 24) + bytes(564)
      and get(cu, cu.reg_read(UC_ARM_REG_SP)) == 36)


def refused_before_bus():
    def stop(u, pc, size, _):
        if pc == SEND:
            raise AssertionError('reached the mailbox')
    h = cu.hook_add(UC_HOOK_CODE, stop)
    try:
        return all(field(cu, sel, 0x1bc20, (INTERROGATE,))[0] == 0xffffffa1 for sel in (0xf0, 0xf9, 0xfa))
    finally:
        cu.hook_del(h)


cu.mem_write(0x80030, struct.pack('<I', 2))
check('fields: pinned image can be read with two started interfaces',
      routed_to(cu, 0xf0, SEND)[0])
put(cu, 0x80030, 1)
cu.mem_write(0xb0000 + 0x19324, b'x' * 8)
image = refused_before_bus()
cu.mem_write(0xb0000 + 0x19324, COMPARATOR)
check('fields: unknown content refused before any bus access; the comparator image admitted',
      image and field(cu, 0xf0, SEND)[1] == 10)
put(cu, 0x800b8, os.path.getsize(FW) - 4)
check('fields: wrong firmware length refused before any bus access', refused_before_bus())

# ---- add-peer
same = reported = True
for wme in (0, 1):
    for mask in range(16):
        for sp in range(4):
            for ok in (False, True):
                built = []
                for u, ent in ((su, se), (cu, ce)):
                    arg, sta = 0x90000, 0x91000
                    u.mem_write(arg, bytes(24)); u.mem_write(sta + 14, bytes([7, 0])); u.mem_write(sta + 0x26, bytes([wme, mask, sp]))
                    for k, v in ((UC_ARM_REG_SP, 0x98000), (UC_ARM_REG_R4, arg), (UC_ARM_REG_R5, sta), (UC_ARM_REG_R8, 3),
                                 (UC_ARM_REG_R3, 0), (UC_ARM_REG_R0, 0)):
                        u.reg_write(k, v)
                    go(u, 0xa3b8, 0xa410)
                    expected = bytes(wme * ((mask >> i) & 1) for i in (3, 2, 1, 0))
                    same &= bytes(u.mem_read(arg + 12, 4)) == expected
                    built.append(bytes(u.mem_read(arg, 24)))
                    u.reg_write(UC_ARM_REG_R5, 0 if ok else 0xfffffffb)
                    if u is cu and ok:
                        go(u, 0xa498, ent['printk'])
                        reported &= tuple(u.reg_read(x) for x in (UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3)) == (3, 7, int.from_bytes(expected, 'little'))
                        reported &= struct.unpack('<II', u.mem_read(u.reg_read(UC_ARM_REG_SP), 8)) == (sp, wme)
                        reported &= u.mem_read(u.reg_read(UC_ARM_REG_R0), 9) == b'waa_peer '
                        go(u, u.reg_read(UC_ARM_REG_LR), 0xa49c)
                    else:
                        go(u, 0xa498, 0xa49c)
                    same &= u.reg_read(UC_ARM_REG_R0) == arg and u.reg_read(UC_ARM_REG_SP) == 0x98000
                same &= built[0] == built[1]
check('add-peer: 256 cases build the same command bytes as stock', same)
check('add-peer: a successful command reports HLID, AID, the four AC bytes, max SP and WME (nothing on failure)', reported)

print(f'{passed} passed, {failed} failed')
sys.exit(1 if failed else 0)
