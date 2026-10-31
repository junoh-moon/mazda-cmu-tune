#!/usr/bin/env python3
"""Make a dependency-only copy of an sm.conf for the VM: every non-external service runs a stub
that stays alive, so the original SM binary resolves the original graph (names, autorun,
dependencies, affinity, retry, reset_board kept) without the CMU hardware.

Changes per non-external <service> start tag: type -> "process", path -> /cmutune/stub.sh,
args -> the service name, ready_flag removed (the stub creates it instead, see stub.sh).
External PID-file services are listed in <out>.externals for the guest init to fake.
This is a test fixture for SM dependency semantics only; it says nothing about service behavior.
Usage: stubify.py <in sm.conf> <out sm.conf>
"""
import re, sys

src, dst = sys.argv[1:3]
text = open(src, encoding='utf-8').read()
masked = re.sub(r'<!--.*?-->', lambda m: re.sub(r'[^\n]', ' ', m.group(0)), text, flags=re.S)
out, pos, externals, flags = [], 0, [], []
for m in re.finditer(r'<service\b[^>]*?/?>', masked):
    tag = text[m.start():m.end()]
    name = re.search(r'\sname="([^"]*)"', tag).group(1)
    if re.search(r'\sexternal="(?i:true|yes)"', tag):
        externals.append(re.search(r'\spid_file="([^"]*)"', tag).group(1))
        continue
    rf = re.search(r'\sready_flag="([^"]*)"', tag)
    if rf:
        flags.append(f'{name} {rf.group(1)}')
    new = re.sub(r'\sready_flag="[^"]*"', '', tag)
    new = re.sub(r'\stype="[^"]*"', ' type="process"', new, count=1)
    new = re.sub(r'\spath="[^"]*"', ' path="/cmutune/stub.sh"', new, count=1) if ' path="' in new else \
        new.replace(f' name="{name}"', f' name="{name}" path="/cmutune/stub.sh"', 1)
    new = re.sub(r'\sargs="[^"]*"', f' args="{name}"', new, count=1) if ' args="' in new else \
        new.replace(' path="/cmutune/stub.sh"', f' path="/cmutune/stub.sh" args="{name}"', 1)
    out.append(text[pos:m.start()]); out.append(new); pos = m.end()
out.append(text[pos:])
open(dst, 'w', encoding='utf-8').write(''.join(out))
open(dst + '.externals', 'w').write('\n'.join(externals) + '\n')
print(f'{dst}: externals={len(externals)} ready_flags_removed={len(flags)}')
