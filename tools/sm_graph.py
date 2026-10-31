#!/usr/bin/env python3
"""Parse a JCI Service Manager config (sm.conf) and print services, dependencies and attributes."""
import re, sys, json

def parse(path):
    s = open(path, encoding='utf-8', errors='replace').read()
    s = re.sub(r'<!--.*?-->', '', s, flags=re.S)
    m = re.search(r'<services\b([^>]*)>', s)
    defaults = dict(re.findall(r'(\w+)="([^"]*)"', m.group(1))) if m else {}
    out = []
    for sm in re.finditer(r'<service\b([^>]*?)(/>|>(.*?)</service>)', s, flags=re.S):
        attrs = dict(re.findall(r'(\w+)="([^"]*)"', sm.group(1)))
        body = sm.group(3) or ''
        deps = [(d.group(1), d.group(2)) for d in re.finditer(r'<dependency\s+type="(\w+)"\s+value="([^"]*)"', body)]
        env = re.findall(r'<environ_var\s+env_name="([^"]*)"\s+env_value="([^"]*)"', body)
        eff = dict(defaults); eff.update(attrs)
        out.append({'name': attrs.get('name'), 'attrs': attrs, 'eff': eff, 'deps': deps, 'env': env})
    return defaults, out

if __name__ == '__main__':
    defaults, svcs = parse(sys.argv[1])
    if len(sys.argv) > 2 and sys.argv[2] == '--json':
        json.dump({'defaults': defaults, 'services': svcs}, sys.stdout, indent=1); sys.exit()
    print('defaults:', defaults)
    for v in svcs:
        a = v['eff']
        print(f"{v['name']:<26} auto={a.get('autorun'):<4} reset={a.get('reset_board'):<4} aff={a.get('affinity_mask')} "
              f"path={a.get('path','')} args={a.get('args','')!r}")
        for t, d in v['deps']:
            print(f"    dep[{t}] {d}")
