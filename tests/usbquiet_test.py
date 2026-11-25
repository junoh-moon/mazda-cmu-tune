#!/usr/bin/env python3
"""Item usbquiet (patches/usbmgr_bounded_recovery.py): the REAL code of the stock and of the patched
svcjciusbmgr.so side by side under qemu-user.

The stock library is read from the stock root; the patched copy is made from it by the item's recipe
(tools/make_recipes.py) with the installer's own car/lib.sh bin_edit, and must equal what the .S of the
item assembles to (rebuild() with the m3 toolchain). tests/usbquiet/pingharness.c runs the library's real
CUsbMgrUSBDevice::Ping tree walk, the root hub's Ping/PingStop, the connection health manager
(AddRecoveryCycle, DoRecoveryCycle, SetRecoveryMode) and the unbind/bind strategy on a hand-built device
tree, one script character per ping (tests/usbquiet/scenarios.txt: u/h/d = bus 2 empty / a hub / another
device, U/H/D the same for bus 1, s = ACC off (PingStop), r/R recovery mode off/on, g/G the debug file).

Checks, per scenario and per copy: every tick matches a model of the stock state machine and of the
bounded one (written from the stock code); bus 1 behaves identically in both copies; the patched copy
never adds activity except its stop line and the stock "re-appeared" line. Named contracts: an empty bus 2
gets exactly three recovery cycles, then the one stop line, then nothing; a hub appearing later gives stock
behaviour back (three new tries once it is gone again); ACC off refills; recovery mode off is not counted.
Also: both copies load as the service manager loads them (dlopen RTLD_NOW against the stock libraries,
GetServiceInterfaces found), and the stop line goes through the stock logger (libjcicommon.so) to syslog.
A missing input fails (a skipped test counts as failed).
Usage: usbquiet_test.py <stock rootfs> <qemu-arm> <arm gcc of the m3 toolchain>
"""
import hashlib, os, re, shutil, subprocess, sys, tempfile

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
HERE = os.path.join(REPO, 'tests', 'usbquiet')
sys.path.insert(0, os.path.join(REPO, 'patches'))
import usbmgr_bounded_recovery as ub  # noqa: E402

RF, QEMU, CC = sys.argv[1:4]
LIB = os.path.join(RF, 'jci/usbmgr/svcjciusbmgr.so')
fails = 0


def check(cond, what, detail=''):
    global fails
    print(('ok   ' if cond else 'FAIL ') + what + ('' if cond or not detail else f'\n  | {detail}'))
    fails += not cond


def md5(p):
    return hashlib.md5(open(p, 'rb').read()).hexdigest()


missing = [what for what, ok in (('stock rootfs ' + RF, os.path.isdir(os.path.join(RF, 'jci/lib'))),
                                 ('stock svcjciusbmgr.so ' + LIB, os.path.isfile(LIB)),
                                 ('qemu-arm ' + QEMU, os.access(QEMU, os.X_OK)),
                                 ('ARM gcc ' + CC, os.access(CC, os.X_OK))) if not ok]
if missing:
    print('FAIL missing private input (a skipped test counts as failed): ' + '; '.join(missing))
    sys.exit(1)
if md5(LIB) != ub.STOCK_MD5:
    print(f'FAIL {LIB} is not the pinned stock file ({md5(LIB)} != {ub.STOCK_MD5})')
    sys.exit(1)

T = tempfile.mkdtemp(prefix='usbquiet.')
try:
    # ---- the patched copy: the item's recipe through the installer's bin_edit
    subprocess.run([sys.executable, '-I', os.path.join(REPO, 'tools/make_recipes.py'), os.path.join(T, 'rec')],
                   check=True, capture_output=True)
    rec = os.path.join(T, 'rec', 'usbquiet.bin')
    lib = {'orig': LIB, 'bound': os.path.join(T, 'svcjciusbmgr.bound.so')}
    if os.path.exists(rec):
        r = subprocess.run(['sh', '-c', '. "$1" && bin_edit "$2" "$3" "$4"', 'sh', os.path.join(REPO, 'car/lib.sh'), rec, LIB, lib['bound']],
                           capture_output=True, text=True)
        check(r.returncode == 0 and md5(lib['bound']) == ub.NEW_MD5, 'recipe usbquiet.bin through car/lib.sh bin_edit gives the pinned result',
              r.stdout + r.stderr)
    else:
        check(False, 'tools/make_recipes.py writes usbquiet.bin')
    if not os.path.exists(lib['bound']) or md5(lib['bound']) != ub.NEW_MD5:
        print(f'{fails} failed (no patched copy to run)')
        sys.exit(1)
    stock = open(LIB, 'rb').read()
    check(ub.rebuild(stock, CC[:-3] if CC.endswith('gcc') else CC) == open(lib['bound'], 'rb').read(),
          'the recipe rows are exactly what patches/usbmgr_bounded_recovery.S assembles to')

    # ---- the ARM programs
    exe = {}
    # -rdynamic: the library binds to the program's logger, system() and __xstat (to its syslog() for logharness)
    for name, src, extra in (('harness', 'pingharness.c', ['-rdynamic']), ('logharness', 'pingharness.c', ['-rdynamic', '-DREAL_LOGGER']),
                             ('dlprobe', 'dlprobe.c', [])):
        exe[name] = os.path.join(T, name)
        subprocess.run([CC, '-std=gnu99', '-O1', '-Wall', '-o', exe[name], os.path.join(HERE, src), '-ldl'] + extra, check=True)

    def qemu(prog, *args):
        return subprocess.run([QEMU, '-L', RF, '-E', 'LD_LIBRARY_PATH=/jci/lib:/usr/lib:/lib', prog, *args],
                              capture_output=True, text=True, encoding='latin-1', timeout=120)

    # ---- proof 1: the service manager's load (no symbol of ours in the process)
    for k in ('orig', 'bound'):
        r = qemu(exe['dlprobe'], lib[k])
        check(r.returncode == 0 and r.stdout.startswith('loaded '), f'{k}: dlopen RTLD_NOW against the stock libraries, GetServiceInterfaces found',
              (r.stdout + r.stderr)[-300:])

    # ---- the traces
    def key(text):
        """one harness event -> a short comparable key"""
        t = text.strip()
        bus = '2' if ('0x02000001' in t or 'usb2' in t) else '1' if ('0x01000001' in t or 'usb1' in t) else '-'
        m = re.match(r'L(\d) (\S+):(\d+) (\S+): (.*)', t)
        if m:
            lvl, f, line, func, msg = m.groups()
            extra = ''
            for pat, tag in ((r'\[(\d+)\] Tick', ':t'), (r'pending (\d+) recovery', ':p'), (r'has (\d+) recovery strateg', ':n'),
                             (r'after (\d+) tries', ':a'), (r'^\[(\d+)\] .* has inconsistent', ':c')):
                mm = re.search(pat, msg)
                if mm:
                    extra = tag + mm.group(1)
            if 'unbind' in msg:
                extra = ':unbind'
            elif 'bind' in msg and 'echo' in msg:
                extra = ':bind'
            return 'L%s:%s:%s:%s%s' % (lvl, f.replace('UsbMgr', ''), line, bus, extra)
        if t.startswith('SYSTEM'):
            return 'SYSTEM:%s:%s' % (bus, 'unbind' if 'unbind' in t else 'bind')
        m = re.match(r'(\w+)\((\w+)\)', t)
        if m:
            return '%s:%s' % (m.group(1), m.group(2)[-1])
        return t

    def parse(text):
        rows = []
        for ln in text.splitlines():
            m = re.match(r'\s*(\d+) (.)(.) res=(-?\d+) usb2\[C=(\d+) B=(\d+) st=(\w+)\] usb1\[C=(\d+) B=(\d+) st=(\w+)\] mode=(\w+)(.*)', ln)
            if m:
                ev = sorted(key(e) for e in m.group(12).split(' | ')[1:])
                rows.append((m.group(2) + m.group(3), int(m.group(4)), int(m.group(5)), int(m.group(6)), int(m.group(7), 16) & 0x20,
                             int(m.group(8)), int(m.group(9)), int(m.group(10), 16) & 0x20, int(m.group(11), 16) & 2, ev))
        return rows

    class Hub:
        def __init__(s):
            s.C, s.B, s.st = 5, 3, 0

    def model(script, scheme, bounded):
        """the stock state machine (bounded=False) and the item's (True), as read from the stock code"""
        hubs = {2: Hub(), 1: Hub()}
        child = {2: None, 1: 'H'}
        recmode, mode2, dbg, c1 = True, False, False, 'H'
        rmap, rows, pend = {}, [], []
        for c in script:
            if c in 'UHD':
                c1 = c
                continue
            if c in 'rR':
                recmode = c == 'R'
                pend.append('L5:ConnHlthManager.cpp:427:-')
                continue
            if c in 'gG':
                dbg = c == 'G'
                continue
            ev, pend = pend, []
            child[1] = None if c1 == 'U' else c1
            stop = c == 's'
            if not stop:
                child[2] = None if c == 'u' else c.upper()
            if mode2:   # the manager's run(): the recovery cycle first
                ev.append('DoRecoveryCycle')
                for b in sorted(rmap):
                    s = rmap[b]
                    gone = False
                    if s[0] == 'new':
                        ev += ['L5:ConnHlthManagerMisc.cpp:153:%d' % b, 'L5:ConnHlthManagerMisc.cpp:166:%d:unbind' % b, 'SYSTEM:%d:unbind' % b]
                        s[0] = 'run'
                    elif s[0] == 'run':
                        s[1] -= 1
                        ev.append('L5:ConnHlthManagerMisc.cpp:190:%d:t%d' % (b, s[1]))
                        if s[1] == 0:
                            ev += ['L5:ConnHlthManagerMisc.cpp:173:%d' % b, 'L5:ConnHlthManagerMisc.cpp:181:%d:bind' % b, 'SYSTEM:%d:bind' % b]
                            s[0] = 'stopped'
                    else:
                        ev.append('L5:ConnHlthManager.cpp:190:%d' % b if not hubs[b].st else 'L5:ConnHlthManager.cpp:196:%d:p0' % b)
                        gone = True
                    if gone:
                        ev.append('L5:ConnHlthManager.cpp:204:%d' % b)
                        del rmap[b]
                        if dbg:
                            ev.append('L6:ConnHlthManagerMisc.cpp:148:-')
                if not rmap:
                    ev.append('L5:ConnHlthManager.cpp:214:-')
                    mode2 = False
            res = -1
            for b in (2, 1):   # then the ping of the tree (usb2 was created first on the car)
                h = hubs[b]
                if stop:
                    if dbg:
                        ev.append('L6:USBDeviceHub.cpp:799:%d' % b)
                    h.C, h.B, res = 5, 3, 0
                    continue
                if dbg:
                    ev.append('L6:USBDeviceHub.cpp:723:-')
                res = 0
                if scheme == 1 and b == 1:
                    continue
                if child[b] != 'H':
                    trig = False
                    if bounded:
                        if h.C == 0:
                            continue   # stopped: nothing at all
                        h.C -= 1
                        if h.C == 0:
                            if recmode and b != 1:
                                if h.B == 0:
                                    ev.append('L5:USBDeviceHub.cpp:740:%d:a3' % b)
                                    continue
                                h.B -= 1
                            h.C, trig = 5, True
                    else:
                        h.C -= 1
                        if dbg:
                            ev.append('L6:USBDeviceHub.cpp:740:%d:c%d' % (b, h.C))
                        if h.C == 0:
                            h.C, h.B, trig = 5, 3, True
                    if trig:
                        res, h.st = 1, 0x20
                        ev += ['ErrorStatusNotify:%d' % b, 'OnDeviceRecover:%d' % b]
                        if recmode:
                            if b in rmap:
                                ev.append('L5:ConnHlthManager.cpp:124:%d' % b)
                            else:
                                rmap[b] = ['new', 3]
                            ev += ['L5:ConnHlthManager.cpp:147:%d:n1' % bb for bb in sorted(rmap)]
                            mode2 = True
                else:
                    h.st = 0
                    if (h.C != 5 or h.B != 3) if bounded else (0 < h.C < 5):
                        ev.append('L5:USBDeviceHub.cpp:759:%d' % b)
                        h.C, h.B = 5, 3
                    ev.append('NormalStatusNotify:%d' % b)
            rows.append((c1 + c, res, hubs[2].C, hubs[2].B, hubs[2].st, hubs[1].C, hubs[1].B, hubs[1].st, 2 if mode2 else 0, sorted(ev)))
        return rows

    def busof(e):
        f = e.split(':')
        return f[3] if e[0] == 'L' and len(f) > 3 else f[1] if len(f) > 1 else '-'

    def count(rows, k):
        return sum(sum(1 for e in r[9] if e.startswith(k)) for r in rows)

    STOP = 'L5:USBDeviceHub.cpp:740:2:a3'
    got = {}
    for ln in open(os.path.join(HERE, 'scenarios.txt')):
        name, scheme, script = ln.split()
        scheme = int(scheme)
        for k, bounded in (('orig', False), ('bound', True)):
            r = qemu(exe['harness'], lib[k], str(scheme), script)
            rows = parse(r.stdout)
            want = model(script, scheme, bounded)
            i = next((j for j in range(min(len(rows), len(want))) if rows[j] != want[j]), None)
            if r.returncode or rows != want:
                at = i if i is not None else min(len(rows), len(want))
                detail = f'rc={r.returncode} ticks {len(rows)}/{len(want)}; tick {at + 1}: got {rows[at] if at < len(rows) else None}' \
                         f' want {want[at] if at < len(want) else None} {r.stderr[-200:]}'
            else:
                detail = ''
            check(r.returncode == 0 and rows == want, f'{name} {k}: every tick as the {"bounded" if bounded else "stock"} model', detail)
            got[name, k] = rows
        o, b = got[name, 'orig'], got[name, 'bound']

        def b1(r):   # bus 1: counters, state, events (not the map dump line, which lists every device)
            return (r[5], r[6], r[7], [e for e in r[9] if busof(e) == '1' and ':147:' not in e])
        check(len(o) == len(b) and all(b1(x) == b1(y) for x, y in zip(o, b)), f'{name}: bus 1 identical in both copies')
        extra_ok = all(e.startswith(('L5:USBDeviceHub.cpp:740:2', 'L5:USBDeviceHub.cpp:759:2')) or e == 'L5:ConnHlthManager.cpp:214:-'
                       for x, y in zip(o, b) for e in set(y[9]) - set(x[9]))
        check(extra_ok, f'{name}: the patched copy adds no activity (only its stop line and the stock re-appeared line)')

    def after_stop_quiet(rows):   # after the stop line: no bus-2 event until the script changes bus 2
        k = next(i for i, r in enumerate(rows) if STOP in r[9])
        return all(not [e for e in r[9] if busof(e) == '2'] for r in rows[k + 1:])

    o, b = got['car', 'orig'], got['car', 'bound']
    check(count(o, 'SYSTEM:2:unbind') == 13 and count(b, 'SYSTEM:2:unbind') == 3 and count(b, 'SYSTEM:2:bind') == 3,
          'car (bus 2 empty for 70 pings): stock unbinds 13 times, the patched copy exactly 3 (and binds 3)',
          f'{count(o, "SYSTEM:2:unbind")} / {count(b, "SYSTEM:2:unbind")}')
    check(count(b, STOP) == 1 and after_stop_quiet(b) and len(b) - next(i for i, r in enumerate(b) if STOP in r[9]) > 40,
          'car: then the one stop line, then nothing for bus 2 for the rest of the run (50 pings)')
    stop_row = next(r for r in b if STOP in r[9])
    check(stop_row[2:4] == (0, 0) and all(r[2:4] == (0, 0) for r in b[b.index(stop_row):]), 'car: both counters stay empty after the stop')
    b = got['latehub', 'bound']
    check(count(b, 'SYSTEM:2:unbind') == 6 and count(b, STOP) == 2 and count(b, 'L5:USBDeviceHub.cpp:759:2') == 1,
          'latehub: a hub appearing after the stop gives stock behaviour back (re-appeared line, three new tries once it is gone)')
    b = got['accoff', 'bound']
    check(count(b, 'SYSTEM:2:unbind') == 6 and count(b, STOP) == 2, 'accoff: ACC off (PingStop) refills: three new tries after it')
    o, b = got['modeoff', 'orig'], got['modeoff', 'bound']
    first_r = next(i for i, r in enumerate(o) if r[8])   # the first tick with a recovery queued (mode back on)
    check(count(b[:first_r], 'L5:USBDeviceHub.cpp:740') == 0 and count(b, 'SYSTEM:2:unbind') == 3 and count(b, STOP) == 1,
          'modeoff: pings while recovery mode is off use no try (three tries after it is back on, then the stop)')
    for name in ('bus1fail', 'bus1both'):
        o, b = got[name, 'orig'], got[name, 'bound']
        check(count(b, 'SYSTEM:1:unbind') == count(o, 'SYSTEM:1:unbind') > 0, f'{name}: bus 1 without a hub is recovered for ever, as stock')
    check(got['healthy', 'orig'] == got['healthy', 'bound'], 'healthy (a hub on both buses): both copies identical')

    # ---- proof 3: the stop line through the stock logger
    r = qemu(exe['logharness'], lib['bound'], '4', 'u' * 30)
    lines = [ln for ln in r.stdout.splitlines() if 'still has no hub' in ln]
    sys_lines = [e for ln in lines for e in ln.split(' | ') if e.startswith('SYSLOG<') and 'still has no hub' in e]
    check(r.returncode == 0 and len(sys_lines) == 1 and
          '{DeviceHubRoot} <0x02000001 <Freescale On-Chip EHCI Host Controller>> still has no hub after 3 tries, recovery stopped ...' in sys_lines[0],
          'the stop line goes through the stock COMMON_Log_Write to syslog once, rendered', (sys_lines or [r.stdout[-400:] + r.stderr[-200:]])[0])
    if sys_lines:
        print('     stock logger: ' + sys_lines[0][:300])
finally:
    shutil.rmtree(T, ignore_errors=True)

print(f'{fails} failed')
sys.exit(1 if fails else 0)
