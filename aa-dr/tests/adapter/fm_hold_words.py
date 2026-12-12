#!/usr/bin/env python3
"""Checks of the FM hold word table (src/adapter/fm_hold.h, validation/FM_HOLD_2026-12-12.md).

  static             the table's shape; no word where the wireless shim or AA DR itself looks or writes
  offsets            print the word offsets (arguments of tests/adapter/aa_install_probe.c)
  file BLM           the table applied to the stock library FILE gives the copy the scenes were proven on
  memory STATE OUT   the probe's WORD rows equal the table's patched (applied) or stock (stock) words

The table is read from the product header, the shim's fingerprint from waa/shim, AA DR's own code
patches from src/adapter/v74_install.cpp: a change in any of them is seen here.
"""
import hashlib
import re
import struct
import sys
from pathlib import Path

AA_DR = Path(__file__).resolve().parents[2]
TREE = AA_DR.parent
# The library the 20 words were proven on (private/research/fm-switch-fix-20261211/fable, runs 6 and 7):
# stock NA 74.00.324A blmjciaapa.so and its copy with the words written at the same file offsets.
STOCK_MD5 = "486628ae7b5be7c80527968a0b85ae38"
PATCHED_MD5 = "7daeacb26bc093447ca87dd50ed89f55"
# The level-6 debug log block the three routines replace, and the three call sites outside it.
BLOCK = range(0xa7280, 0xa72f0, 4)
CALL_SITES = {0xa738c, 0xa751c, 0xab860}


def table():
    text = (AA_DR / "src/adapter/fm_hold.h").read_text()
    rows = [tuple(int(v, 16) for v in m.groups()) for m in
            re.finditer(r"^\s*\{0x([0-9a-f]+),0x([0-9a-f]{8}),0x([0-9a-f]{8})\},", text, re.M)]
    assert len(rows) == 20, f"expected the 20 proven words, found {len(rows)}"
    return rows


def shim_pins():
    """The 15 words the wireless shim compares in memory before it enables its recovery."""
    shim = (TREE / "waa/shim/waa_shim.c").read_text()
    names = dict((m[1], int(m[2], 16)) for m in
                 re.finditer(r"\b(WAA_BLM_\w+) = (0x[0-9a-f]+)", (TREE / "waa/shim/waa_abi.h").read_text()))
    block = re.search(r"g_rx_pins\[\] = \{(.*?)\};", shim, re.S)
    assert block, "waa_shim.c: g_rx_pins not found"
    pins = [names[m[1]] if m[1] in names else int(m[1], 16)
            for m in re.finditer(r"\{(\w+), 0x[0-9a-f]{8}\}", block[1])]
    assert len(pins) == 15, f"expected the shim's 15 fingerprint words, found {len(pins)}"
    return pins


def own_code():
    """BLM code AA DR itself checks (16 bytes each) and, except the last, patches (8 bytes)."""
    text = (AA_DR / "src/adapter/v74_install.cpp").read_text()
    request = re.search(r"\bkRequest = (0x[0-9a-f]+)", text)
    others = re.search(r"const uintptr_t offsets\[\]=\{(0x[0-9a-f]+),(0x[0-9a-f]+),(0x[0-9a-f]+)\};", text)
    status = re.search(r"segment\(blm,blm\+(0x[0-9a-f]+),16,PROT_READ\|PROT_EXEC\)", text)
    assert request and others and status, "v74_install.cpp: AA DR's BLM code offsets not found"
    return [int(v, 16) for v in (request[1], *others.groups(), status[1])]


def static():
    rows = table()
    offsets = [r[0] for r in rows]
    assert offsets == sorted(set(offsets)) and not any(o & 3 for o in offsets), "offsets: ascending, unique, aligned"
    assert all(stock != patched for _, stock, patched in rows), "a row that changes nothing"
    assert set(offsets) - set(BLOCK) == CALL_SITES, "only the three call sites lie outside the debug log block"
    assert offsets[0] == BLOCK[0], "the block's first word must become the branch over it"
    pins = shim_pins()
    assert not set(offsets) & set(pins), "an FM hold word is one of the wireless shim's fingerprint words"
    own = own_code()
    assert 0xc7460 in own, "AA DR's position hook moved: review this check"
    for entry in own:
        assert not set(offsets) & set(range(entry, entry + 16, 4)), f"an FM hold word is inside AA DR's code at {entry:#x}"
    print(f"PASS FM hold table: 20 words, {len(offsets) - 3} in the debug log block {BLOCK[0]:#x}..{BLOCK[-1] + 4:#x}, "
          f"none of the shim's {len(pins)} fingerprint words, none in AA DR's {len(own)} code places")


def file(path):
    data = bytearray(Path(path).read_bytes())
    assert hashlib.md5(data).hexdigest() == STOCK_MD5, "not the stock NA 74.00.324A blmjciaapa.so"
    for offset, stock, patched in table():
        assert struct.unpack_from("<I", data, offset)[0] == stock, f"stock word at {offset:#x}"
        struct.pack_into("<I", data, offset, patched)
    got = hashlib.md5(data).hexdigest()
    assert got == PATCHED_MD5, f"the table gives {got}, the proven copy is {PATCHED_MD5}"
    print(f"PASS FM hold table applied to the stock file: md5 {got} (the copy the scenes ran on)")


def memory(state, out):
    seen = dict((int(m[1], 16), int(m[2], 16)) for m in
                re.finditer(r"^WORD ([0-9a-f]+) ([0-9a-f]{8})$", Path(out).read_text(), re.M))
    want = dict((offset, patched if state == "applied" else stock) for offset, stock, patched in table())
    assert state in ("applied", "stock") and seen == want, (
        f"words in memory are not {state}: " +
        " ".join(f"{o:#x}={seen.get(o, -1):08x}(want {w:08x})" for o, w in want.items() if seen.get(o) != w))
    print(f"PASS FM hold words in the loaded BLM: 20 {state}")


if __name__ == "__main__":
    mode, args = (sys.argv[1] if len(sys.argv) > 1 else ""), sys.argv[2:]
    if mode == "static" and not args:
        static()
    elif mode == "offsets" and not args:
        print(" ".join(f"{r[0]:x}" for r in table()))
    elif mode == "file" and len(args) == 1:
        file(args[0])
    elif mode == "memory" and len(args) == 2:
        memory(*args)
    else:
        sys.exit(__doc__)
