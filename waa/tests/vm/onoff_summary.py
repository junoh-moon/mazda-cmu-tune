#!/usr/bin/env python3
"""Summarise on/off evidence snapshots (ev-<tag>.txt of onoff.py runs) into comparable rows.
Usage: onoff_summary.py <run dir>[:<tag>] ...   (default tag u600)
Per run: MemFree, Buffers, Cached, MemFree+Buffers+Cached, SM state counts, ping-failure lines, process
count, start time (s after SM's own start, from /proc/<pid>/stat starttime, USER_HZ=100) of jciAAPA,
aap_service and bds, RSS of key processes, jciAAPA preload order, bds argv, SM argv."""
import re
import sys
from pathlib import Path

KEY = ('jciAAPA', 'aap_service', 'bds', 'devicemanager', 'jciCDRP', 'waa-daemon', 'hostapd', 'udhcpd',
       'mx5dr-collector', 'sm')


def parse(path):
    t = path.read_text(errors='replace')
    r = {'file': str(path)}
    for k in ('MemFree', 'Buffers', 'Cached', 'Shmem'):
        m = re.search(rf'^{k}:\s+(\d+)', t, re.M)
        r[k] = int(m.group(1)) if m else None
    r['fbc'] = sum(r[k] or 0 for k in ('MemFree', 'Buffers', 'Cached'))
    r['uptime'] = float(re.search(r'== tag \S+ uptime (\S+)', t).group(1))
    states = re.findall(r'Svc: (\S+), State: (\S+)', t)
    r['running'] = sum(1 for _, s in states if s == 'RUNNING')
    r['not_running'] = sorted(n for n, s in states if s != 'RUNNING')
    m = re.search(r'PING_FAILURE_LINES (\d+)', t)
    r['ping'] = int(m.group(1)) if m else None
    procs = []
    for line in t.splitlines():
        if line.startswith('P '):
            f = line.split(None, 9)
            if len(f) >= 9:
                procs.append({'pid': int(f[1]), 'rss': int(f[2]), 'pss': int(f[3]), 'ut': int(f[4]),
                              'st': int(f[5]), 'start': int(f[6]), 'name': f[8], 'cmd': f[9] if len(f) > 9 else ''})
    r['nproc'] = len(procs)
    r['procs'] = procs
    sm = [p for p in procs if p['cmd'].startswith('/jci/sm/sm ')]
    sm0 = min((p['start'] for p in sm), default=None)
    r['sm_start_s'] = sm0 / 100 if sm0 is not None else None

    def find(label):
        if label == 'jciAAPA':
            c = [p for p in procs if ' jciAAPA ' in f' {p["cmd"]} ']
        elif label == 'sm':
            c = [p for p in procs if p['cmd'].startswith('/jci/sm/sm ')]
        else:
            c = [p for p in procs if p['name'] == label or p['cmd'].split(' ')[0].endswith('/' + label)]
        return c
    r['key'] = {}
    for label in KEY:
        c = find(label)
        if c:
            p = c[0]
            r['key'][label] = {'pid': p['pid'], 'rss': sum(x['rss'] for x in c), 'n': len(c),
                               'start_after_sm': None if sm0 is None else round((p['start'] - sm0) / 100, 1),
                               'cpu_ticks': p['ut'] + p['st']}
    m = re.search(r'AAPA environ: (.*)', t)
    r['preload'] = m.group(1) if m else None
    r['maps'] = re.findall(r'^  (/\S+)$', t, re.M)
    r['bds'] = re.findall(r'^BDS pid=.*$', t, re.M)
    r['sm'] = re.findall(r'^SM pid=.*$', t, re.M)
    return r


def main():
    for arg in sys.argv[1:]:
        run, _, tag = arg.partition(':')
        r = parse(Path(run) / f'ev-{tag or "u600"}.txt')
        print(f'## {Path(run).name}:{tag or "u600"} uptime={r["uptime"]:.0f}s SM start={r["sm_start_s"]}s')
        print(f'  MemFree={r["MemFree"]} Buffers={r["Buffers"]} Cached={r["Cached"]} Shmem={r["Shmem"]} '
              f'free+buf+cached={r["fbc"]} kB  procs={r["nproc"]} RUNNING={r["running"]} '
              f'not_running={r["not_running"]} ping_lines={r["ping"]}')
        for k, v in r['key'].items():
            print(f'  {k:16} pid={v["pid"]:5} n={v["n"]} rss={v["rss"]:6} kB start_after_sm={v["start_after_sm"]}s '
                  f'cpu_ticks={v["cpu_ticks"]}')
        print('  jciAAPA', r['preload'], '| maps:', ' '.join(r['maps']))
        for b in r['bds'] + r['sm']:
            print('  ' + b)


if __name__ == '__main__':
    main()
