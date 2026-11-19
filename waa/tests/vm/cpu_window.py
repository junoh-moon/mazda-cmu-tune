#!/usr/bin/env python3
"""CPU of one window between two evidence snapshots of an on/off run (evidence.sh output).
Usage: cpu_window.py <run dir> [from_tag=u360] [to_tag=u600]
Prints /proc/stat busy % (2 vCPU) with the user/nice/system/idle/iowait/irq/softirq split, context-switch,
interrupt and fork deltas, and the top 8 per-task tick deltas (processes 'P' and kernel threads 'K',
matched by pid and start time)."""
import re
import sys
from pathlib import Path


def load(path):
    t = Path(path).read_text(errors='replace')
    cpu = list(map(int, re.search(r'^cpu\s+(.*)$', t, re.M).group(1).split()[:7]))
    num = {k: int(v) for k, v in re.findall(r'^(ctxt|processes|intr) (\d+)', t, re.M)}
    tasks, kern, child = {}, {}, {}
    for line in t.splitlines():
        f = line.split()
        if line.startswith('P ') and len(f) >= 9:
            tasks[(int(f[1]), int(f[6]))] = (int(f[4]) + int(f[5]), ' '.join(f[9:])[:60] or f[8])
        elif line.startswith('C ') and len(f) >= 5:  # reaped children's CPU per parent
            child[int(f[1])] = (int(f[2]) + int(f[3]), ' '.join(f[5:]))
        elif line.startswith('K ') and len(f) >= 5:  # every task (evidence.sh); kept only if no P row
            kern[int(f[1])] = (int(f[2]) + int(f[3]), '[k] ' + ' '.join(f[4:]))
    ppids = {k[0] for k in tasks}
    tasks.update({(pid, 'k'): v for pid, v in kern.items() if pid not in ppids})
    up = float(re.search(r'== tag \S+ uptime (\S+)', t).group(1))
    return cpu, num, tasks, up, child


def main():
    run = Path(sys.argv[1])
    a, b = (sys.argv[2:4] + ['u360', 'u600'][len(sys.argv[2:4]):])
    ca, na, ta, ua, xa = load(run / f'ev-{a}.txt')
    cb, nb, tb, ub, xb = load(run / f'ev-{b}.txt')
    d = [y - x for x, y in zip(ca, cb)]
    tot = sum(d)
    names = ('user', 'nice', 'system', 'idle', 'iowait', 'irq', 'softirq')
    split = ' '.join(f'{n}={100 * v / tot:.1f}' for n, v in zip(names, d))
    secs = ub - ua
    extra = ' '.join(f'{k}/s={(nb[k] - na[k]) / secs:.0f}' for k in ('ctxt', 'intr', 'processes') if k in na and k in nb)
    print(f'{run.name} {a}->{b} ({secs:.0f} s): busy={100 * (tot - d[3]) / tot:.1f}% {split} {extra}')
    deltas = sorted(((tb[k][0] - ta[k][0], tb[k][1]) for k in tb if k in ta), reverse=True)
    print('  top8 ticks:', '; '.join(f'{v} {n}' for v, n in deltas[:8]))
    print(f'  sum ticks (tasks present in both) = {sum(v for v, _ in deltas)}')
    if xa and xb:
        cd = sorted(((xb[k][0] - xa[k][0], f'{k} {xb[k][1]}') for k in xb if k in xa), reverse=True)
        print('  reaped-children ticks by parent:', '; '.join(f'{v} {n}' for v, n in cd[:6] if v > 0))


if __name__ == '__main__':
    main()
