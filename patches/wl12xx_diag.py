#!/usr/bin/env python3
"""The diagnostic copy of the car's Wi-Fi driver module (item radio), as a recipe the car runs.

The car's stock /lib/modules/3.0.35/kernel/drivers/net/wireless/wl12xx/wl12xx.ko is never shipped.
On the car, INSTALL produces the copy from the car's own file with car/lib.sh grow_edit, from:
  recipes/wl12xx-diag.grow   offsets, lengths, md5 pins and a few small byte edits (old bytes checked)
  recipes/wl12xx-diag.ours   our bytes only: the code of patches/wl12xx_diag.s (assembled with the
                             pinned toolchain) and our relocation records
The copy is the stock file, then a new .text (the stock .text followed by our code) and a new
.rel.text (the stock records but one, then ours) appended at its end; the section headers point at
the new two, six stock instructions branch to our code, and two instructions of .devinit.text
allocate 176 more bytes of driver-private memory for it. What our code adds (patches/wl12xx_diag.s):
  (a) testmode selectors 0xf0-0xf6 read one fixed firmware field each (gate word, device clock,
      last clear, arm, beacon failure streak, pre-filter input, local request) with CMD_READ_MEMORY;
  (b) host-timed frame residence, the oldest outstanding frame's age and completion outcomes, and
  (c) the power-save bitmap with a status serial and its time, in the read-only debugfs node
      ieee80211/<phy>/wl12xx/txdiag_v2, with a witness of the firmware image the driver cached;
  (d) one kernel line per successful add-peer command (what the phone negotiated).
The stock paths keep their state, calls and bus traffic (tests/wl12xx_diag_test.py runs both).
Later, not here: the corrected firmware image (the 8-byte comparator) and any comparison with it.

Usage: wl12xx_diag.py <stock wl12xx.ko> <our object (as -o)> <out dir>: writes wl12xx-diag.grow,
wl12xx-diag.ours and (for the tests, never shipped) wl12xx-diag.ko next to them.
"""
import hashlib, os, struct, sys

STOCK_MD5 = '9fa74b60bff1dc197cfa41c61da10bee'   # NA 74.00.324A wl12xx.ko (246528 bytes)
RESULT_MD5 = 'c6726d0f3d15de610e18e9c18721a765'   # the copy (pinned toolchain's assembler)
TAIL = 176                                        # bytes of driver-private memory our code uses
# (stock .text offset, the stock instruction there, our entry); each entry returns after it
HOOKS = [(0xa498, 0xe1a00004, 'peer_success'), (0xd65c, 0xe7845103, 'submit'), (0xcb9c, 0xe2858018, 'fold'),
         (0x3aac, 0xe287801c, 'stamp'), (0x1a1ac, 0xe3a04000, 'register_diag')]
RETURNS = {'stock_peer_return': 0xa49c, 'stock_submit_return': 0xd660, 'stock_fold_return': 0xcba0,
           'stock_stamp_return': 0x3ab0, 'stock_init_return': 0x1a1b0}
CALL_SITE = 0x1bc1c   # testmode's BL wl1271_cmd_interrogate: now BL fixed_row (its relocation removed)
# .devinit.text: the private size 3312 (mov rN,#0xcf0) of the allocation and of the clearing -> 3488
DEVINIT = [(0x1c, 0xe3a00ecf, 0xe3000da0), (0x3c, 0xe3a01ecf, 0xe3001da0)]
R_ARM_ABS32, R_ARM_CALL, R_ARM_JUMP24 = 2, 28, 29
U32 = struct.Struct('<I')


class Elf:
    """The few ELF32 (little-endian, relocatable) facts the plan needs."""
    def __init__(self, data):
        if data[:6] != b'\x7fELF\x01\x01':
            raise ValueError('not a little-endian ELF32 file')
        self.data = data
        self.shoff, = struct.unpack_from('<I', data, 0x20)
        self.shentsize, self.shnum, self.shstrndx = struct.unpack_from('<HHH', data, 0x2e)
        self.sh = [struct.unpack_from('<IIIIIIIIII', data, self.shoff + i * self.shentsize) for i in range(self.shnum)]
        names = self.sh[self.shstrndx]
        self.names = [self._str(names[4] + h[0]) for h in self.sh]

    def _str(self, at):
        return self.data[at:self.data.index(b'\0', at)].decode()

    def index(self, name):
        if self.names.count(name) != 1:
            raise ValueError(f'section {name}: {self.names.count(name)} found')
        return self.names.index(name)

    def section(self, name):
        h = self.sh[self.index(name)]
        return self.data[h[4]:h[4] + h[5]]

    def symbols(self):
        """[(name, value, shndx, type)] of .symtab, in index order"""
        sym = self.sh[self.index('.symtab')]
        strs = self.sh[sym[6]][4]
        out = []
        for at in range(sym[4], sym[4] + sym[5], 16):
            name, value, _, info, _, shndx = struct.unpack_from('<IIIBBH', self.data, at)
            out.append((self._str(strs + name), value, shndx, info & 15))
        return out

    def rels(self, name):
        d = self.section(name)
        return [struct.unpack_from('<II', d, i) for i in range(0, len(d), 8)]


def branch(src, dst, link=False):
    distance = dst - src - 8
    assert distance % 4 == 0 and -(1 << 25) <= distance < (1 << 25)
    return (0xeb000000 if link else 0xea000000) | ((distance >> 2) & 0xffffff)


def plan(stock, obj):
    """The recipe as operations: ('stock', off, n) / ('ours', off, n) / ('zero', n) appends, then
    ('put', out offset, old bytes, new bytes). Returns (ops, blob)."""
    if hashlib.md5(stock).hexdigest() != STOCK_MD5:
        raise ValueError('not the pinned stock wl12xx.ko')
    s, o = Elf(stock), Elf(obj)
    ti, ri, di = s.index('.text'), s.index('.rel.text'), s.index('.devinit.text')
    if s.sh[ri][7] != ti:
        raise ValueError('.rel.text does not relocate .text')
    text_off, text_len = s.sh[ti][4], s.sh[ti][5]
    rel_off, rel_len = s.sh[ri][4], s.sh[ri][5]
    stock_syms = s.symbols()
    by_name = {}
    for i, (name, _, _, _) in enumerate(stock_syms):
        if name and name not in by_name:
            by_name[name] = i
    text_sym = [i for i, (_, _, shndx, typ) in enumerate(stock_syms) if typ == 3 and shndx == ti]
    if len(text_sym) != 1:
        raise ValueError('no single section symbol for .text')
    code = bytearray(o.section('.text'))
    oti = o.index('.text')
    osyms = o.symbols()
    at = {name: text_len + value for name, value, shndx, _ in osyms if shndx == oti and name and not name.startswith('$')}
    rels = []
    for off, info in o.rels('.rel.text'):
        name, value, shndx, typ = osyms[info >> 8]
        kind = info & 255
        where = text_len + off
        if name in RETURNS:
            assert kind == R_ARM_JUMP24
            U32.pack_into(code, off, branch(where, RETURNS[name]))
        elif shndx == oti:   # our own code or data, by the section symbol: absolute, relocated by the loader
            assert kind == R_ARM_ABS32
            U32.pack_into(code, off, text_len + value + U32.unpack_from(code, off)[0])
            rels.append((where, text_sym[0] << 8 | kind))
        else:
            assert kind in (R_ARM_ABS32, R_ARM_CALL, R_ARM_JUMP24) and name in by_name, name
            rels.append((where, by_name[name] << 8 | kind))
    removed = [i for i, (off, _) in enumerate(s.rels('.rel.text')) if off == CALL_SITE]
    if len(removed) != 1 or s.rels('.rel.text')[removed[0]][1] != (by_name['wl1271_cmd_interrogate'] << 8 | R_ARM_CALL):
        raise ValueError('the testmode interrogate call is not where it should be')
    k = removed[0]
    blob = bytes(code) + b''.join(struct.pack('<II', a, b) for a, b in rels)
    ops = []
    size = len(stock)
    ops.append(('stock', 0, size))
    pad = -size % 8
    if pad:
        ops.append(('zero', pad))
    new_text = size + pad
    ops += [('stock', text_off, text_len), ('ours', 0, len(code))]
    end = new_text + text_len + len(code)
    pad = -end % 4
    if pad:
        ops.append(('zero', pad))
    new_rel = end + pad
    ops += [('stock', rel_off, k * 8), ('stock', rel_off + (k + 1) * 8, rel_len - (k + 1) * 8),
            ('ours', len(code), len(rels) * 8)]
    new_rel_len = rel_len - 8 + len(rels) * 8

    def put(off, old, new):
        ops.append(('put', off, U32.pack(old), U32.pack(new)))
    for i, (noff, nlen) in ((ti, (new_text, text_len + len(code))), (ri, (new_rel, new_rel_len))):
        h = s.shoff + i * s.shentsize
        put(h + 16, s.sh[i][4], noff)
        put(h + 20, s.sh[i][5], nlen)
    for off, old, entry in HOOKS:
        assert U32.unpack_from(stock, text_off + off)[0] == old
        put(new_text + off, old, branch(off, at[entry]))
    put(new_text + CALL_SITE, U32.unpack_from(stock, text_off + CALL_SITE)[0], branch(CALL_SITE, at['fixed_row'], True))
    for off, old, new in DEVINIT:
        put(s.sh[di][4] + off, old, new)
    return ops, blob


def apply(ops, stock, blob):
    out = bytearray()
    for op in ops:
        if op[0] == 'stock':
            out += stock[op[1]:op[1] + op[2]]
        elif op[0] == 'ours':
            out += blob[op[1]:op[1] + op[2]]
        elif op[0] == 'zero':
            out += bytes(op[1])
    for op in ops:
        if op[0] == 'put':
            _, off, old, new = op
            if out[off:off + len(old)] != old:
                raise ValueError(f'expected {old.hex()} at {off}')
            out[off:off + len(new)] = new
    return bytes(out)


def recipe(ops, stock, blob, result):
    lines = ['# item radio: the diagnostic wl12xx.ko from the car\'s stock module (car/lib.sh grow_edit;',
             '# patches/wl12xx_diag.py). Appends (stock <offset> <length> / ours <offset> <length> / zero <n>),',
             '# then edits of the result (put <offset> <old hex> <new hex>); our bytes are in wl12xx-diag.ours.',
             f'md5 {hashlib.md5(stock).hexdigest()} {hashlib.md5(result).hexdigest()}',
             f'size {len(stock)} {len(result)}',
             f'blob {hashlib.md5(blob).hexdigest()} {len(blob)}']
    for op in ops:
        if op[0] == 'put':
            lines.append(f'put {op[1]} {op[2].hex()} {op[3].hex()}')
        else:
            lines.append(' '.join(str(x) for x in op))
    return '\n'.join(lines) + '\n'


def build(stock, obj):
    ops, blob = plan(stock, obj)
    result = apply(ops, stock, blob)
    if RESULT_MD5 and hashlib.md5(result).hexdigest() != RESULT_MD5:
        raise ValueError(f'the copy is not the pinned result ({hashlib.md5(result).hexdigest()})')
    return ops, blob, result


if __name__ == '__main__':
    stock_path, obj_path, out = sys.argv[1:4]
    stock, obj = open(stock_path, 'rb').read(), open(obj_path, 'rb').read()
    ops, blob, result = build(stock, obj)
    os.makedirs(out, exist_ok=True)
    with open(os.path.join(out, 'wl12xx-diag.grow'), 'w') as f:
        f.write(recipe(ops, stock, blob, result))
    with open(os.path.join(out, 'wl12xx-diag.ours'), 'wb') as f:
        f.write(blob)
    with open(os.path.join(out, 'wl12xx-diag.ko'), 'wb') as f:
        f.write(result)
    print('wl12xx-diag', len(result), 'bytes, md5', hashlib.md5(result).hexdigest(), '; ours', len(blob), 'bytes')
