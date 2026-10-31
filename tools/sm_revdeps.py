#!/usr/bin/env python3
"""Reverse dependencies (direct and transitive) for selected services in an sm.conf."""
import sys, os
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from sm_graph import parse

def main(conf, targets):
    _, svcs = parse(conf)
    rev = {}
    for v in svcs:
        for t, d in v['deps']:
            rev.setdefault(d, []).append(v['name'])
    eff = {v['name']: v['eff'] for v in svcs}
    for t in targets:
        direct = rev.get(t, [])
        seen, stack = set(), list(direct)
        while stack:
            n = stack.pop()
            if n in seen: continue
            seen.add(n); stack.extend(rev.get(n, []))
        a = eff.get(t, {})
        print(f"{t}: autorun={a.get('autorun')} reset_board={a.get('reset_board')}")
        print(f"   direct dependents: {direct}")
        print(f"   transitive ({len(seen)}): {sorted(seen)}")

if __name__ == '__main__':
    main(sys.argv[1], sys.argv[2:])
