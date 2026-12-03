#!/usr/bin/env python3
"""Host test for meters/daemon/cmumetersd.c: a fake SMDB file in the layout the firmware VM showed,
the real daemon built with the host compiler, and a small WebSocket client.
Usage: python3 tests/meters_daemon_test.py   (needs gcc)
"""
import base64, json, operator, os, re, socket, struct, subprocess, sys, tempfile, time

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(REPO, 'waa', 'ap', 'tests'))
from physical_timing import STALL_SECONDS, physical_attempts

FIELDS = ['LatitudeByGPS', 'VehicleSpeed', 'EngineSpeed', 'AccelPedalPosition', 'LongitudinalAccelerometer',
          'YawRate', 'BrakePressure', 'EngClnt_Te_Actl', 'DR_IntakeAirTemp', 'Out-CarTemperature', 'SomeBinary',
          'LateralAcceleration', 'LongitudinalAccelerometer_Qf', 'LateralAccelaration_Qf', 'FuelPulse', 'Odocount']
fails = 0


def check(cond, what):
    global fails
    print(('ok   ' if cond else 'FAIL ') + what)
    if not cond:
        fails += 1


class Smdb:
    """vdm_vdt_current_data-like file: header, 16-byte entries, names, then int data."""
    def __init__(self, path, fields=None):
        self.path = path
        self.fields = fields or FIELDS
        self.vals = {n: 0 for n in self.fields}

    def layout(self):
        n = len(self.fields)
        names = b''.join(f.encode() + b'\0' for f in self.fields)
        names_off = 16 + 16 * n
        data_off = (names_off + len(names) + 3) & ~3
        total = data_off + 4 * (n - 1) + 8
        return n, names, names_off, data_off, total

    def write(self, new_inode=False):
        n, names, names_off, data_off, total = self.layout()
        b = bytearray(total)
        struct.pack_into('<4I', b, 0, total, n, names_off + len(names), 0)
        no, do = names_off, data_off
        for i, f in enumerate(self.fields):
            if f == 'SomeBinary':
                struct.pack_into('<4I', b, 16 + 16 * i, no, 8, 3, do)
                do += 8
            else:
                struct.pack_into('<4I', b, 16 + 16 * i, no, 4, 1, do)
                struct.pack_into('<i', b, do, self.vals[f])
                do += 4
            no += len(f) + 1
        b[names_off:names_off + len(names)] = names
        if new_inode:
            tmp = self.path + '.new'
            open(tmp, 'wb').write(b)
            os.replace(tmp, self.path)
        elif os.path.exists(self.path):
            with open(self.path, 'r+b') as fh:   # in place, like the writer (same inode, same mapping)
                fh.write(b)
        else:
            open(self.path, 'wb').write(b)


def poke(path, name, value):
    """Write one int field in place (same inode), like the stock writer, without touching the table."""
    b = open(path, 'rb').read()
    n = struct.unpack_from('<I', b, 4)[0]
    for i in range(n):
        no, sz, ty, do = struct.unpack_from('<4I', b, 16 + 16 * i)
        if b[no:b.index(0, no)] == name.encode():
            with open(path, 'r+b') as fh:
                fh.seek(do); fh.write(struct.pack('<i', value))
            return
    raise KeyError(name)


class Ws:
    def __init__(self, port, key='dGhlIHNhbXBsZSBub25jZQ==', path='/', *, starting=None):
        deadline = time.monotonic() + 30
        while True:
            try:
                self.s = socket.create_connection(('127.0.0.1', port), timeout=3)
                break
            except ConnectionRefusedError:
                if starting is None or starting.poll() is not None or time.monotonic() >= deadline:
                    raise
                time.sleep(0.05)
        self.s.sendall((f'GET {path} HTTP/1.1\r\nHost: 127.0.0.1\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n'
                        f'Sec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\n\r\n').encode())
        resp = b''
        while b'\r\n\r\n' not in resp:
            chunk = self.s.recv(1024)
            if not chunk:
                break
            resp += chunk
        self.head, _, self.buf = resp.partition(b'\r\n\r\n')

    def frame(self, timeout=3):
        self.s.settimeout(timeout)
        while True:
            ready = len(self.buf) >= 2
            if ready:
                ln, hl = self.buf[1] & 0x7f, 2
                if ln == 126:
                    ready = len(self.buf) >= 4
                    if ready:
                        ln, hl = struct.unpack('>H', self.buf[2:4])[0], 4
                ready = ready and len(self.buf) >= hl + ln
            if ready:
                op = self.buf[0] & 0x0f
                data = self.buf[hl:hl + ln]
                self.buf = self.buf[hl + ln:]
                return op, data
            try:
                chunk = self.s.recv(4096)
            except socket.timeout:
                return None, b''
            if not chunk:
                return None, b''
            self.buf += chunk

    def json(self, hist=False, fuel=False):
        """Next data frame; the TRACE history (sent first) and the FUEL message (once a second) are skipped
        unless asked for."""
        while True:
            op, data = self.frame()
            if op is None:
                return None
            if op == 1:
                j = json.loads(data)
                kind = 'hist' if 'hist' in j else 'fuel' if 'fuel' in j else None
                if kind is None or (hist and kind == 'hist') or (fuel and kind == 'fuel'):
                    return j

    def latest(self):
        """Newest data frame: read one, then drain whatever else is already queued."""
        last = self.json()
        while True:
            op, data = self.frame(timeout=0.02)
            if op is None:
                return last
            if op == 1:
                j = json.loads(data)
                if not ('hist' in j or 'fuel' in j):
                    last = j

    def send_text(self, text, op=1):
        p = text.encode(); mask = b'\x01\x02\x03\x04'
        head = bytes([0x80 | op, 0x80 | len(p)]) if len(p) < 126 else bytes([0x80 | op, 0x80 | 126]) + struct.pack('>H', len(p))
        self.s.sendall(head + mask + bytes(c ^ mask[i % 4] for i, c in enumerate(p)))

    def send_report(self, text):
        """Read the log only after the daemon has handled this text frame."""
        self.send_text(text)
        self.send_text('report', op=9)
        deadline = time.monotonic() + 30
        while True:
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                break
            op, data = self.frame(timeout=remaining)
            if op == 10 and data == b'report':
                return
            if op != 1:   # ordinary telemetry can precede the Pong
                break
        raise AssertionError("page report was not acknowledged")


def wait_for(ws, pred, secs=4.0):
    end = time.time() + secs
    last = None
    while time.time() < end:
        last = ws.json()
        if last is not None and pred(last):
            return last
    return last


class FakeVbs:
    """Owns com.jci.vbs.settings on a test bus and answers GetGCCConfigMgmtID1 like VBS: (u, u value, y type)."""
    def __init__(self, bus, value):
        import threading
        self.value = value; self.serial = 1; self.calls = 0
        self.s = socket.socket(socket.AF_UNIX); self.s.connect(bus)
        self.s.sendall(b'\0AUTH EXTERNAL ' + str(os.getuid()).encode().hex().encode() + b'\r\n')
        buf = b''
        while b'\r\n' not in buf:
            buf += self.s.recv(1024)
        assert buf.startswith(b'OK '), buf
        self.s.sendall(b'BEGIN\r\n')
        self.send(1, '/org/freedesktop/DBus', 'org.freedesktop.DBus', 'Hello', 'org.freedesktop.DBus', '', b'')
        name = b'com.jci.vbs.settings'
        self.send(1, '/org/freedesktop/DBus', 'org.freedesktop.DBus', 'RequestName', 'org.freedesktop.DBus', 'su',
                  struct.pack('<I', len(name)) + name + b'\0' + b'\0' * ((4 - (len(name) + 5) % 4) % 4) + struct.pack('<I', 4))
        self.buf = b''
        self.stop = False
        self.th = threading.Thread(target=self.loop, daemon=True); self.th.start()

    def send(self, mtype, path, iface, member, dest, sig, body, reply=None):
        def pad(b, a):
            return b + b'\0' * ((a - len(b) % a) % a)
        def field(f, code, typ, val):
            f = pad(f, 8) + bytes([code, 1]) + typ.encode() + b'\0'
            if typ in 'so':
                v = val.encode(); f = pad(f, 4) + struct.pack('<I', len(v)) + v + b'\0'
            elif typ == 'g':
                f += bytes([len(val)]) + val.encode() + b'\0'
            else:
                f = pad(f, 4) + struct.pack('<I', val)
            return f
        f = b''
        if path: f = field(f, 1, 'o', path)
        if iface: f = field(f, 2, 's', iface)
        if member: f = field(f, 3, 's', member)
        if reply is not None: f = field(f, 5, 'u', reply)
        if dest: f = field(f, 6, 's', dest)
        if sig: f = field(f, 8, 'g', sig)
        self.serial += 1
        msg = bytes([ord('l'), mtype, 0, 1]) + struct.pack('<III', len(body), self.serial, len(f)) + f
        self.s.sendall(pad(msg, 8) + body)

    def loop(self):
        self.s.settimeout(0.2)
        while not self.stop:
            try:
                d = self.s.recv(65536)
            except socket.timeout:
                continue
            except OSError:
                return
            if not d:
                return
            self.buf += d
            while len(self.buf) >= 16:
                blen, serial, flen = struct.unpack_from('<III', self.buf, 4)
                hend = (16 + flen + 7) & ~7
                if len(self.buf) < hend + blen:
                    break
                hdr = self.buf[16:16 + flen]; body = self.buf[hend:hend + blen]; mtype = self.buf[1]
                self.buf = self.buf[hend + blen:]
                if mtype == 1 and b'GetGCCConfigMgmtID1' in hdr:
                    sender = hdr[hdr.index(b':1.'):].split(b'\0')[0].decode()
                    self.calls += 1
                    typ = body[0]
                    self.send(2, None, None, None, sender, 'uuy', struct.pack('<IIB', 0, self.value, typ), reply=serial)

    def close(self):
        self.stop = True
        self.s.close()


def window_setting_test(exe, tmp):
    """The TRACE time window (10/20/60 s) is a setting like the shift point: kept in the state
    file, so the next start (a restart of the unit) shows the window chosen before."""
    state = os.path.join(tmp, 'st_win')
    def run(text, do=None):
        if text is not None:
            open(state, 'w').write(text)
        s0 = socket.socket(); s0.bind(('127.0.0.1', 0)); port = s0.getsockname()[1]; s0.close()
        d = subprocess.Popen([exe, '--shm', os.path.join(tmp, 'none'), '--port', str(port), '--log', os.path.join(tmp, 'l_win'),
                              '--state', state, '--pid', os.path.join(tmp, 'p_win'), '--dbus', os.path.join(tmp, 'nobus'),
                              '--idle-after-ms', '0'])   # 0: no boot delay before state-file writes
        try:
            ws = Ws(port, starting=d)
            j = wait_for(ws, lambda j: 'win' in j, 3)
            if do:
                do(ws)
            ws.s.close()
            return j
        finally:
            d.terminate()
            try:
                d.wait(3)
            except subprocess.TimeoutExpired:
                d.kill()
    # a state file written by 1.2.2 has no "win": 10 s, and the settings before it are read as before
    j = run('k_rpm_per_kmh 26.0000 brk_g_per_count 0\nshift 6500 on 1 beep 0 scale 1\n')
    check(j and j['win'] == 10 and j['shift'] == 6500 and j['beep'] == 0 and j['scale'] == 1, 'state file without a TRACE window: 10 s, other settings read')
    def choose(ws):
        ws.send_text('{"set":1,"win":60}')
        k = wait_for(ws, lambda k: k.get('win') == 60, 2)
        check(k and k['win'] == 60, 'TRACE window set to 60 s')
    run(None, choose)
    check('shift 6500 on 1 beep 0 scale 1 win 60\n' in open(state).read(), 'TRACE window written to the state file')
    j = run(None)
    check(j and j['win'] == 60 and j['shift'] == 6500, 'the next start shows the 60 s window again')
    j = run('k_rpm_per_kmh 26.0000 brk_g_per_count 0\nshift 6500 on 1 beep 0 scale 1 win 45\n')
    check(j and j['win'] == 10 and j['scale'] == 1, 'a state file with an unknown TRACE window: 10 s')


def daemon_cpu_sample(attempt, name, pid, limit, workload):
    """CPU seconds per two seconds of opportunity. Read ticks from the real daemon."""
    def cpu_s():
        with open(f'/proc/{pid}/stat') as stat:
            fields = stat.read().rsplit(')', 1)[1].split()
        return (int(fields[11]) + int(fields[12])) / os.sysconf('SC_CLK_TCK')

    with attempt.watch() as watch:
        start = time.monotonic()
        before = cpu_s()
        workload()
        cpu = cpu_s() - before
        elapsed = time.monotonic() - start
    per_two_seconds = cpu * 2 / elapsed
    detail = f'{cpu:.3f} CPU seconds in {elapsed:.3f} elapsed seconds'
    # Lost execution opportunity can also hide an over-budget daemon. The
    # stop duration is unknown; for measured delays, compare to the CPU
    # headroom before asking the common policy for a fresh case.
    if watch and per_two_seconds < limit and attempt.disturbance(watch):
        queued = max((end - begin for (tid, _), (begin, end) in watch.waits.items()
                      if tid == str(pid)), default=0)
        lost = (queued + watch.worst) / 1e9
        if watch.throttle_before is not None and watch.throttle_after is not None:
            lost += max(0, watch.throttle_after - watch.throttle_before) / 1e9
        if watch.steal_before is not None and watch.steal_after is not None:
            lost += max(0, watch.steal_after - watch.steal_before) / os.sysconf('SC_CLK_TCK')
        if watch.continued or cpu + lost >= limit * elapsed / 2:
            attempt.score(name + ' CPU opportunity', 0, 1, operator.eq, watch=watch,
                          detail=detail + f', up to {lost:.3f} s measured delay')
            return
    attempt.score(name, per_two_seconds, limit, operator.lt, watch=watch, detail=detail)


def dbus_voltage_test(exe, tmp):
    """Voltage over D-Bus against a private dbus-daemon (skipped when the host has none)."""
    r = subprocess.run([exe, '--dbus', '/' + 'x' * 200], capture_output=True, text=True)
    check(r.returncode == 2 and 'too long' in r.stderr, 'overlong --dbus path refused at start')
    # no bus at the path: retried with a pause, not in a busy loop
    def no_bus(attempt):
        prefix = os.path.join(tmp, f'no_bus_{attempt.number}')
        s0 = socket.socket(); s0.bind(('127.0.0.1', 0)); p0 = s0.getsockname()[1]; s0.close()
        d0 = subprocess.Popen([exe, '--shm', os.path.join(tmp, 'none'), '--port', str(p0), '--log', prefix + '.log',
                               '--state', prefix + '.state', '--pid', prefix + '.pid', '--dbus', os.path.join(tmp, 'nobus')])
        try:
            w0 = Ws(p0, starting=d0)
            assert w0.json() is not None, 'no bus: first page sample missing'
            daemon_cpu_sample(attempt, 'no bus', d0.pid, 0.5, lambda: time.sleep(2.0))
            w0.send_report('cpu_sample_done')
            w0.s.close()
        finally:
            d0.terminate()
            try:
                d0.wait(3)
            except subprocess.TimeoutExpired:
                d0.kill()
    physical_attempts(no_bus)
    import shutil
    if not shutil.which('dbus-daemon') or not shutil.which('dbus-send') or not shutil.which('dbus-monitor'):
        print('skip dbus voltage test (no dbus-daemon/dbus-send/dbus-monitor)')
        return
    bus = os.path.join(tmp, 'bus'); addr = 'unix:path=' + bus
    bd = subprocess.Popen(['dbus-daemon', '--session', '--nofork', '--address=' + addr], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    for _ in range(50):
        if os.path.exists(bus):
            break
        time.sleep(0.05)
    mon = subprocess.Popen(['dbus-monitor', '--address', addr, "interface='com.jci.vbs.settings',member='GetGCCConfigMgmtID1'"],
                           stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
    s = socket.socket(); s.bind(('127.0.0.1', 0)); port = s.getsockname()[1]; s.close()
    log = os.path.join(tmp, 'dlog.txt')
    dshm = os.path.join(tmp, 'dsmdb')
    ddb = Smdb(dshm)
    ddb.vals.update({'VehicleSpeed': 6000, 'EngineSpeed': 1725, 'YawRate': 2047, 'AccelPedalPosition': 100,
                     'BrakePressure': 152, 'LongitudinalAccelerometer_Qf': 1, 'LateralAccelaration_Qf': 1})
    ddb.write()
    dh = Smdb(os.path.join(tmp, 'dhist'), ['HVD_CumAvgFuelEff_curr']); dh.vals['HVD_CumAvgFuelEff_curr'] = 794; dh.write()
    d = subprocess.Popen([exe, '--shm', dshm, '--port', str(port), '--log', log, '--state', os.path.join(tmp, 'dstate'),
                          '--pid', os.path.join(tmp, 'dpid'), '--dbus', bus, '--shm-history', dh.path])
    try:
        ws = Ws(port, starting=d)
        j = wait_for(ws, lambda j: True, 2)
        check(j and j['volt'] is None, 'voltage: null before anything arrived')
        time.sleep(1.0)   # connect, Hello, AddMatch, query
        def emit(typ, val):
            subprocess.run(['dbus-send', '--bus=' + addr, '--type=signal', '/com/jci/vbs/settings',
                            'com.jci.vbs.settings.GCCConfigMgmtID1Notification', f'byte:{typ}', f'uint32:{val}'], check=True)
        emit(7, 99)
        emit(8, 55)
        j = wait_for(ws, lambda j: j['volt'] is not None, 4)
        check(j and abs(j['volt'] - 13.75) < 1e-9, f'voltage signal type 8 raw 55 -> 13.75 V ({j and j["volt"]})')
        emit(8, 43)
        j = wait_for(ws, lambda j: j['volt'] is not None and j['volt'] < 13, 4)
        check(j and abs(j['volt'] - 10.75) < 1e-9, 'cranking dip 43 -> 10.75 V')
        emit(8, 0); emit(8, 200)
        time.sleep(0.4)
        j = ws.latest()
        check(j and abs(j['volt'] - 10.75) < 1e-9, 'implausible raw values ignored')
        # TOTAL AVG: the cluster's cumulative average, listened to (raw 0.01 L/100km; 0xfffe = reset)
        def total(raw):
            subprocess.run(['dbus-send', '--bus=' + addr, '--type=signal', '/com/jci/vbs/eem',
                            'com.jci.vbs.eem.CmltAvlFuelE_D_HEC', f'uint16:{raw}'], check=True)
            ws.json(fuel=True)   # a message made before the signal may be queued: take the one after
            end = time.time() + 3
            while time.time() < end:
                f = ws.json(fuel=True)
                if f is not None and 'fuel' in f:
                    return f
            return None
        def total_latest():
            last, end = None, time.time() + 3
            while time.time() < end and last is None:
                while True:
                    op, data = ws.frame(timeout=0.01)
                    if op is None:
                        break
                    if op == 1 and b'"fuel"' in data:
                        last = json.loads(data)
            return last
        f = total(800)
        check(f is not None and f['total'] is not None and abs(f['total'] - 12.5) < 1e-6, f'TOTAL AVG signal raw 800 -> 12.5 km/L ({f and f["total"]})')
        f = total(0xfffe)
        check(f is not None and f['total'] is None, 'TOTAL AVG reset (0xfffe) -> no value')
        poke(dh.path, 'HVD_CumAvgFuelEff_curr', 800)   # the stock copy's late echo of the 800 before the reset
        time.sleep(1.5)
        f = total_latest()
        check(f is not None and f['total'] is None, f'a late stock echo of an older average does not undo the reset ({f and f["total"]})')
        f = total(16101)
        check(f is not None and f['total'] is None, 'TOTAL AVG above 16100 -> no value')
        text = open(log).read()
        check('fuel total raw=800 via dbus' in text and 'fuel total raw=65534 via dbus' in text, 'TOTAL AVG raw values logged')
        check('dbus connected' in text and 'voltage raw=55 via signal' in text, 'connection and first value logged')
        check('voltage query refused (D-Bus error); retrying while the page is open' in text,
              'voltage query refusal reports the retry while the page is open')
        # VBS owns its name: the query answers (ask every 5 s while a page is open)
        fv = FakeVbs(bus, 51)
        j = wait_for(ws, lambda j: j['volt'] is not None and abs(j['volt'] - 12.75) < 1e-9, 8)
        check(j and abs(j['volt'] - 12.75) < 1e-9, f'query answered by VBS: raw 51 -> 12.75 V ({j and j["volt"]})')
        check(fv.calls >= 1, f'VBS saw the query ({fv.calls} calls)')
        # TRACE downshifts from the car's gear: 3 -> 4 (up: nothing), 4 -> 0 -> 3 with a blip at 60 km/h.
        # need = 60 x 25.1 x 2.035 = 3065. The engine stays above it (3500, 3800, 3500): over or unknown
        def rpm(r):
            ddb.vals['EngineSpeed'] = r // 2; ddb.vals['BrakePressure'] = 152 + (ddb.vals['BrakePressure'] == 152); ddb.write()
        def gear(g):
            fv.send(4, '/com/jci/vbs/bcm', 'com.jci.vbs.bcm', 'GearPosNotification', None, 'y', bytes([g]))
        rpm(3500); time.sleep(0.2); gear(4); time.sleep(0.3)
        gear(0); time.sleep(0.15); rpm(3800); time.sleep(0.15); rpm(3500); time.sleep(0.1)
        gear(3); time.sleep(0.4); rpm(4500)              # after the 300 ms window
        j = wait_for(ws, lambda j: 'ds' in j, 2)
        check(j is not None and len(j['ds']) == 1 and len(j['ds'][0]) == 4 and j['ds'][0][1:3] == [4, 3] and j['ds'][0][3] in (0, 1)
              and abs(j['ds'][0][0] * 100 - j['t']) < 1000,
              f'downshift 4->3 announced once in a frame: [slot, from, to, grade over or unknown] ({j and j.get("ds")})')
        time.sleep(0.4)
        check(re.search(r'downshift 4->3 v=60\.0 need=3065 grade=(over|unknown) rule=\S+ .*peak=3800 ht=0 .* shown=1 src=car',
                        open(log).read()) is not None, 'downshift logged: need, grade, the rule and the peak')
        check('downshift 3->4' not in open(log).read(), 'upshift: no mark')
        wh = Ws(port, key='RRRRRRRRRRRRRRRRRRRRRR==')
        h = wh.json(hist=True)
        rp = [int(h['rpm'][i:i + 2], 16) for i in range(0, 1200, 2)] if h and len(h.get('rpm', '')) == 1200 else []
        check(rp and 76 in rp and 90 in rp and len(h.get('ds', [])) == 1 and j and h['ds'][0] == j['ds'][0],
              f'history: rpm per slot as rpm/50 (blip 3800 -> 76, 4500 -> 90) and the downshift ({h and h.get("ds")})')
        wh.s.close()
        # two downshifts 60 ms apart: both kept (the first ends when the second comes)
        rpm(3066); time.sleep(0.4); gear(2); time.sleep(0.06); gear(1); time.sleep(0.4)   # in 3rd (3066 fits), then straight down
        lg = open(log).read()
        check('downshift 3->2 v=60.0 need=4504' in lg and 'downshift 2->1 v=60.0 need=7661' in lg, 'quick 3->2->1: both downshifts kept')
        # no valid rpm through the shift (from 3rd's signal to 300 ms after 2nd): logged, nothing shown
        rpm(14000); time.sleep(0.2); gear(3); time.sleep(0.2); gear(2); time.sleep(0.5)
        check(re.search(r'downshift 3->2 no rpm .*rej=nodata', open(log).read()) is not None, 'a downshift without any rpm sample is not shown')
        # 3 -> 2 -> 1 sent back to back (both between two ticks): each change is handled as it arrives
        rpm(3500); time.sleep(0.2); gear(3); time.sleep(0.2)
        ws.latest()                                     # skip what is queued
        gear(2); gear(1)
        got, t_end = [], time.time() + 0.8
        while time.time() < t_end:                      # every frame (frames come every 50 ms)
            jj = ws.json()
            if jj and jj.get('ds'): got += [tuple(e[1:3]) for e in jj['ds']]
        check(got == [(3, 2), (2, 1)], f'both reach the open page in frames, once each ({got})')
        lg = open(log).read()
        check(lg.count('downshift 3->2 v=60.0 need=4504') == 2 and lg.count('downshift 2->1 v=60.0 need=7661') == 2,
              'two gear notifications between ticks: both downshifts kept')
        rpm(3450); time.sleep(0.2); gear(3); time.sleep(0.2)
        # slip study: every wheel message is a row; spin, rear left-right, lock and lamp changes are
        # written as events (1 s before to 1 s after) to <log>.slip, the cruising noise to the log
        def rows(ws4, n, vbs=None):
            for _ in range(n):
                (vbs or fv).send(4, '/com/jci/vbs/bcm', 'com.jci.vbs.bcm', 'WheelSpeedNotification', None, '(qqqqqqt)',
                        struct.pack('<6H4xQ', 1, 0, *[10000 + int(x * 100) for x in ws4], 0))
                time.sleep(0.03)
        # the car's gear wins over the estimate (60 km/h at 3450 rpm fits no gear): 1-6, 0 = N, 14 = R -> -1
        for raw, want in ((14, -1), (0, 0), (7, None), (3, 3)):
            ddb.vals['BrakePressure'] = 152 + (ddb.vals['BrakePressure'] == 152); ddb.write()   # a live feed
            fv.send(4, '/com/jci/vbs/bcm', 'com.jci.vbs.bcm', 'GearPosNotification', None, 'y', bytes([raw]))
            j = wait_for(ws, lambda j, w=want: j['gear'] == w and j['live'] == 1, 1.2)
            check(j is not None and j['gear'] == want, f'car gear {raw} -> frame gear {want}')
        j = wait_for(ws, lambda j: j['live'] == 0, 3)   # the feed freezes: the gear goes with the other values
        check(j is not None and j['gear'] is None and j['v'] is None, f'frozen feed: no car gear either ({j and j["gear"]})')
        fv.send(4, '/com/jci/vbs/vwm', 'com.jci.vbs.vwm', 'DrvSlipCtlLamp_D_Rq', None, 'y', bytes([0]))
        fv.send(4, '/com/jci/vbs/vwm', 'com.jci.vbs.vwm', 'DrvSlipCtlLamp_D_Rq', None, 'q', struct.pack('<H', 9))   # wrong signature
        rows((60, 60, 60, 60), 15)                    # cruising at 10 % throttle: noise only
        rows((60, 60, 66, 66), 65)                    # rears 10 % ahead for 2 s: spin, longer than one part
        rows((60, 60, 60, 60), 12)
        ddb.vals['AccelPedalPosition'] = 500; ddb.write(); time.sleep(0.2)
        rows((60, 60, 60, 66), 3)                     # 50 % throttle, right rear 10 % ahead, no turn: lr
        rows((60, 60, 60, 60), 12)
        # turning left at 10 deg/s: the outer (right) rear runs 0.95 km/h ahead by geometry -> no lr event
        ddb.vals['YawRate'] = 2047 + 265; ddb.write(); time.sleep(0.2)
        rows((60, 60, 60, 60.95), 3)
        rows((60, 60, 60, 60), 2)
        ddb.vals['YawRate'] = 2047
        ddb.vals['AccelPedalPosition'] = 0; ddb.vals['BrakePressure'] = 244; ddb.write(); time.sleep(0.2)
        rows((60, 60, 60, 50), 3)                     # 30 bar, one rear behind: lock
        rows((60, 60, 60, 60), 12)
        ddb.vals['BrakePressure'] = 152; ddb.write(); time.sleep(0.2)
        fv.send(4, '/com/jci/vbs/vwm', 'com.jci.vbs.vwm', 'DrvSlipCtlLamp_D_Rq', None, 'y', bytes([3]))
        rows((60, 60, 60, 60), 2)
        fv.send(4, '/com/jci/vbs/vwm', 'com.jci.vbs.vwm', 'DrvSlipCtlLamp_D_Rq', None, 'y', bytes([0]))
        rows((60, 60, 60, 60), 12)
        time.sleep(0.8)                               # the wheel messages pause: no old rows as context,
        rows((60, 60, 66, 66), 1)                     # and when they stop again the event is written
        time.sleep(1.0)
        sl5 = open(log + '.slip').read()
        check(re.search(r'ev 5 start why=spin rows=1 ', sl5) is not None,
              'after a pause: no rows before the trigger; wheel messages stopping write the event (1 row)')
        time.sleep(0.3)
        text = open(log).read()
        sl = open(log + '.slip').read() if os.path.exists(log + '.slip') else ''
        heads = re.findall(r'ev (\d+) start why=(\w+(?:,\w+)*) rows=(\d+)', sl)
        check([h[1] for h in heads] == ['spin', 'lr', 'lock', 'lamp', 'spin'], f'slip events: spin, lr, lock, lamp, spin; none for the turn ({heads})')
        cont = re.findall(r'ev 1 cont why=spin rows=(\d+) t0=(\d+)', sl)
        t01 = re.findall(r'ev 1 start why=spin rows=\d+ t0=(\d+)', sl)
        check(heads and heads[0][2] == '60' and cont and cont[0][0] == '25' and t01 and cont[0][1] == t01[0] and int(t01[0]) > 0,
              f'long spin event: 10 rows before, 65, 10 after, written as 60 + 25 rows of one event with its trigger time ({heads[:1]}, {cont})')
        check(re.search(r'ev 1 -\d+ v=60\.0 w=60\.00,60\.00,60\.00,60\.00 yaw=0\.0 ay=- ax=- thr=10 brk=0 gear=3 lamp=0 spin=0\.0 lr=0\.0 lock=0\.0\n', sl) is not None and
              re.search(r'ev 1 \+0 v=60\.0 w=60\.00,60\.00,66\.00,66\.00 .* spin=10\.0 lr=0\.0 lock=-4\.8 \*spin\n', sl) is not None,
              'event rows: time from the trigger, wheels, SMDB values, gear, lamp, the numbers and why')
        check(re.search(r'ev 2 \+0 .*thr=50 .* lr=9\.5 .* \*lr\n', sl) is not None and
              re.search(r'ev 3 \+0 .*thr=0 brk=30 .* lock=-13\.0 \*lock\n', sl) is not None,
              'lr needs throttle (rear right +6 km/h -> 9.5 %), lock needs the brake (30 bar, -13 %)')
        check('slip lamp first 0' in text and 'slip lamp 0 -> 3' in text and 'slip lamp 3 -> 0' in text and 'lamp 0 -> 9' not in text,
              'lamp changes logged with time; wrong signature ignored')
        check('gear query refused' in text, 'gear query without an owner: logged once, nothing else happens')
        fv.close()
        fv.close()
        # restart of the bus: reconnects
        bd.terminate(); bd.wait(3)
        time.sleep(0.5)
        bd = subprocess.Popen(['dbus-daemon', '--session', '--nofork', '--address=' + addr], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        time.sleep(6.5)
        emit(8, 56)
        j = wait_for(ws, lambda j: j['volt'] is not None and abs(j['volt'] - 14.0) < 1e-9, 4)
        check(j and abs(j['volt'] - 14.0) < 1e-9, 'bus restarted -> reconnected, new value 14.0 V')
        check(d.poll() is None, 'daemon alive through the bus restart')
        # after the reconnection the lamp is unknown: a first value other than 0 is an event
        fv2 = FakeVbs(bus, 56)
        time.sleep(0.3)
        fv2.send(4, '/com/jci/vbs/vwm', 'com.jci.vbs.vwm', 'DrvSlipCtlLamp_D_Rq', None, 'y', bytes([3]))
        rows((60, 60, 60, 60), 12, fv2)
        rows((60, 60, 66, 66), 1, fv2); rows((60, 60, 60, 60), 11, fv2)   # the 7th event in 2 min: only counted
        time.sleep(0.3)
        sl = open(log + '.slip').read()
        check(re.search(r'ev 6 start why=lamp rows=11 ', sl) is not None and 'slip lamp first 3' in open(log).read(),
              'reconnected: the lamp is unknown again; a first value of 3 is an event')
        check('ev 7 ' not in sl, 'six events in 2 min, the 7th is not written')
        fv2.close()
        ws.s.close()
        time.sleep(0.5)
        check('dbus closed (no page)' in open(log).read(), 'last page gone -> D-Bus connection closed (idle)')
        # the bus closed: the signal's last word (invalid) stays until the stock copy changes, then that counts
        poke(dh.path, 'HVD_CumAvgFuelEff_curr', 805)
        wt = Ws(port, key='TTTTTTTTTTTTTTTTTTTTTT==')
        ft, end = None, time.time() + 3
        while time.time() < end and (ft is None or ft['total'] is None):
            j = wt.json(fuel=True)
            if j is not None and 'fuel' in j:
                ft = j
        check(ft is not None and ft['total'] is not None and abs(ft['total'] - 10000 / 805) < 0.01,
              f'D-Bus closed: a new value in the stock copy is used again ({ft and ft["total"]})')
        wt.s.close(); time.sleep(0.3)
        text = open(log).read()
        m = re.search(r'slip noise spin n=(\d+) avg=0\.00 sd=0\.00 ext=0\.00 lr n=\d+ avg=0\.00 sd=0\.00 ext=0\.00 lock n=\d+', text)
        check(m is not None and int(m.group(1)) >= 15, f'slip report: cruising noise ({m and m.group(0)})')
        check(re.search(r'slip rows=\d+ events=6 dropped=1', text) is not None, 'slip report: rows, events, and the 7th event in the window only counted')
    finally:
        d.terminate()
        try:
            d.wait(3)
        except subprocess.TimeoutExpired:
            d.kill()
        mon.terminate()
        out = mon.communicate(timeout=3)[0]
        bd.terminate()
    check('member=GetGCCConfigMgmtID1' in out and 'byte 8' in out, 'the voltage query (type 8) was sent')


K = 25.1                                  # the daemon's default rpm per km/h at ratio 1.000
RATIO = [5.087, 2.991, 2.035, 1.594, 1.286, 1.000]


def need(v, g):
    return v * K * RATIO[g - 1]


def ds_scenario(end, v_of, rpm_of, gears, thr_of=lambda t: 0, brk_of=lambda t: 0, rpm_phase=0, v_phase=0, jitter=0, step=50):
    """Replay lines for --ds-replay: ticks every 50 ms; rpm and speed are updated every 100 ms (at their phase)
    and held between, like the SMDB; gears = [(t, gear), ...] as the car's signal; jitter: every other tick that
    many ms late."""
    out, ev = [], sorted(gears)
    for t in range(0, end + 1, step):
        while ev and ev[0][0] <= t:
            out.append(f'g {1000000 + ev[0][0]} {ev[0][1]}'); ev.pop(0)
        tr = t - ((t - rpm_phase) % 100); tv = t - ((t - v_phase) % 100)
        r, v = rpm_of(max(tr, 0)), v_of(max(tv, 0))
        out.append(f's {1000000 + t + (jitter if (t // 50) % 2 else 0)} {"-" if r is None else f"{r:.0f}"} {"-" if v is None else f"{v:.2f}"} {thr_of(t):.1f} {brk_of(t):.1f}')
    return '\n'.join(out) + '\n'


def ds_run(exe, tmp, name, text, period=50, state=None):
    path = os.path.join(tmp, 'ds_' + name + '.txt'); log = os.path.join(tmp, 'dslog_' + name)
    open(path, 'w').write(text)
    r = subprocess.run([exe, '--ds-replay', path, '--log', log, '--state', state or os.path.join(tmp, 'none_state'),
                        '--pid', os.path.join(tmp, 'dspid_' + name), '--period-ms', str(period)], capture_output=True, text=True, timeout=20)
    lines = [dict(kv.split('=', 1) for kv in l.split()[3:] if '=' in kv) | {'ab': l.split()[2]}
             for l in (open(log).read().splitlines() if os.path.exists(log) else []) if ' downshift ' in l and '->' in l]
    rec = open(log + '.ds').read() if os.path.exists(log + '.ds') else ''
    return r, lines, rec


def downshift_test(exe, tmp):
    """Downshift rules (--ds-replay): every downshift of the car's gear at 15 km/h or more is shown, graded
    OVER / UNDER (a take-up reading found, clearly off the need, pedal closed), OK (no take-up seen, at the need
    around the arrival, pedal closed) or unknown; only stops and shifts without data are rejected."""
    # heel-and-toe 4 -> 3 braking from 72.5 km/h at 12.5 km/h/s: 4th left at 1.0 s (60 km/h), blipped to 3500
    # (pedal 1.3-1.8 s), falling free from 1.8 s; the clutch takes up at 2.2 s (45 km/h, need 2299), the car's
    # gear says 3 only 150 ms later. A free engine's rpm moves a little with every update (wiggle): a value held
    # for several updates spreads its step over them
    v = lambda t: 72.5 - 12.5 * t / 1000
    gears = [(0, 4), (1010, 0), (2350, 3)]
    brk = lambda t: 40 if 300 <= t <= 2600 else 0
    thr = lambda t: 30 if 1300 <= t <= 1800 else 0

    def wiggle(t):
        return 2 * ((t // 100) % 2)

    def eng(free):   # in 4th until 1.0 s, the free engine until 2.2 s, then coupled in 3rd
        return lambda t: need(v(t), 4) if t < 1000 else (free(t) + wiggle(t) if t < 2200 else need(v(t), 3))
    over = eng(lambda t: min(3500, need(60, 4) + max(0, t - 1300) * 3.5) if t < 1800 else 3500 - 1.6 * (t - 1800))
    r, ls, rec = ds_run(exe, tmp, 'over', ds_scenario(3400, v, over, gears, thr, brk))
    d = ls[0] if len(ls) == 1 else {}
    check(r.returncode == 0 and d.get('ab') == '4->3' and d.get('grade') == 'over' and d.get('rule') == 'fall' and d.get('shown') == '1'
          and d.get('f_ms') == '-250' and d.get('t_ms') == '-150' and int(d.get('mid', '0')) > 250 and d.get('ht') == '1'
          and abs(float(d.get('need', 0)) - need(v(2100), 3)) < 3,
          f'heel-and-toe, blip falling free above the need at take-up: OVER, the fall found (F 2.1 s, T 2.2 s) ({d})')
    check(r.stdout.strip() == f'shown [[{(1000000 + 2350) // 100},4,3,1]]',
          f'the frame entry [slot where 3rd appeared, 4, 3, grade 1 = over] ({r.stdout.strip()})')
    check(int(d.get('peak', 0)) in (3500, 3502) and d.get('gap_ms') == '1340', f'peak and gap kept in the log ({d.get("peak")}, {d.get("gap_ms")})')
    rows = re.findall(r'ds 1 ([-+]\d+) g=(-?\d+) e=\d+ rpm=(\d+) v=[\d.]+ thr=[\d.]+ brk=[\d.]+((?: \*\w+)*)', rec)
    marks = {m[3].strip(): int(m[0]) for m in rows if m[3]}
    check(rows and int(rows[0][0]) == -2300 and int(rows[-1][0]) == 1000 and len(rows) == 67 and
          marks == {'*leave': -1300, '*F': -250, '*T': -150},
          f'record: 1 s before 4th was left to 1 s after 3rd, every 50 ms; leave, F and T marked ({len(rows)} rows, {marks})')
    # the revs held where the road speed will need them at take-up, pedal closed from 1.7 s: OK
    thr_ok = lambda t: 30 if 1300 <= t <= 1700 else 0
    r, ls, rec = ds_run(exe, tmp, 'match', ds_scenario(3400, v, eng(lambda t: need(45, 3)), gears, thr_ok, brk))
    d = ls[0] if len(ls) == 1 else {}
    check(d.get('grade') == 'ok' and d.get('rule') == 'none' and d.get('shown') == '1' and int(d.get('near', 999)) <= 150 and
          r.stdout.strip().endswith(',4,3,3]]'), f'blip that ends at the need at take-up: OK, grade 3 ({d}, {r.stdout.strip()})')
    lg = open(os.path.join(tmp, 'dslog_match')).read()
    check(re.search(r' downshift summary shown=1 ok=1 over=0 under=0 unknown=0 car_slow=0 est=0 rej_idle=0 rej_stop=0 rej_nodata=0\n', lg) is not None,
          'the report period\'s summary: shown (by grade), the car\'s too slow to show, estimated, rejected (by reason)')
    # the idling engine (800 rpm, clutch out) while the car coasts from 35 to 12 km/h: the estimate walks down the
    # ratios with the need at the idle speed (all 47 "ok" of the 2026-11-24 drive): rejected as idle, never graded
    vc = lambda t: 35 - 23 * t / 8000
    r, ls, rec = ds_run(exe, tmp, 'idlecoast', ds_scenario(8000, vc, lambda t: 800, []))
    lg = open(os.path.join(tmp, 'dslog_idlecoast')).read()
    m = re.search(r' downshift summary shown=0 ok=0 over=0 under=0 unknown=0 car_slow=0 est=0 rej_idle=(\d+) rej_stop=0 rej_nodata=0\n', lg)
    check(len(ls) >= 2 and all(x.get('rej') == 'idle' and x.get('grade') == 'unknown' and float(x['need']) < 1000 for x in ls) and
          m is not None and int(m.group(1)) == len(ls), f'idle coast-down through the ratios: every candidate rej=idle, counted as such ({[(x["ab"], x.get("need"), x.get("rej")) for x in ls]})')
    # the car's gear does the same (it is ratio-derived on this car): 4 -> 3 at 18 km/h, rpm at the need (919), no take-up
    v18 = lambda t: 18.0
    r, ls, rec = ds_run(exe, tmp, 'idlecar', ds_scenario(2500, v18, lambda t: need(18, 4) if t < 800 else need(18, 3), [(0, 4), (810, 0), (1550, 3)]))
    d = ls[0] if len(ls) == 1 else {}
    check(d.get('rej') == 'idle' and d.get('shown') == '0' and r.stdout.strip() == 'shown []', f'car gear 4 -> 3 needing 919 rpm, no take-up: idle, not shown ({d})')
    # the same at 100 km/h at take-up (need above 5,000 rpm): still OK
    vh = lambda t: v(t) + 55
    mh = lambda t: need(vh(t), 4) if t < 1000 else (need(100, 3) if t < 2200 else need(vh(t), 3))
    r, ls, rec = ds_run(exe, tmp, 'matchhigh', ds_scenario(3400, vh, mh, gears, thr_ok, brk))
    d = ls[0] if len(ls) == 1 else {}
    check(d.get('grade') == 'ok' and d.get('shown') == '1', f'matched at 5,100 rpm: OK ({d})')
    # no blip: the free engine at 1900, the clutch pulls it up to 2300: UNDER
    under = eng(lambda t: 1900)
    r, ls, rec = ds_run(exe, tmp, 'under', ds_scenario(3400, v, under, gears, brk_of=brk))
    d = ls[0] if len(ls) == 1 else {}
    check(d.get('grade') == 'under' and int(d.get('mid', '0')) < -250 and d.get('shown') == '1' and r.stdout.strip().endswith(',4,3,2]]'),
          f'too little blip: UNDER, grade 2 ({d})')
    # the same with rpm and speed updated 50 ms apart, every other tick 3 ms late, or under hard braking with the
    # rpm and speed updated at different phases: still UNDER
    for name, txt in (('under_off', ds_scenario(3400, v, under, gears, brk_of=brk, rpm_phase=0, v_phase=50)),
                      ('under_jit', ds_scenario(3400, v, under, gears, brk_of=brk, rpm_phase=0, v_phase=50, jitter=3))):
        r, ls, rec = ds_run(exe, tmp, name, txt)
        d = ls[0] if len(ls) == 1 else {}
        check(d.get('grade') == 'under', f'too little blip, {name}: still UNDER ({d})')
    vb = lambda t: 81 - 30 * t / 1000
    ub = lambda t: need(vb(t), 4) if t < 1000 else (1900 if t < 1200 else need(vb(t), 3))
    for rph, vph in ((1, 0), (25, 0), (49, 0), (0, 1), (0, 25), (0, 49)):
        r, ls, rec = ds_run(exe, tmp, f'phase{rph}_{vph}', ds_scenario(2400, vb, ub, [(0, 4), (1010, 0), (1350, 3)], rpm_phase=rph, v_phase=vph))
        d = ls[0] if len(ls) == 1 else {}
        check(d.get('grade') == 'under' and d.get('shown') == '1', f'hard braking, rpm / speed updated at {rph} / {vph} ms: UNDER ({d})')
    # the pedal held open through the take-up: the step may be the driver's: unknown, still shown
    r, ls, rec = ds_run(exe, tmp, 'pedalheld', ds_scenario(3400, v, under, gears, lambda t: 30 if 1300 <= t <= 2300 else 0, brk))
    d = ls[0] if len(ls) == 1 else {}
    check(d.get('grade') == 'unknown' and d.get('shown') == '1' and r.stdout.strip().endswith(',4,3,0]]'),
          f'pedal held through the take-up: ?, grade 0, shown ({d})')
    # straight 4 -> 3 (no N): the window from where 4th stopped fitting
    r, ls, rec = ds_run(exe, tmp, 'direct', ds_scenario(3400, v, under, [(0, 4), (2350, 3)], brk_of=brk))
    d = ls[0] if len(ls) == 1 else {}
    check(d.get('grade') == 'under' and 1300 <= int(d.get('gap_ms', 0)) <= 1400,
          f'straight 4 -> 3 without N: the same result, the window from where 4th stopped fitting ({d})')
    # replay uses the calibration in the state file, as the car does
    st = os.path.join(tmp, 'ds_state26'); open(st, 'w').write('k_rpm_per_kmh 26.0000 brk_g_per_count 0\n')
    r, ls, rec = ds_run(exe, tmp, 'k26', ds_scenario(3400, v, under, gears, brk_of=brk), state=st)
    d = ls[0] if len(ls) == 1 else {}
    check(r.returncode == 0 and d and abs(int(d['need']) - float(d['v']) * 26 * 2.035) < 4, f'replay with the learned factor from the state file ({d})')
    # the need uses the speed HELD at the reading (no interpolation): rpm on even ticks, speed on odd ones; no
    # take-up seen, so the need is the one at the arrival (1210 ms): the speed value of 1150 ms (25.5), not 24.6
    vs = lambda t: 60 - 30 * t / 1000
    freeze = lambda t: need(vs(t), 4) if t < 500 else 2500 + 2 * ((t // 100) % 2)
    r, ls, rec = ds_run(exe, tmp, 'held', ds_scenario(1600, vs, freeze, [(0, 4), (510, 0), (1210, 3)], rpm_phase=0, v_phase=50))
    d = ls[0] if len(ls) == 1 else {}
    check(d.get('rule') == 'none' and d.get('v') == '25.5', f'the speed held at the moment, not interpolated ({d.get("v")} vs 25.5)')
    # 9.8 km/h when 2nd is left between two ticks: a stop even though the next sample is 10.05
    vl = lambda t: 9.8 if t < 600 else 10.05 + (t - 600) * 0.01
    rl = lambda t: need(vl(t), 2) if t < 560 else (900 if t < 1100 else need(vl(t), 1))
    r, ls, rec = ds_run(exe, tmp, 'leaveslow', ds_scenario(1800, vl, rl, [(0, 2), (560, 0), (1250, 1)]))
    d = ls[0] if len(ls) == 1 else {}
    check(d.get('rej') == 'stop' and d.get('shown') == '0', f'below 10 km/h when the old gear was left: a stop ({d})')
    # below 10 km/h exactly at the gear signal: still a stop
    vs2 = lambda t: 20 - 10.5 * t / 1000        # 10.55 at 900, 9.5 at 1000 (the gear signal)
    st2 = lambda t: need(vs2(t), 2) if t < 300 else (700 if t < 600 else need(vs2(t), 1))
    r, ls, rec = ds_run(exe, tmp, 'stoparr', ds_scenario(1500, vs2, st2, [(0, 2), (310, 0), (1000, 1)]))
    d = ls[0] if len(ls) == 1 else {}
    check(d.get('rej') == 'stop', f'speed under 10 km/h at the gear signal itself: rejected as a stop ({d})')
    # stop and pull away: 2 -> 0 down to 0 km/h -> 1 when rolling again: not a downshift
    vr = lambda t: max(0.0, 14 - 14 * t / 800) if t < 1800 else 8 * (t - 1800) / 1000
    rr = lambda t: need(vr(t), 2) if t < 300 else (800 if t < 2300 else need(vr(t), 1))
    r, ls, rec = ds_run(exe, tmp, 'relaunch', ds_scenario(3500, vr, rr, [(0, 2), (310, 0), (2700, 1)]))
    d = ls[0] if len(ls) == 1 else {}
    check(d.get('rej') == 'stop' and d.get('shown') == '0' and r.stdout.strip() == 'shown []', f'stop and pull away (2->0->1): rejected ({d})')
    check(re.search(r'^\d+ downshift 2->1 .*rej=stop t=\d+\n(\d+ ds \d+ [-+]\d+ g=-?\d+ e=\d+ rpm=\d+ v=[\d.]+ thr=[\d.]+ brk=[\d.]+.*\n){20,}', rec, re.M)
          is not None and ' *leave' in rec, 'the reject is recorded too: header and rows to the .ds file')
    # no rpm through the shift: nodata
    v60 = lambda t: 60.0
    r, ls, rec = ds_run(exe, tmp, 'norpm', ds_scenario(3000, v60, lambda t: need(60, 4) if t < 900 else None, [(0, 4), (1010, 0), (2100, 3)]))
    d = ls[0] if len(ls) == 1 else {}
    check(d.get('rej') == 'nodata' and d.get('shown') == '0', f'no rpm reading in the window: nodata ({d})')
    # a missing speed value or paused sampling in the window: logged, still shown
    r, ls, rec = ds_run(exe, tmp, 'vgap', ds_scenario(3000, lambda t: None if 1400 <= t < 1500 else 60.0,
                                                      lambda t: need(60, 4) if t < 1000 else (2800 if t < 2000 else need(60, 3)),
                                                      [(0, 4), (1010, 0), (2100, 3)]))
    d = ls[0] if len(ls) == 1 else {}
    check('rej' not in d and d.get('shown') == '1', f'a gap in the speed feed: still shown ({d})')
    txt = ds_scenario(3000, v60, lambda t: need(60, 4) if t < 1000 else (1900 if t < 2200 else need(60, 3)), [(0, 4), (1010, 0), (2300, 3)])
    txt = '\n'.join(l for l in txt.splitlines() if not (l.startswith('s ') and 1001350 <= int(l.split()[1]) < 1002150)) + '\n'
    r, ls, rec = ds_run(exe, tmp, 'paused', txt)
    d = ls[0] if len(ls) == 1 else {}
    check('rej' not in d and d.get('paused') == '1' and d.get('shown') == '1', f'sampling paused during the shift: logged paused=1, shown ({d})')
    # clutch down 3.5 s before 3rd at 50 km/h: shown (no time limit any more)
    v50 = lambda t: 50.0
    r, ls, _ = ds_run(exe, tmp, 'gap', ds_scenario(5500, v50, lambda t: need(50, 4) if t < 800 else (1200 if t < 4300 else need(50, 3)),
                                                  [(0, 4), (810, 0), (4400, 3)]))
    d = ls[0] if len(ls) == 1 else {}
    check('rej' not in d and d.get('shown') == '1' and d.get('gap_ms') == '3590', f'3.6 s from leaving 4th to 3rd: still shown ({d})')
    # slow 3 -> 1 at 8 km/h (a stop) and 3 -> 2 at 12 km/h (under 15 km/h): logged, not shown
    v8 = lambda t: 8.0
    r1, ls1, _ = ds_run(exe, tmp, 'slow31', ds_scenario(2500, v8, lambda t: need(8, 3) if t < 800 else (1100 if t < 1400 else need(8, 1)),
                                                         [(0, 3), (810, 0), (1550, 1)]))
    v12 = lambda t: 12.0
    r2, ls2, _ = ds_run(exe, tmp, 'slow32', ds_scenario(2500, v12, lambda t: need(12, 3) if t < 800 else (950 if t < 1400 else need(12, 2)),
                                                         [(0, 3), (810, 0), (1550, 2)]))
    # (3 -> 2 at 12 km/h needs 901 rpm, no take-up: the idle coast-down rule)
    check(len(ls1) == 1 and ls1[0].get('shown') == '0' and len(ls2) == 1 and ls2[0].get('shown') == '0' and ls2[0].get('rej') == 'idle' and
          r1.stdout.strip() == 'shown []' and r2.stdout.strip() == 'shown []', f'slow downshifts logged, not shown ({ls1}, {ls2})')
    # many shifts in one replay: the line quota follows the replay's clock like the 2-minute report
    lines = []
    for i in range(70):
        for l in ds_scenario(2950, v60, lambda t: need(60, 4) if t < 1000 else (2800 if t < 2000 else need(60, 3)),
                             [(0, 4), (1010, 0), (2100, 3)]).splitlines():
            kk, tt, *rest = l.split()
            lines.append(' '.join([kk, str(int(tt) + i * 3000)] + rest))
    r, ls, rec = ds_run(exe, tmp, 'many', '\n'.join(lines) + '\n')
    check(len(ls) == 70, f'70 shifts 3 s apart: all logged (the quota resets every report period) ({len(ls)})')
    # no car gear (no page): the estimate from rpm / speed drives the same rules, logged as src=est, never shown
    r, ls, rec = ds_run(exe, tmp, 'est', ds_scenario(3400, v, over, []))
    d = ls[0] if ls else {}
    check(d.get('ab') == '4->3' and d.get('src') == 'est' and all(x.get('shown') == '0' for x in ls) and r.stdout.strip() == 'shown []',
          f'without the car gear: the estimate drives the same rules, logged only ({ls})')
    check(re.search(r'ds \d+ [-+]\d+ g=-1 e=4 ', rec) is not None, 'record rows carry both gears (car -1, estimate)')
    # boundary of the fall rule (faster than 1.3 x the free decay + 20 rpm): at 60 km/h the free engine waits
    # above the need (3065), then lands on it in one 100 ms step of m x free + 20
    for m, take in ((1.2, False), (1.4, True)):
        rf = (3085 + 100 * m) / (1 - 0.02 * m)       # rf - 3065 = m x (100 + 0.02 rf) + 20
        fr = lambda t, rf=rf: need(60, 4) if t < 1000 else (rf + 2 * ((t // 100) % 2) if t < 1500 else need(60, 3))   # 1400: rf
        r, ls, rec = ds_run(exe, tmp, f'fall{m}', ds_scenario(2700, v60, fr, [(0, 4), (1010, 0), (1650, 3)]))
        d = ls[0] if len(ls) == 1 else {}
        check((d.get('rule') == 'fall' and d.get('t_ms') == '-150') if take else (d.get('rule') == 'none' and d.get('grade') == 'ok'),
              f'a fall of {m} x the free decay (+20): ' + ('a take-up' if take else 'a free engine, not a take-up') + f' ({d})')
    # boundary of the pedal window (400 ms): the pedal open to 1.5 s, the free engine rising 150 per update from
    # 1500, then a rise of 200 X ms after the pedal closed (not faster than the steps before by 80: not rise-accel),
    # and the take-up 100 ms later. At 350 ms the rise is still the pedal's (T is the take-up after it); at 450 ms
    # it is the clutch (T is the rise)
    for x, clutch in ((350, False), (450, True)):
        R = 1500 + x
        pr = lambda t, R=R: need(60, 4) if t < 1000 else (1500 + 150 * ((t - 1050) // 100) if t < R else
                                                           (1500 + 150 * ((R - 1150) // 100) + 200 if t < R + 100 else need(60, 3)))
        r, ls, rec = ds_run(exe, tmp, f'pedal{x}', ds_scenario(R + 1200, v60, pr, [(0, 4), (1010, 0), (R + 150, 3)],
                                                               lambda t: 30 if 1000 <= t <= 1500 else 0, rpm_phase=50))
        d = ls[0] if len(ls) == 1 else {}
        check(d.get('rule') == 'rise' and d.get('t_ms') == ('-150' if clutch else '-50'),
              f'a rise {x} ms after the pedal closed: ' + ('the clutch' if clutch else 'the pedal') + f' ({d})')


def downshift_replay_test(exe, tmp):
    """The 14 page-open downshifts of the 2026-11-07 drive (tests/meters_ds_14.txt: their .ds records), replayed
    with the k the daemon had then: the grades the rules were chosen for."""
    expect = {717446: 'over', 723507: 'over', 6077483: 'over', 10587222: 'under',
              1449311: 'ok', 3167587: 'ok', 3629877: 'ok', 9215319: 'ok', 9219765: 'ok', 10585961: 'ok',
              1200059: 'unknown', 6264122: 'unknown', 10199268: 'unknown', 10201250: 'unknown'}
    code = {'unknown': 0, 'over': 1, 'under': 2, 'ok': 3}
    evs, k = [], None
    for l in open(os.path.join(REPO, 'tests', 'meters_ds_14.txt')):
        p = l.split()
        if not p or p[0] == '#':
            continue
        if p[0] == 'k':
            k = float(p[2])
        elif p[1] == 'downshift':
            kv = dict(x.split('=', 1) for x in p[3:] if '=' in x)
            a, b = map(int, p[2].split('->'))
            evs.append(dict(a=a, b=b, arr=int(kv['t']), gap=int(kv['gap_ms']), k=k, rows={}))
        elif p[1] == 'ds':
            evs[-1]['rows'].setdefault(int(p[3]), dict(x.split('=', 1) for x in p[4:] if '=' in x))
    got = {}
    for e in evs:   # the car's gear: a, 0 when a was left (gap_ms before b), b at the arrival
        rows = sorted(e['rows'].items())
        gs = [(e['arr'] - e['gap'], 0), (e['arr'], e['b'])]
        out = [f'g {e["arr"] + rows[0][0] - 1} {e["a"]}']
        for off, f in rows:
            while gs and gs[0][0] <= e['arr'] + off:
                out.append('g %d %d' % gs.pop(0))
            out.append(f's {e["arr"] + off} {f["rpm"]} {f["v"]} {f["thr"]} {f["brk"]}')
        st = os.path.join(tmp, f'ds14_state_{e["arr"]}'); open(st, 'w').write(f'k_rpm_per_kmh {e["k"]:.4f} brk_g_per_count 0\n')
        r, ls, rec = ds_run(exe, tmp, f'real{e["arr"]}', '\n'.join(out) + '\n', state=st)
        car = [d for d in ls if d.get('src') == 'car']
        d = car[0] if len(car) == 1 else {}
        got[e['arr']] = d.get('grade')
        ok = (d.get('grade') == expect.get(e['arr']) and d.get('shown') == '1' and 'rej' not in d and
              r.stdout.strip().endswith(f',{e["a"]},{e["b"]},{code[expect.get(e["arr"], "unknown")]}]]'))
        check(ok, f'real downshift t={e["arr"]} {e["a"]}->{e["b"]}: {expect.get(e["arr"])} ({d.get("grade")} {d.get("rule")} mid={d.get("mid")} near={d.get("near")})')
    check(len(evs) == 14 and got == expect, f'the 14 real downshifts: 3 over, 1 under, 6 ok, 4 unknown ({got})')

def background_test(exe, tmp):
    """Without a page the daemon samples as soon as the SMDB is ready (looked for every 2 s): a page opened
    later gets a full history. The state file is not written before start + --idle-after-ms (the boot)."""
    def start(name, idle, report=None):
        shm = os.path.join(tmp, 'smdb_' + name); log = os.path.join(tmp, 'log_' + name)
        s = socket.socket(); s.bind(('127.0.0.1', 0)); port = s.getsockname()[1]; s.close()
        args = [exe, '--shm', shm, '--port', str(port), '--log', log, '--state', os.path.join(tmp, 'st_' + name),
                '--pid', os.path.join(tmp, 'pid_' + name), '--dbus', os.path.join(tmp, 'nobus'), '--idle-after-ms', idle]
        if report:
            args += ['--report-ms', report]
        return shm, log, port, subprocess.Popen(args)
    def make_db(shm):
        db = Smdb(shm)
        db.vals.update({'VehicleSpeed': 3000, 'EngineSpeed': 1725, 'YawRate': 2047, 'AccelPedalPosition': 123,
                        'BrakePressure': 252, 'EngClnt_Te_Actl': 128, 'LongitudinalAccelerometer_Qf': 1,
                        'LateralAccelaration_Qf': 1})
        db.write()
        return db
    def stop(d):
        d.terminate()
        try:
            d.wait(3)
        except subprocess.TimeoutExpired:
            d.kill()
    def history(port, key):
        w = Ws(port, key=key)
        h = w.json(hist=True)
        ok = h is not None and h.get('hist') == 1
        thr = [int(h['thr'][i:i + 2], 16) for i in range(0, 1200, 2)] if ok else []
        brk = [int(h['brk'][i:i + 2], 16) for i in range(0, 1200, 2)] if ok else []
        return w, h, thr, brk
    # SMDB there from the start: sampled at once, whatever the boot delay for flash writes
    def first_page(idle, name, attempt=None):
        make_db(os.path.join(tmp, 'smdb_' + name))
        shm, log, port, d = start(name, idle)
        try:
            ready = re.compile(r'smdb ready \d+ ms after start: sampling without a page')
            deadline = time.monotonic() + STALL_SECONDS
            while not os.path.exists(log) or not ready.search(open(log).read()):
                if d.poll() is not None or time.monotonic() >= deadline:
                    raise AssertionError(f'{name}: SMDB did not become ready, rc={d.poll()}')
                time.sleep(0.05)
            def drive():
                for k in range(20):   # driving with no page open: an idling engine jitters
                    poke(shm, 'EngineSpeed', 1725 + (k % 2)); time.sleep(0.1)
            if attempt:
                daemon_cpu_sample(attempt, 'background sampling', d.pid, 0.3, drive)
            else:
                drive()
            w, h, thr, brk = history(port, 'PPPPPPPPPPPPPPPPPPPPPP==')
            check(h is not None and h.get('hist') == 1 and thr[-15:].count(12) >= 10 and brk[-15:].count(33) >= 10,
                  f'{name}: no page, SMDB ready: sampled, the first page gets the history ({thr[-15:]})')
            if attempt:
                check(not os.path.exists(os.path.join(tmp, 'st_' + name)), 'no page, no change: state file not written')
            j = wait_for(w, lambda j: 'thr' in j, 3)
            check(j is not None, f'{name}: frames as usual once a page is open')
            w.s.close()
            check(d.poll() is None, f'{name}: daemon running')
        finally:
            stop(d)
    physical_attempts(lambda attempt: first_page('0', f'bg_{attempt.number}', attempt))
    first_page('100000', 'boot')
    # no SMDB at start: nothing sampled; it appears later and is found within the 2 s poll
    shm, log, port, d = start('late', '100000')
    try:
        time.sleep(1.0)
        check('smdb ready' not in (open(log).read() if os.path.exists(log) else ''), 'late: no SMDB, not ready')
        make_db(shm)
        for _ in range(40):
            time.sleep(0.1)
            if 'smdb ready' in open(log).read():
                break
        check('smdb ready' in open(log).read(), 'late: the SMDB is found by the 2 s poll without a page')
        for k in range(15):
            poke(shm, 'EngineSpeed', 1725 + (k % 2)); time.sleep(0.1)
        w, h, thr, brk = history(port, 'OOOOOOOOOOOOOOOOOOOOOO==')
        check(h is not None and h.get('hist') == 1 and thr[-10:].count(12) >= 6, f'late: sampled from then on ({thr[-10:]})')
        w.s.close()
    finally:
        stop(d)
    # state file: no flash write during the boot delay, written after it (report every 300 ms here)
    for idle, name, want in (('100000', 'flashboot', False), ('0', 'flashok', True)):
        make_db(os.path.join(tmp, 'smdb_' + name))   # there before the start: ready at once
        shm, log, port, d = start(name, idle, '300')
        try:
            for k in range(15):
                poke(shm, 'EngineSpeed', 1725 + (k % 2)); time.sleep(0.1)
            text = open(log).read()
            st = os.path.exists(os.path.join(tmp, 'st_' + name))
            check('stats thr_raw_max=' in text and st == want,
                  f'{name}: reports logged; state file {"written" if want else "not written during the boot delay"} ({st})')
            w = Ws(port, key='SSSSSSSSSSSSSSSSSSSSSS==')
            w.send_text('{"set":1,"shift":5000}')
            time.sleep(0.4)
            w.s.close(); time.sleep(0.3)
            sp = os.path.join(tmp, 'st_' + name)
            got = os.path.exists(sp) and 'shift 5000' in open(sp).read()
            check(got == want, f'{name}: a setting from the page {"saved" if want else "not written during the boot delay"} ({got})')
        finally:
            stop(d)
        if not want:
            check(not os.path.exists(os.path.join(tmp, 'st_' + name)), f'{name}: stopped during the boot delay: no state-file write')


def fuel_chart_test(exe):
    """Use the daemon's real minute length without coupling the writer to WebSocket reads."""
    r = subprocess.run([exe], capture_output=True, text=True, check=True)
    before, after = (json.loads(line) for line in r.stdout.splitlines())
    minutes = list(range(6, 35))
    check(before['bars'] == minutes + [None] and after['bars'] == minutes + [35],
          f'30 one-minute bars in order, with a 900 ms writer pause and a new current minute ({after["bars"]})')
    check(before['coarse'] == after['coarse'] == [None] * 4 + [0.0, 3.5],
          f'coarse history includes five idle minutes and the last partial five-minute block ({after["coarse"]})')


def fuel_cut_test(exe, tmp):
    log = os.path.join(tmp, 'log_fuel_cut')
    r = subprocess.run([exe, log], capture_output=True, text=True, check=True)
    cuts, odo = map(int, r.stdout.split())
    with open(log) as f:
        rows = sum(' fuel cut t=' in line for line in f)
    check(cuts == rows == 2,
          f'one cut count and row per fuel pause, even across the speed threshold (cuts={cuts} rows={rows})')
    check(odo == 10, f'only above-threshold distance contributes to CUT (cut_odo={odo})')
    r = subprocess.run([exe, log, 'threshold'], capture_output=True, text=True, check=True)
    states = tuple(map(int, r.stdout.split()))
    check(states == (0, 1, 0), f'CUT at 1499 ms, 1500 ms and fuel return: {states}')


def fuel_test(exe, tmp):
    """FUEL: the counters from the SMDB, the values, the fuel cut, TOTAL AVG from the stock EEM copy,
    and the calibration log. Reports every 3 s."""
    shm = os.path.join(tmp, 'smdb_fuel'); hshm = os.path.join(tmp, 'smdb_fuel_hist'); vshm = os.path.join(tmp, 'smdb_fuel_vdm')
    log = os.path.join(tmp, 'log_fuel')
    db = Smdb(shm)
    db.vals.update({'VehicleSpeed': 6000, 'EngineSpeed': 1000, 'YawRate': 2047, 'AccelPedalPosition': 150,
                    'BrakePressure': 152, 'EngClnt_Te_Actl': 128, 'LongitudinalAccelerometer_Qf': 1, 'LateralAccelaration_Qf': 1})
    db.write()   # FuelPulse and Odocount still the database default 0
    hdb = Smdb(hshm, ['TotIstpTime', 'HVD_CumAvgFuelEff_curr']); hdb.vals['HVD_CumAvgFuelEff_curr'] = 794; hdb.write()
    vdb = Smdb(vshm, ['PID_Drv1AmntFuel_curr', 'PID_Drv1Dstnc_curr', 'Drv1AvlFuelE'])
    vdb.vals.update({'PID_Drv1AmntFuel_curr': 1234, 'PID_Drv1Dstnc_curr': 567, 'Drv1AvlFuelE': 89}); vdb.write()
    s = socket.socket(); s.bind(('127.0.0.1', 0)); port = s.getsockname()[1]; s.close()
    d = subprocess.Popen([exe, '--shm', shm, '--shm-history', hshm, '--shm-vdm', vshm, '--port', str(port), '--log', log,
                          '--state', os.path.join(tmp, 'st_fuel'), '--pid', os.path.join(tmp, 'pid_fuel'),
                          '--dbus', os.path.join(tmp, 'nobus'), '--idle-after-ms', '0', '--report-ms', '3000'])
    ctr = {'f': 0, 'o': 0, 'k': 0}   # the ECU's rolling counters: 0..254, then 0 (the stock trip code wraps at 255)
    shown = {'f': 0, 'o': 0}         # what VDM wrote

    def step(df, do, rpm=1000, speed=6000):
        """100 ms of driving; the yaw jitters like a live feed"""
        for key, dv in (('f', df), ('o', do)):
            ctr[key] = (ctr[key] + dv) % 255
            shown[key] = ctr[key]
        ctr['k'] += 1
        poke(shm, 'YawRate', 2047 + (ctr['k'] % 2)); poke(shm, 'EngineSpeed', rpm); poke(shm, 'VehicleSpeed', speed)
        poke(shm, 'FuelPulse', shown['f']); poke(shm, 'Odocount', shown['o'])
        time.sleep(0.1)

    def drain_fuel(ws):
        """the newest FUEL message already received (None if none)"""
        last = None
        while True:
            op, data = ws.frame(timeout=0.01)
            if op is None:
                return last
            if op == 1:
                j = json.loads(data)
                if 'fuel' in j:
                    last = j

    def fuel_msg(ws):
        """the next FUEL message made after this call"""
        drain_fuel(ws)
        end = time.time() + 3
        while time.time() < end:
            j = ws.json(fuel=True)
            if j is not None and 'fuel' in j:
                return j
        return None
    try:
        ws = Ws(port, key='UUUUUUUUUUUUUUUUUUUUUU==', starting=d)
        f0 = fuel_msg(ws)
        check(f0 is not None and f0['avg'] is None and f0['used'] is None and f0['dist'] is None and f0['inst'] is None and
              f0['cutpct'] is None and isinstance(f0['up'], int) and f0['bars'] == [None] * 30 and f0['coarse'] == [None] * 6,
              f'FUEL before the counters move: no values, uptime only ({f0})')
        check(f0 is not None and f0['total'] is not None and abs(f0['total'] - 10000 / 794) < 0.01,
              f'TOTAL AVG from the stock EEM copy: raw 794 -> 12.59 km/L ({f0 and f0["total"]})')
        # the writer's first values (default 0 -> 137 / 40) are a baseline, not 137 counts
        # parked, idling: the Odocount stays at the database default; the fuel counts from its first change
        ctr['f'] = 137
        for _ in range(10):
            step(1, 0, speed=0)
        fi = fuel_msg(ws)
        check(fi is not None and fi['used'] is not None and abs(fi['used'] * 5000 - 9) < 0.5 and fi['avg'] == 0.0 and fi['dist'] == 0.0,
              f'parked at the start: fuel counted from its first change (9 of 10 counts), no distance ({fi and (fi["used"], fi["avg"])})')
        ctr['o'] = 40   # the writer's first Odocount: a baseline, not 40 counts
        f1 = None
        for i in range(170):   # 17 s: 10 fuel counts and 80 odo counts a second (~57 km/h, 7.94 km/L)
            step(1, 8)
            if i >= 158:
                f1 = drain_fuel(ws) or f1   # a message from while driving
        want = (80 * 0.2 / 1000) / (10 / 5000)   # 0.2 m and 0.2 mL a count: km/L = odo counts / fuel counts (the stock ratio)
        used_counts = f1['used'] * 5000 if f1 and f1['used'] is not None else -1
        odo_counts = f1['dist'] * 1000 / 0.2 if f1 and f1['dist'] is not None else -1
        check(f1 is not None and 165 <= used_counts <= 185 and abs(odo_counts - (used_counts - 9 - 1) * 8) <= 16,
              f'USED and DISTANCE from the counters ({used_counts:.0f} fuel, {odo_counts:.0f} odo counts)')
        check(f1 is not None and abs(f1['avg'] - odo_counts / used_counts) < 0.05 and 7.2 < f1['avg'] < 7.9,
              f'DRIVE AVG = all distance / all fuel, the idle included ({f1 and f1["avg"]})')
        check(f1 is not None and f1['inst'] is not None and abs(f1['inst'] - want) < 0.5, f'INSTANT over the last seconds ({f1 and f1["inst"]} vs {want:.2f})')
        check(f1 is not None and f1['cutpct'] == 0.0, f'CUT 0 % without a cut ({f1 and f1["cutpct"]})')
        # fuel cut: no fuel count for 1.5 s while moving above 1200 rpm and 15 km/h, the Odocount advancing
        ws.latest()
        cut_seen = False
        deadline = time.monotonic() + STALL_SECONDS
        while time.monotonic() < deadline:
            step(0, 8, rpm=1000)
            j = ws.latest()
            if j and j.get('cut') == 1:
                cut_seen = True
                break
        check(cut_seen, 'the live page reports CUT while fuel stays constant and the odo advances')
        for _ in range(5):
            step(0, 8, rpm=1000)
        step(1, 8, rpm=1000)
        j = wait_for(ws, lambda j: j.get('cut') == 0, 0.5)
        check(j is not None and j['cut'] == 0, 'the next fuel count ends the CUT at once')
        lg = open(log).read()
        m = re.search(r'fuel cut t=(\d+)-(\d+) dur=(\d+) nofuel=(\d+) rpm=2000->2000 v=60\.0->60\.0 gear=-?\d+ pedal=15->15 end=fuel', lg)
        check(m is not None and int(m.group(4)) >= 1500, f'the CUT episode is logged with its ends ({m and m.group(0)})')
        f2 = fuel_msg(ws)
        check(f2 is not None and f2['cutpct'] is not None and 1.0 < f2['cutpct'] < 20.0, f'CUT %: distance in the cut / all distance ({f2 and f2["cutpct"]})')
        # the cut needs more than 900 rpm (1,200 until v1.6.4: on the 2026-11-24 drive the counter stayed silent in gear
        # down to 750-794 rpm, and stalls starting at 1,160-1,198 rpm were left out of CUT)
        def silent(raw, n):
            seen = False
            for _ in range(n):
                step(0, 8, rpm=raw)
                j = ws.latest()
                seen = seen or bool(j and j.get('cut') == 1)
            return seen
        for _ in range(5):
            step(1, 8, rpm=585)
        got_cut = silent(585, 22)
        step(1, 8, rpm=585); step(1, 8, rpm=585)
        lg = open(log).read()
        check(got_cut and re.search(r'fuel cut t=\d+-\d+ dur=\d+ nofuel=\d+ rpm=1170->1170 v=60\.0->60\.0 .* end=fuel', lg) is not None,
              'a CUT at 1170 rpm (a stall before v1.6.5)')
        # below 900 rpm: a stall, logged, no CUT
        for _ in range(5):
            step(1, 8, rpm=430)
        got_cut = silent(430, 22)
        step(1, 8, rpm=430); step(1, 8, rpm=430)
        lg = open(log).read()
        check(not got_cut and re.search(r'fuel stall t=\d+-\d+ dur=\d+ nofuel=\d+ rpm=860->860 v=60\.0->60\.0 .* end=fuel', lg) is not None,
              'no CUT at 860 rpm; the stall is logged')
        # a cut that our rpm limit ends while the counter stays silent: the tail is logged when the fuel comes back,
        # with the rpm it came back at (the car's own resume rpm)
        for _ in range(5):
            step(1, 8, rpm=1000)
        got_cut = silent(1000, 20)
        silent(440, 5); silent(400, 5)
        step(1, 8, rpm=395); step(1, 8, rpm=395)
        lg = open(log).read()
        # (the two lines need not be next to each other: a report every 3 s can come between; the tail's ms grows
        # with the host's load, ten 100 ms steps at the least)
        c = re.search(r'fuel cut t=\d+-\d+ dur=\d+ nofuel=\d+ rpm=2000->880 .* end=rpm\n', lg)
        m = re.search(r'\d+ fuel cut_tail ms=(\d+) rpm=790 end=fuel\n', lg[c.end():]) if c else None
        check(got_cut and m is not None and 800 <= int(m.group(1)) <= 5000,
              f'a cut ended at the rpm limit, counter still silent: its tail logged with the resume rpm ({m and m.group(0)})')
        # a jump the counters cannot make in one read: a new start, not counted
        before = fuel_msg(ws)['used']
        step(100, 8)
        for _ in range(3):
            step(1, 8)
        after = fuel_msg(ws)['used']
        check((after - before) * 5000 < 8, f'an implausible step (100 counts) is not counted ({(after - before) * 5000:.1f} counts)')
        # the counters run 0..254: across the wrap each step is counted once (mod 255, not 256); a raw 255
        # (never written by VDM) is skipped, not a value
        b0 = fuel_msg(ws)
        for i in range(40):
            step(1, 8)
            if i == 20:   # a stray 255 (held 0.35 s so a slow emulated run reads it too): skipped
                poke(shm, 'FuelPulse', 255); time.sleep(0.35); poke(shm, 'FuelPulse', shown['f'])
        b1 = fuel_msg(ws)
        dodo = round((b1['dist'] - b0['dist']) * 1000 / 0.2) if b0 and b1 else -1
        dfuel = round((b1['used'] - b0['used']) * 5000) if b0 and b1 else -1
        check(dodo == 320 and dfuel == 40, f'across wraps (320 odo counts pass 254 -> 0): exactly 320 and 40 counted ({dodo}, {dfuel})')
        # stopped: INSTANT has no value, idle fuel is counted for the log
        for _ in range(25):
            step(1, 0, rpm=400, speed=0)
        f3 = fuel_msg(ws)
        check(f3 is not None and f3['inst'] is None and f3['avg'] is not None, f'stopped: INSTANT "--", DRIVE AVG kept ({f3 and f3["inst"]})')
        # TOTAL AVG: a new value in the stock copy; 0 (nothing stored) is no value
        poke(hshm, 'HVD_CumAvgFuelEff_curr', 800)
        for _ in range(12):
            step(1, 0, rpm=400, speed=0)
        f4 = fuel_msg(ws)
        check(f4 is not None and abs(f4['total'] - 12.5) < 0.01, f'TOTAL AVG follows the stock copy (800 -> 12.5) ({f4 and f4["total"]})')
        time.sleep(3.2)
        lg = open(log).read()
        check('fuel total raw=794 via smdb' in lg and 'fuel total raw=800 via smdb' in lg, 'TOTAL AVG raw changes logged')
        cf = re.findall(r'fuel ctr fuel n=(\d+) chg=(\d+) int=(\d+)/(\d+)/(\d+) max=(\d+) s254=(\d+) s255=(\d+) wraps=(\d+) wrap_int=(\d+) resync=(\d+)', lg)
        # 254 and the wrap after it can fall in neighbouring 3 s reports: each is checked over all of them
        check(cf and any(int(c[5]) == 254 for c in cf) and any(int(c[8]) >= 1 for c in cf) and sum(int(c[7]) for c in cf) >= 1 and
              all(int(c[5]) <= 254 for c in cf) and any(int(c[10]) >= 1 for c in cf),
              f'counter report: counts, change intervals, max 254, the skipped 255, wraps, resyncs ({cf[:2]})')
        check(re.search(r'fuel ctr odo n=\d+ chg=\d+ int=\d+/\d+/\d+ max=\d+', lg) is not None, 'odo counter report')
        mi = re.findall(r'fuel idle ms=(\d+) counts=(\d+) per_min=([\d.]+)', lg)
        check(any(int(x[0]) > 1000 and float(x[2]) > 100 for x in mi), f'idle fuel per minute at speed 0 ({mi})')
        check(re.search(r'fuel drive fuel=\d+ odo=\d+ L=[\d.]+ km=[\d.]+ cut_odo=\d+ cuts=\d+ stalls=\d+ dropped=0 total_raw=800 '
                        r'stock fuel=1234 dist=567 avl=89', lg) is not None,
              'drive report with the stock per-drive values (log only)')
        # the engine restarted with the CMU on: the car's drive total starts again, and so do the drive values
        before = fuel_msg(ws)
        poke(vshm, 'PID_Drv1AmntFuel_curr', 3)
        for _ in range(15):
            step(1, 8)
        fn = fuel_msg(ws)
        check(before is not None and fn is not None and before['used'] * 5000 > 200 and fn['used'] * 5000 < 20 and
              fn['up'] < 5 and before['up'] > 20 and 7.0 < fn['avg'] < 8.6,
              f'a new drive in the car (its fuel total 1234 -> 3): DRIVE AVG, USED and TIME start again '
              f'({before and (before["used"], before["up"])} -> {fn and (fn["used"], fn["up"], fn["avg"])})')
        check('fuel drive new: car trip fuel 1234 -> 3' in open(log).read(), 'the new drive is logged')
        # a fall from near 65535 to near 0 is the counter wrapping (if it is 16-bit), not a new drive
        poke(vshm, 'PID_Drv1AmntFuel_curr', 65400)
        for _ in range(15):
            step(1, 8)
        mid = fuel_msg(ws)
        poke(vshm, 'PID_Drv1AmntFuel_curr', 20)
        for _ in range(15):
            step(1, 8)
        fw = fuel_msg(ws)
        check(mid is not None and fw is not None and fw['up'] > mid['up'] and fw['used'] >= mid['used'] and
              'car trip fuel 65400 -> 20' not in open(log).read(),
              f'a 16-bit wrap 65400 -> 20 keeps the drive values ({mid and (mid["used"], mid["up"])} -> {fw and (fw["used"], fw["up"])})')
        # from above 65535 the counter is wider than 16 bits: a fall is a new drive again
        poke(vshm, 'PID_Drv1AmntFuel_curr', 70000)
        for _ in range(15):
            step(1, 8)
        poke(vshm, 'PID_Drv1AmntFuel_curr', 59)
        for _ in range(15):
            step(1, 8)
        check('fuel drive new: car trip fuel 70000 -> 59' in open(log).read(), 'a fall from 70000 (wider than 16 bits) -> 59 is a new drive')
        # a page opened later gets the FUEL values right after the TRACE history
        w2 = Ws(port, key='VVVVVVVVVVVVVVVVVVVVVV==')
        h = w2.json(hist=True)
        n2 = w2.json(fuel=True)
        check(h is not None and 'hist' in h and n2 is not None and 'fuel' in n2 and n2['avg'] is not None,
              'new page: the FUEL values come right after the history')
        w2.s.close()
        ws.s.close()
        check(d.poll() is None, 'FUEL: daemon running')
    finally:
        d.terminate()
        try:
            d.wait(3)
        except subprocess.TimeoutExpired:
            d.kill()


def fuel_no_odo_test(exe, tmp):
    """A database without Odocount: USED is counted, nothing that needs the distance gets a value."""
    shm = os.path.join(tmp, 'smdb_noodo'); log = os.path.join(tmp, 'log_noodo')
    db = Smdb(shm, [f for f in FIELDS if f != 'Odocount'])
    db.vals.update({'VehicleSpeed': 6000, 'EngineSpeed': 1000, 'YawRate': 2047, 'AccelPedalPosition': 150, 'FuelPulse': 10})
    db.write()
    s = socket.socket(); s.bind(('127.0.0.1', 0)); port = s.getsockname()[1]; s.close()
    d = subprocess.Popen([exe, '--shm', shm, '--shm-history', os.path.join(tmp, 'none_h'), '--shm-vdm', os.path.join(tmp, 'none_v'),
                          '--port', str(port), '--log', log, '--state', os.path.join(tmp, 'st_noodo'), '--pid', os.path.join(tmp, 'pid_noodo'),
                          '--dbus', os.path.join(tmp, 'nobus'), '--idle-after-ms', '0', '--minute-ms', '500'])
    try:
        time.sleep(0.3)
        for k in range(20):
            poke(shm, 'FuelPulse', 11 + k); poke(shm, 'YawRate', 2047 + (k % 2)); time.sleep(0.1)
        ws = Ws(port, key='WWWWWWWWWWWWWWWWWWWWWW==')
        f = None
        end = time.time() + 3
        while time.time() < end and f is None:
            j = ws.json(fuel=True)
            if j is not None and 'fuel' in j:
                f = j
        check(f is not None and f['used'] is not None and f['used'] > 0 and f['avg'] is None and f['dist'] is None and f['cutpct'] is None
              and f['inst'] is None and f['bars'] == [None] * 30, f'no Odocount: USED only, no distance values or bars ({f})')
        ws.s.close()
    finally:
        d.terminate()
        try:
            d.wait(3)
        except subprocess.TimeoutExpired:
            d.kill()


def fuel_gap_test(exe, tmp):
    """Gaps: an unwatched pause (page-only mode) gives no CUT from the time nobody looked; after the database
    is re-created INSTANT waits for three counted seconds instead of reaching across the gap."""
    def run(name, idle):
        shm = os.path.join(tmp, 'smdb_' + name)
        db = Smdb(shm)
        db.vals.update({'VehicleSpeed': 6000, 'EngineSpeed': 1000, 'YawRate': 2047, 'AccelPedalPosition': 150, 'FuelPulse': 3, 'Odocount': 5})
        db.write()
        s = socket.socket(); s.bind(('127.0.0.1', 0)); port = s.getsockname()[1]; s.close()
        d = subprocess.Popen([exe, '--shm', shm, '--shm-history', os.path.join(tmp, 'none_h'), '--shm-vdm', os.path.join(tmp, 'none_v'),
                              '--port', str(port), '--log', os.path.join(tmp, 'log_' + name), '--state', os.path.join(tmp, 'st_' + name),
                              '--pid', os.path.join(tmp, 'pid_' + name), '--dbus', os.path.join(tmp, 'nobus'), '--idle-after-ms', idle])
        return db, shm, port, d
    def stop(d):
        d.terminate()
        try:
            d.wait(3)
        except subprocess.TimeoutExpired:
            d.kill()
    c = {'f': 3, 'o': 5, 'k': 0}
    def step(shm, df, do):
        c['f'] = (c['f'] + df) % 255; c['o'] = (c['o'] + do) % 255; c['k'] += 1
        poke(shm, 'YawRate', 2047 + c['k'] % 2); poke(shm, 'FuelPulse', c['f']); poke(shm, 'Odocount', c['o'])
        time.sleep(0.1)
    # page-only mode: drive, close the page (no sampling), the car moves on; reopen with the fuel counter
    # unchanged and the Odocount advancing: no CUT before 1.5 s of watching
    db, shm, port, d = run('gapcut', '-1')
    try:
        ws = Ws(port, key='XXXXXXXXXXXXXXXXXXXXXX==', starting=d)
        for _ in range(15):
            step(shm, 1, 8)
        ws.s.close()
        time.sleep(2.5)
        step(shm, 0, 80)
        ws = Ws(port, key='YYYYYYYYYYYYYYYYYYYYYY==')
        t0, cut = time.time(), False
        while time.time() - t0 < 1.0:
            step(shm, 0, 8)
            j = ws.latest()
            cut = cut or (j is not None and j.get('cut') == 1)
        check(not cut, 'after an unwatched pause: no CUT from the time nobody looked')
        ws.s.close()
    finally:
        stop(d)
    # page-only mode: a short unwatched pause (1.2 s) loses counts: INSTANT starts its window again
    db, shm, port, d = run('gapshort', '-1')
    try:
        ws = Ws(port, key='QRQRQRQRQRQRQRQRQRQRQQ==', starting=d)
        for _ in range(45):
            step(shm, 1, 8)
        ws.s.close()
        for _ in range(12):   # the car goes on while nobody samples
            c['f'] = (c['f'] + 1) % 255; c['o'] = (c['o'] + 8) % 255
            poke(shm, 'FuelPulse', c['f']); poke(shm, 'Odocount', c['o']); time.sleep(0.1)
        ws = Ws(port, key='RQRQRQRQRQRQRQRQRQRQRQ==')
        insts, t0 = [], time.time()
        while time.time() - t0 < 2.0:   # a counted window needs 3 s after the pause
            step(shm, 1, 8)
            while time.time() - t0 < 2.0:
                op, data = ws.frame(timeout=0.01)
                if op is None:
                    break
                if op == 1 and b'"fuel"' in data:
                    insts.append(json.loads(data)['inst'])
        check(insts and all(v is None for v in insts), f'after a short unwatched pause: no INSTANT across it ({insts})')
        ws.s.close()
    finally:
        stop(d)
    # the database re-created (new inode): INSTANT only after three counted seconds again
    db, shm, port, d = run('gapinst', '0')
    try:
        time.sleep(0.3)
        for _ in range(40):
            step(shm, 1, 8)
        ws = Ws(port, key='ZZZZZZZZZZZZZZZZZZZZZZ==')
        f = None
        while f is None:
            j = ws.json(fuel=True)
            if j is None:
                break
            if 'fuel' in j:
                f = j
        check(f is not None and f['inst'] is not None, f'INSTANT while driving ({f and f["inst"]})')
        db.vals['FuelPulse'] = c['f']; db.vals['Odocount'] = c['o']; db.write(new_inode=True)
        log = os.path.join(tmp, 'log_gapinst')
        for _ in range(40):
            step(shm, 1, 8)
            if 'changed or gone' in open(log).read():
                break
        while ws.frame(timeout=0.01)[0] is not None:   # what was queued before the re-map
            pass
        insts, t0 = [], time.time()
        while time.time() - t0 < 2.4:
            step(shm, 1, 8)
            while True:
                op, data = ws.frame(timeout=0.01)
                if op is None:
                    break
                if op == 1 and b'"fuel"' in data:
                    insts.append(json.loads(data)['inst'])
        check(insts and all(v is None for v in insts), f'after the re-map: no INSTANT across the gap ({insts})')
        ws.s.close()
    finally:
        stop(d)


def slip_rows_cap_test(exe, tmp):
    """A wheel that reads off for good (spare tyre) makes one endless slip event: at most SLIP_ROWS_MAX
    (360) rows are written per 2 min, the rest is counted (rows_cut=) so the log budget holds."""
    import shutil
    if not shutil.which('dbus-daemon'):
        print('skip slip rows cap test (no dbus-daemon)')
        return
    bus = os.path.join(tmp, 'bus_cap'); addr = 'unix:path=' + bus
    bd = subprocess.Popen(['dbus-daemon', '--session', '--nofork', '--address=' + addr], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    for _ in range(50):
        if os.path.exists(bus):
            break
        time.sleep(0.05)
    shm = os.path.join(tmp, 'smdb_cap'); log = os.path.join(tmp, 'log_cap')
    db = Smdb(shm)
    db.vals.update({'VehicleSpeed': 6000, 'EngineSpeed': 1725, 'YawRate': 2047, 'AccelPedalPosition': 100,
                    'BrakePressure': 152, 'LongitudinalAccelerometer_Qf': 1, 'LateralAccelaration_Qf': 1})
    db.write()
    s = socket.socket(); s.bind(('127.0.0.1', 0)); port = s.getsockname()[1]; s.close()
    d = subprocess.Popen([exe, '--shm', shm, '--port', str(port), '--log', log, '--state', os.path.join(tmp, 'st_cap'),
                          '--pid', os.path.join(tmp, 'pid_cap'), '--dbus', bus])
    try:
        ws = Ws(port, starting=d)
        wait_for(ws, lambda j: True, 2)
        end = time.time() + 5
        while time.time() < end and 'dbus connected' not in (open(log).read() if os.path.exists(log) else ''):
            time.sleep(0.1)
        fv = FakeVbs(bus, 56)
        time.sleep(0.3)
        for _ in range(400):   # the rears 10 % ahead the whole time: one spin event that never ends
            fv.send(4, '/com/jci/vbs/bcm', 'com.jci.vbs.bcm', 'WheelSpeedNotification', None, '(qqqqqqt)',
                    struct.pack('<6H4xQ', 1, 0, *[10000 + int(x * 100) for x in (60, 60, 66, 66)], 0))
            time.sleep(0.01)
        time.sleep(0.3)
        ws.s.close()   # the last page closes: the event ends, the report is written
        end = time.time() + 3
        while time.time() < end and 'rows_cut=' not in open(log).read():
            time.sleep(0.1)
        fv.close()
    finally:
        d.terminate()
        try:
            d.wait(3)
        except subprocess.TimeoutExpired:
            d.kill()
        bd.terminate(); bd.wait(3)
    sl = open(log + '.slip').read() if os.path.exists(log + '.slip') else ''
    rows = re.findall(r'^\d+ ev 1 [-+]\d+ ', sl, re.M)
    m = re.search(r'slip rows=(\d+) events=1 dropped=0 rows_cut=(\d+)', open(log).read())
    check(len(rows) == 360 and m and int(m.group(1)) == 400 and int(m.group(2)) == 40,
          f'slip: an endless event writes 360 rows in 2 min, the other 40 are counted ({len(rows)} rows, {m and m.group(0)})')


def slip_turn_test(exe, tmp):
    """spin in a tight turn: the front axle runs the longer arc, sqrt(rear^2 + (yaw x wheelbase)^2) (ND: 2.31 m).
    Synthetic rows of the garage-ramp case (the study's replay of the 2026-11-24 drive: rows below -5 % fell from 187
    to 2 with this term): 60 deg/s, rears 22 km/h, fronts on the longer arc (23.66) read about -7 % without the
    term and 0 with it; a real rear spin in the same corner (rears 26) still makes a spin event."""
    import math, shutil
    if not shutil.which('dbus-daemon'):
        print('skip slip turn test (no dbus-daemon)')
        return
    bus = os.path.join(tmp, 'bus_turn'); addr = 'unix:path=' + bus
    bd = subprocess.Popen(['dbus-daemon', '--session', '--nofork', '--address=' + addr], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    for _ in range(50):
        if os.path.exists(bus):
            break
        time.sleep(0.05)
    yaw = 60.0
    wl = yaw * math.pi / 180 * 2.31 * 3.6                        # km/h: yaw x wheelbase
    front = math.sqrt(22.0 ** 2 + wl ** 2)                       # 23.66
    shm = os.path.join(tmp, 'smdb_turn'); log = os.path.join(tmp, 'log_turn')
    db = Smdb(shm)
    db.vals.update({'VehicleSpeed': 2300, 'EngineSpeed': 1000, 'YawRate': 2047 + int(yaw * 26.5), 'AccelPedalPosition': 100,
                    'BrakePressure': 152, 'LongitudinalAccelerometer_Qf': 1, 'LateralAccelaration_Qf': 1})
    db.write()
    s = socket.socket(); s.bind(('127.0.0.1', 0)); port = s.getsockname()[1]; s.close()
    d = subprocess.Popen([exe, '--shm', shm, '--port', str(port), '--log', log, '--state', os.path.join(tmp, 'st_turn'),
                          '--pid', os.path.join(tmp, 'pid_turn'), '--dbus', bus])
    try:
        ws = Ws(port, starting=d)
        wait_for(ws, lambda j: True, 2)
        end = time.time() + 5
        while time.time() < end and 'dbus connected' not in (open(log).read() if os.path.exists(log) else ''):
            time.sleep(0.1)
        fv = FakeVbs(bus, 56)
        time.sleep(0.3)

        def rows(ws4, n):
            for _ in range(n):
                fv.send(4, '/com/jci/vbs/bcm', 'com.jci.vbs.bcm', 'WheelSpeedNotification', None, '(qqqqqqt)',
                        struct.pack('<6H4xQ', 1, 0, *[10000 + int(round(x * 100)) for x in ws4], 0))
                time.sleep(0.03)
        rows((front, front, 22.0, 22.0), 20)          # the tight ramp: no slip, only geometry
        rows((front, front, 26.0, 26.0), 3)           # the rears spinning in the same corner
        time.sleep(0.3)
        ws.s.close()   # the last page closes: the event ends, the report is written
        end = time.time() + 3
        while time.time() < end and 'slip rows=' not in open(log).read():
            time.sleep(0.1)
        fv.close()
    finally:
        d.terminate()
        try:
            d.wait(3)
        except subprocess.TimeoutExpired:
            d.kill()
        bd.terminate(); bd.wait(3)
    text = open(log).read()
    sl = open(log + '.slip').read() if os.path.exists(log + '.slip') else ''
    m = re.search(r'slip noise spin n=(\d+) avg=(-?[\d.]+) sd=[\d.]+ ext=(-?[\d.]+) ', text)
    check(m is not None and int(m.group(1)) == 20 and abs(float(m.group(2))) < 0.3 and abs(float(m.group(3))) < 0.3,
          f'spin on a 60 deg/s ramp without slip: about 0 % with the yaw x wheelbase term, not -7 % ({m and m.group(0)})')
    sp = [float(x) for x in re.findall(r'^\d+ ev 1 [-+]\d+ .* spin=(-?[\d.]+) .*\*spin', sl, re.M)]
    check(re.search(r'ev 1 start why=spin ', sl) is not None and len(sp) == 3 and all(15.0 < x < 17.0 for x in sp),
          f'a real rear spin in the same corner (rears 26 km/h): a spin event at about +16 % ({sp})')

def candidates_test(exe, tmp):
    """Signals no stock log of this car has shown (DR_ClutchSW, DR_NeutralSW, SteeringWheel, DR_Slope, EngineLoad,
    FuelGaugePosition, TransmissionGearPosition): read like the other fields, min / max / changes in each report;
    a name the database does not have reads "-" and changes nothing else."""
    shm = os.path.join(tmp, 'smdb_cand'); log = os.path.join(tmp, 'log_cand')
    db = Smdb(shm, FIELDS + ['DR_ClutchSW', 'SteeringWheel'])
    db.vals.update({'VehicleSpeed': 3000, 'EngineSpeed': 1000, 'YawRate': 2047, 'DR_ClutchSW': 0, 'SteeringWheel': -30})
    db.write()
    s = socket.socket(); s.bind(('127.0.0.1', 0)); port = s.getsockname()[1]; s.close()
    d = subprocess.Popen([exe, '--shm', shm, '--port', str(port), '--log', log, '--state', os.path.join(tmp, 'st_cand'),
                          '--pid', os.path.join(tmp, 'pid_cand'), '--dbus', os.path.join(tmp, 'nobus'),
                          '--idle-after-ms', '0', '--report-ms', '1500'])
    try:
        end = time.time() + 6
        while time.time() < end and 'smdb ready' not in (open(log).read() if os.path.exists(log) else ''):
            poke(shm, 'EngineSpeed', 1000 + int(time.time() * 10) % 2); time.sleep(0.1)
        for k in range(30):   # 3 s: the clutch switch toggles twice, the wheel turns from -30 to 40 and back to 10
            poke(shm, 'EngineSpeed', 1000 + k % 2)
            poke(shm, 'DR_ClutchSW', 1 if 10 <= k < 20 else 0)
            poke(shm, 'SteeringWheel', -30 if k < 10 else 40 if k < 20 else 10)
            time.sleep(0.1)
        time.sleep(1.8)
    finally:
        d.terminate()
        try:
            d.wait(3)
        except subprocess.TimeoutExpired:
            d.kill()
    text = open(log).read()
    rows = re.findall(r'^\d+ candidates .*$', text, re.M)
    form = re.compile(r'candidates DR_ClutchSW=(-?\d+)/(-?\d+)/(\d+) DR_NeutralSW=- SteeringWheel=(-?\d+)/(-?\d+)/(\d+) DR_Slope=- '
                      r'EngineLoad=- FuelGaugePosition=- TransmissionGearPosition=-$')
    ms = [form.search(r) for r in rows]
    ok = rows and all(ms) and sum(int(m.group(3)) for m in ms) == 2 and sum(int(m.group(6)) for m in ms) == 2 and \
        min(int(m.group(1)) for m in ms) == 0 and max(int(m.group(2)) for m in ms) == 1 and \
        min(int(m.group(4)) for m in ms) == -30 and max(int(m.group(5)) for m in ms) == 40
    check(ok, f'candidate signals: min/max/changes per report (clutch 0..1 twice, wheel -30..40 twice), absent names "-" ({rows})')
    check(re.search(r'smdb mapped size=\d+ entries=\d+ speed@\d+', text) is not None and d.returncode == 0,
          'candidate signals: the main fields are mapped as before, a clean exit')


def log_files_test(exe, tmp):
    """Logs: numbered segments, gzipped by a child (tested, compared, synced, renamed), oldest first
    within a budget; the 0.7.6 .1 files and a cut-off gzip are taken over; SAVE LOGS' mark pauses all
    of it (a left-over mark is removed); below the free-space floor lines are dropped."""
    import gzip, shutil
    d0 = os.path.join(tmp, 'lg'); os.makedirs(d0)
    log = os.path.join(d0, 'meters.txt')
    def start(*extra, name='lg'):
        shm = os.path.join(tmp, 'smdb_' + name)
        db = Smdb(shm)
        db.vals.update({'VehicleSpeed': 3000, 'EngineSpeed': 1725, 'YawRate': 2047, 'AccelPedalPosition': 123,
                        'BrakePressure': 252, 'LongitudinalAccelerometer_Qf': 1, 'LateralAccelaration_Qf': 1})
        db.write()
        shm_live[0] = shm
        s = socket.socket(); s.bind(('127.0.0.1', 0)); port = s.getsockname()[1]; s.close()
        return subprocess.Popen([exe, '--shm', shm, '--port', str(port), '--log', log, '--state', os.path.join(tmp, 'st_' + name),
                                 '--pid', os.path.join(tmp, 'pid_' + name), '--dbus', os.path.join(tmp, 'nobus'),
                                 '--idle-after-ms', '0', '--report-ms', '100'] + list(extra))
    def stop(d):
        d.terminate()
        try:
            d.wait(5)
        except subprocess.TimeoutExpired:
            d.kill(); d.wait()
    shm_live = [None, 0]
    def pump(secs):   # keep the engine "running" (values move): the 2-min report (here every 100 ms) logs
        end = time.time() + secs
        while True:
            if shm_live[0]:
                shm_live[1] += 1
                poke(shm_live[0], 'EngineSpeed', 1725 + shm_live[1] % 2)
            if time.time() >= end:
                break
            time.sleep(0.05)
    def names():
        return sorted(os.listdir(d0))
    def segs(prefix):
        return sorted(n for n in names() if re.fullmatch(re.escape(prefix) + r'\.\d{6}(\.gz)?', n))
    def wait(pred, secs):
        end = time.time() + secs
        while time.time() < end:
            if pred():
                return True
            pump(0.1)
        return pred()
    # left by 0.7.6 and by a power cut: .1 files, a temp file, a plain segment, a segment with its .gz too
    open(log + '.1', 'w').write('1 old meters\n')
    open(log + '.ds.1', 'w').write('1 old ds\n')
    open(log + '.slip.000003.gz.tmp.99', 'wb').write(b'\x1f\x8bpartial')
    open(log + '.ds.000004.gz.busy.77', 'w').close(); open(log + '.prune.busy.55', 'w').close()   # cut-off gzip, pruning
    open(log + '.ds.000005', 'w').write('5 closed ds\n' * 50)
    open(log + '.slip.000002', 'w').write('2 closed slip\n')
    open(log + '.slip.000002.gz', 'wb').write(gzip.compress(b'2 closed slip\n'))
    d = start('--log-segment', '2000', '--log-budget', '2500')
    try:
        ok = wait(lambda: any(n >= 'meters.txt.000006' for n in segs('meters.txt')) and not any(n.endswith(('.ds.000005', '.000001')) or '.tmp.' in n or '.busy.' in n
                                                                    for n in names()), 20)
        pump(0.6)
        check(ok and d.poll() is None, f'logs: rotated and gzipped while running ({names()})')
        nm = names()
        check(not any(n.endswith('.1') for n in nm) and not any(n.endswith(('.tmp.99', '.busy.77', '.busy.55')) for n in nm),
              'logs: old .1 files taken over, stray gzip and pruning temp files removed')
        check(gzip.decompress(open(log + '.ds.000005.gz', 'rb').read()) == b'5 closed ds\n' * 50 and
              not os.path.exists(log + '.ds.000005'), 'logs: a plain closed segment is gzipped (same bytes), then removed')
        check(gzip.decompress(open(log + '.slip.000002.gz', 'rb').read()) == b'2 closed slip\n' and
              not os.path.exists(log + '.slip.000002'), 'logs: a segment cut off after its .gz was renamed is done again')
        check(os.path.exists(log + '.ds.000001.gz') and gzip.decompress(open(log + '.ds.000001.gz', 'rb').read()) == b'1 old ds\n',
              'logs: the old .ds.1 became segment 000001 (gzipped)')
        # The oldest segment goes once the gzipped ones pass the budget; with these sizes (about
        # 400 bytes a segment against 2500) that is the seventh segment's gzip, and how soon the
        # daemon gets there depends on the machine: wait for the deletion, not for a fixed pause
        # (under nice 10 this check came too early in two runs of three).
        wait(lambda: int((segs('meters.txt') or ['x.x.1'])[0].split('.')[2]) > 1, 30)
        # Read the folder the way SAVE LOGS does (car/menu export_copy): its mark first, then wait
        # (up to its 60 s) until no busy file is left. Without the mark a gzip can be caught with
        # the plain segment and its .gz both there, or remove a segment between listing and reading.
        # The mark stays for the SAVE LOGS check below.
        open(os.path.join(d0, '.saving'), 'w').close()
        wait(lambda: not any('.busy.' in n for n in names()), 60)
        ms = segs('meters.txt')
        nums = [int(n.split('.')[2]) for n in ms]
        text = ''.join(open(os.path.join(d0, n), 'rb').read().decode() if not n.endswith('.gz') else
                       gzip.decompress(open(os.path.join(d0, n), 'rb').read()).decode() for n in ms + ['meters.txt'])
        check(re.search(r'log meters.txt: \d+ oldest segments deleted \(\d+ bytes; budget 2500\)', text) and 1 not in nums,
              f'logs: over the budget the oldest segments are deleted ({ms})')
        gzs = [n for n in ms if n.endswith('.gz')]
        total = sum(os.path.getsize(os.path.join(d0, n)) for n in gzs)
        check(total <= 2500, f'logs: gzipped segments within the budget ({total} bytes)')
        def stamps(n):
            b = open(os.path.join(d0, n), 'rb').read()
            b = gzip.decompress(b) if n.endswith('.gz') else b
            return [int(l.split(b' ', 1)[0]) for l in b.splitlines() if l]
        seq = [stamps(n) for n in ms] + [stamps('meters.txt')]
        flat = [x for s in seq for x in s]
        check(len(gzs) >= 3 and flat == sorted(flat) and all(s for s in seq),
              'logs: segments in number order hold the lines in time order, none empty')
        check(all(os.path.getsize(os.path.join(d0, n)) < 2000 + 400 for n in ms if not n.endswith('.gz')),
              'logs: a segment is closed near its size')
        # SAVE LOGS' mark: nothing rotated, gzipped or deleted while it is there
        open(os.path.join(d0, '.saving'), 'w').close()
        pump(0.3)
        before = segs('meters.txt')
        pump(2.0)
        check(segs('meters.txt') == before and os.path.getsize(log) > 2000,
              'logs: while SAVE LOGS runs nothing is rotated, gzipped or deleted (the live file grows)')
        os.unlink(os.path.join(d0, '.saving'))
        check(wait(lambda: os.path.getsize(log) < 2100 and segs('meters.txt') != before, 5), 'logs: after SAVE LOGS rotation goes on')
    finally:
        stop(d)
    # a SAVE LOGS cut off (no one removes its mark): removed after --log-mark-ms, logged
    open(os.path.join(d0, '.saving'), 'w').close()
    d = start('--log-segment', '2000', '--log-budget', '1500', '--log-mark-ms', '1500')
    try:
        ok = wait(lambda: not os.path.exists(os.path.join(d0, '.saving')), 8)
        check(ok and wait(lambda: 'SAVE LOGS mark older than 1 s was removed' in open(log).read(), 3),
              'logs: a left-over SAVE LOGS mark is removed and logged')
    finally:
        stop(d)
    # a segment gzip cannot read: kept plain, logged, not retried at once. In an empty folder: the
    # daemon gzips one segment at a time, meters.txt's first, and the sub-tests above can leave a
    # plain meters.txt segment (its gzip cut off by stop) whose gzip ends in syncs (a whole-disk
    # sync where there is no fsync applet); under I/O load that took 7.6 to over 40 s, past the wait
    # below. Alone, the bad segment is the first gzip at start (0.1 s under the same load).
    shutil.rmtree(d0); os.makedirs(d0)
    bad = log + '.ds.000090'
    open(bad, 'w').write('cannot read\n'); os.chmod(bad, 0)
    readable = os.access(bad, os.R_OK)   # root reads it anyway
    d = start('--log-segment', '2000', '--log-budget', '100000')
    try:
        if readable:
            print('skip unreadable-segment check (running as root)')
        else:
            ok = wait(lambda: os.path.exists(log) and 'log gzip of meters.txt.ds.000090 failed (exit 1): kept plain' in open(log).read(), 8)
            check(ok and os.path.exists(bad) and not os.path.exists(bad + '.gz') and not any(n.startswith('meters.txt.ds.000090.gz.') for n in names()),
                  'logs: a failed gzip keeps the plain segment and leaves no temp file')
    finally:
        stop(d)
        os.chmod(bad, 0o644)
    # below the free-space floor: one line says so, nothing else is written
    shutil.rmtree(d0); os.makedirs(d0)
    d = start('--log-floor-mb', str(1 << 40))
    try:
        pump(1.5)
    finally:
        stop(d)
    lines = open(log).read().splitlines() if os.path.exists(log) else []
    check(len(lines) == 1 and 'logs paused:' in lines[0] and 'MB free on the log partition (below' in lines[0],
          f'logs: below the free-space floor only the pause line is written ({lines[:3]})')


def boot_marker_test(exe, tmp):
    """meters.txt.slip and meters.txt.ds get the start line meters.txt gets (same time, same text) at every
    daemon start, so their events can be told apart by boot (car log 2026-11-24: slip/ds events at uptime
    5101 s and 6156 s inside a 3681 s boot, with nothing to say they were earlier boots')."""
    d0 = os.path.join(tmp, 'bm'); os.makedirs(d0)
    log = os.path.join(d0, 'meters.txt')
    for n in range(2):   # two boots (daemon starts)
        s = socket.socket(); s.bind(('127.0.0.1', 0)); port = s.getsockname()[1]; s.close()
        d = subprocess.Popen([exe, '--shm', os.path.join(tmp, 'smdb_bm'), '--port', str(port), '--log', log,
                              '--state', os.path.join(tmp, 'st_bm'), '--pid', os.path.join(tmp, 'pid_bm'),
                              '--dbus', os.path.join(tmp, 'nobus'), '--idle-after-ms', '0'])
        try:
            end = time.time() + 5
            while time.time() < end and len(re.findall(r'^\d+ start ', open(log).read() if os.path.exists(log) else '', re.M)) <= n:
                time.sleep(0.05)
        finally:
            d.terminate(); d.wait(5)
    starts = re.findall(r'^\d+ start .*$', open(log).read(), re.M)
    check(len(starts) == 2, f'boot marker: meters.txt has a start line per daemon start ({starts})')
    # its own niceness, the core it last ran on and the cores it may use (car/boot.sh starts it on core 1;
    # it sets its priority back to normal from the nice 19 it inherits from stage_1.sh)
    me_nice = os.getpriority(os.PRIO_PROCESS, 0)
    check(all(re.search(r' nice=%d cpu=\d+ cpus=[0-9,]+(?: |$)' % me_nice, x) for x in starts) if me_nice == 0 else
          all(re.search(r' nice=-?\d+ cpu=\d+ cpus=[0-9,]+(?: |$)', x) for x in starts),
          f'boot marker: the start line says the niceness, last core and allowed cores ({starts[:1]})')
    for ext in ('.slip', '.ds'):
        text = open(log + ext).read() if os.path.exists(log + ext) else ''
        got = re.findall(r'^\d+ start .*$', text, re.M)
        same = len(got) == len(starts) and all(a.split(' ', 1)[1] == b.split(' ', 1)[1] and
                                                abs(int(a.split(' ', 1)[0]) - int(b.split(' ', 1)[0])) <= 50
                                                for a, b in zip(got, starts))
        check(same, f'boot marker: meters.txt{ext} has the same start lines at the same time ({text[:200]!r})')


def busy_port_test(exe, tmp):
    """A port someone else holds at start: the daemon waits (logging who holds it), then serves."""
    log = os.path.join(tmp, 'log_busy'); shm = os.path.join(tmp, 'smdb_busy')
    Smdb(shm).write()
    hold = socket.socket(); hold.bind(('127.0.0.1', 0)); hold.listen(1); port = hold.getsockname()[1]
    peer = socket.create_connection(hold.getsockname())
    connected, _ = hold.accept()
    args = [exe, '--shm', shm, '--port', str(port), '--log', log, '--state', os.path.join(tmp, 'st_busy'),
            '--pid', os.path.join(tmp, 'pid_busy'), '--dbus', os.path.join(tmp, 'nobus')]
    d = subprocess.Popen(args)
    try:
        time.sleep(1.0)
        text = open(log).read() if os.path.exists(log) else ''
        check(d.poll() is None, 'busy port: the daemon keeps waiting instead of exiting')
        check(f'bind/listen 127.0.0.1:{port} busy' in text and
              set(re.findall(rf'port {port} held: tcp state=(\w+) uid=\d+ inode=\d+ loopback=yes rport=([A-F0-9]{{4}})$', text, re.M)) ==
              {('0A', '0000'), ('01', f'{peer.getsockname()[1]:04X}')} and
              'remote=' not in text and 'local=' not in text,
              'busy port: loopback and remote port identify the holder without addresses')
        check(os.path.exists(os.path.join(tmp, 'pid_busy')), 'busy port: pid file already written (meters off can stop it)')
        peer.close()
        connected.close()
        hold.close()
        ws = None
        for _ in range(80):   # retried every 5 s
            time.sleep(0.1)
            if '(after a busy port)' in open(log).read():
                ws = Ws(port, key='QQQQQQQQQQQQQQQQQQQQQQ==')
                break
        check(ws is not None and ws.json() is not None, 'port freed: the daemon starts and serves a page')
        if ws: ws.s.close()
        # a second start (same pid file): leaves the running daemon and its pid file alone
        d2 = subprocess.Popen(args)
        try: rc2 = d2.wait(3)
        except subprocess.TimeoutExpired: d2.kill(); rc2 = None
        pid_now = open(os.path.join(tmp, 'pid_busy')).read().strip()
        check(rc2 == 0 and f'already running (pid {d.pid})' in open(log).read() and pid_now == str(d.pid) and d.poll() is None,
              f'second start: exits at once, the pid file keeps the running daemon (rc={rc2}, pid {pid_now} vs {d.pid})')
    finally:
        d.terminate()
        try: d.wait(3)
        except subprocess.TimeoutExpired: d.kill()
    # stopped while waiting: exits at once
    hold = socket.socket(); hold.bind(('127.0.0.1', 0)); hold.listen(1); port = hold.getsockname()[1]
    args[args.index('--port') + 1] = str(port)
    d = subprocess.Popen(args)
    time.sleep(0.5)
    t0 = time.time(); d.terminate()
    try: d.wait(3)
    except subprocess.TimeoutExpired: d.kill()
    check(d.returncode == 0 and time.time() - t0 < 1.0, f'SIGTERM while waiting for the port: clean, quick exit (rc={d.returncode})')
    hold.close()


def handshake_clock_test(exe, tmp):
    """Drive the real poll loop through a late upgrade and both expiry deadlines."""
    from select import select

    for scenario in ('late page', 'silent page', 'silent note'):
        with socket.socket() as bound:
            bound.bind(('127.0.0.1', 0))
            port = bound.getsockname()[1]
        log = os.path.join(tmp, scenario + '.log')
        args = [exe, '--shm', tmp + '/missing', '--port', str(port), '--log', log,
                '--state', tmp + '/clock.state', '--pid', tmp + '/clock.pid',
                '--dbus', tmp + '/nobus', '--idle-after-ms', '-1']
        d = subprocess.Popen(args, stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)

        def poll_wait(advance=None):
            if advance is not None:
                print(advance, file=d.stdin, flush=True)
            if not select([d.stdout], [], [], 30)[0]:
                rows = open(log).read()[-400:] if os.path.exists(log) else '(no log)'
                raise AssertionError(f'{scenario}: no poll after command {advance}, rc={d.poll()}, log={rows!r}')
            line = d.stdout.readline()
            if not line:
                raise AssertionError(f'{scenario}: daemon exited before poll')
            return int(line)

        try:
            poll_wait()  # listener ready, virtual time frozen
            with socket.create_connection(('127.0.0.1', port), timeout=30) as raw:
                wait = poll_wait(-1)  # accepted and included in the next poll
                assert wait == 10000, f'{scenario}: unfinished handshake poll {wait} ms, expected 10000'
                if scenario == 'late page':
                    wait = poll_wait(4000)
                    assert wait == 6000, f'{scenario}: {wait} ms left at age 4000'
                if scenario != 'silent page':
                    path = '/hook' if scenario == 'silent note' else '/'
                    raw.sendall((f'GET {path} HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n'
                                 'Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n').encode())
                    wait = poll_wait(-1)
                    with raw.makefile('rb') as response:
                        assert b'101 Switching Protocols' in response.readline(), f'{scenario}: missing HTTP 101'
                        while response.readline() not in (b'\r\n', b''):
                            pass
                if scenario != 'late page':
                    limit = 3000 if scenario == 'silent note' else 10000
                    assert wait == limit, f'{scenario}: wait {wait} ms, expected {limit}'
                    wait = poll_wait(limit - 1)
                    assert wait == 1, f'{scenario}: wait {wait} ms one ms before expiry'
                    assert poll_wait(1) == -1, f'{scenario}: still waiting at {limit} ms'
                    assert raw.recv(16) == b'', f'{scenario}: no EOF at {limit} ms'
                    if scenario == 'silent page':
                        assert 'client closed (handshake timeout)' in open(log).read()
            print(f'ok   host-source daemon, {scenario}: handshake clock and socket outcome')
        finally:
            d.stdin.close()
            try:
                d.wait(5)
            except subprocess.TimeoutExpired:
                d.kill(); d.wait()
            d.stdout.close()


def hook_note_test(exe, tmp):
    """The Applications entry (cmumetersHook.js) leaves diagnostic lines through ws://.../hook: one text
    frame becomes one "hook ..." log line and the connection is closed. Such a connection is not a page:
    no "client open", no history, no data frames, no bus connection."""
    log = os.path.join(tmp, 'log_hook'); shm = os.path.join(tmp, 'smdb_hook')
    Smdb(shm).write()
    s = socket.socket(); s.bind(('127.0.0.1', 0)); port = s.getsockname()[1]; s.close()
    d = subprocess.Popen([exe, '--shm', shm, '--port', str(port), '--log', log, '--state', os.path.join(tmp, 'st_hook'),
                          '--pid', os.path.join(tmp, 'pid_hook'), '--dbus', os.path.join(tmp, 'nobus'),
                          '--period-ms', '50', '--idle-after-ms', '-1'])
    def text():
        return open(log).read() if os.path.exists(log) else ''
    try:
        n = Ws(port, path='/hook', starting=d)
        check(b'101 Switching Protocols' in n.head, 'hook note: handshake 101')
        n.send_text('tap n=1 app=system active=0')
        op, data = n.frame(timeout=2)
        check(op in (8, None) and data == b'', f'hook note: no data frame, the daemon closes after the line (op={op})')
        n.s.close()
        t = text()
        check(re.search(r'^\d+ hook tap n=1 app=system active=0$', t, re.M) is not None, 'hook note: the line is in the log')
        check('client open' not in t and 'client closed' not in t and 'dbus' not in t and 'page' not in t.replace('without a page', ''),
              'hook note: not counted as a page (no client, bus or page lines)')
        n = Ws(port, path='/hook')
        n.send_text('open ms=5 app="x"\nfake 1 line\x7f')
        n.frame(timeout=2); n.s.close()
        check(re.search(r'^\d+ hook open ms=5 app=\?x\?\?fake 1 line\?$', text(), re.M) is not None,
              'hook note: quotes and control characters are replaced (one log line per note)')
        # a page is not disturbed by notes, and a note is not taken for the page's report
        ws = Ws(port, key='QQQQQQQQQQQQQQQQQQQQQQ==')
        check(ws.json() is not None, 'hook note: a page still gets its frames')
        n = Ws(port, path='/hook'); n.send_text('timeout app=system seen=-'); n.frame(timeout=2); n.s.close()
        check(ws.json() is not None and 'hook timeout app=system seen=-' in text() and 'page timeout' not in text(),
              'hook note with a page open: logged as a note, the page keeps running')
        ws.s.close()
        # METERS_EXE may run a separately built ARM binary. Exercise its real
        # expiry path too; the host-source clock fixture scores the deadlines.
        if os.environ.get('METERS_EXE'):
            with Ws(port, path='/hook').s as note:
                note.settimeout(STALL_SECONDS)
                check(note.recv(1) == b'', 'supplied daemon: silent hook reaches EOF')
            with socket.create_connection(('127.0.0.1', port), timeout=STALL_SECONDS) as page:
                check(page.recv(1) == b'', 'supplied daemon: silent page reaches EOF')
        # the page's first painted frame: one log line with its times (ms from the screen's start, socket open)
        ws = Ws(port, key='FFFFFFFFFFFFFFFFFFFFFF==')
        ws.send_report('{"first_frame":2140,"ws_ms":1870}')
        if os.environ.get('METERS_EXE'):
            check('client closed (handshake timeout)' in text(), 'supplied daemon: silent page recorded handshake timeout')
        check(re.search(r'^\d+ first_frame ms=2140 ws_ms=1870$', text(), re.M) is not None and 'page {"first_frame"' not in text(),
              'first_frame from the page: its own log line, not taken for the page report')
        ws.s.close()
        # the log budget: at most 10 notes per 2 min reach the (flash) log
        before = len(re.findall(r'^\d+ hook ', text(), re.M))
        for k in range(40):
            n = Ws(port, path='/hook'); n.send_text(f'tap n={100 + k} app=system active=0'); n.frame(timeout=2); n.s.close()
        after = len(re.findall(r'^\d+ hook ', text(), re.M))
        check(before == 3 and after == 10, f'hook note: 10 lines per 2 min, the rest is dropped ({before} -> {after})')
        check(d.poll() is None, 'hook note: the daemon keeps running')
    finally:
        d.terminate()
        try: d.wait(3)
        except subprocess.TimeoutExpired: d.kill()


def browser_and_report_test(exe, tmp):
    """The 2-minute report adds the browser's CPU use (utime + stime of the process named "opera", found once
    in /proc and read once per report; a stand-in /proc here). The page report's drawing path ("gfx") and
    whole drawings ("whole") are logged as they come; a fallback ("direct/...") reaches the log at once."""
    proc = os.path.join(tmp, 'proc'); os.makedirs(proc)
    hz = os.sysconf('SC_CLK_TCK')
    def task(pid, comm, ticks, start, ut_share=2):
        d = os.path.join(proc, str(pid)); os.makedirs(d, exist_ok=True)
        ut = ticks * ut_share // 3
        f = [str(pid), f'({comm})', 'S'] + ['1'] * 10 + [str(ut), str(ticks - ut)] + ['0'] * 6 + [str(start)] + ['0'] * 30
        open(os.path.join(d, 'stat.tmp'), 'w').write(' '.join(f) + '\n')
        os.replace(os.path.join(d, 'stat.tmp'), os.path.join(d, 'stat'))
    def gone(pid):
        import shutil
        shutil.rmtree(os.path.join(proc, str(pid)))
    os.makedirs(os.path.join(proc, 'self')); os.makedirs(os.path.join(proc, 'net'))   # not a pid
    task(12, 'sh', 50, 10)
    task(99, 'opera helper', 900, 20)        # another name (with a space)
    task(77, 'x) (opera', 900, 20)           # a name that only looks like it in a naive parse
    task(4321, 'opera', 1500, 777)
    shm = os.path.join(tmp, 'smdb_br'); log = os.path.join(tmp, 'log_br')
    db = Smdb(shm); db.write()
    s = socket.socket(); s.bind(('127.0.0.1', 0)); port = s.getsockname()[1]; s.close()
    rep = 1500
    d = subprocess.Popen([exe, '--shm', shm, '--port', str(port), '--log', log, '--state', os.path.join(tmp, 'st_br'),
                          '--pid', os.path.join(tmp, 'pid_br'), '--dbus', os.path.join(tmp, 'nobus'), '--idle-after-ms', '-1',
                          '--report-ms', str(rep), '--proc', proc])
    def stats():
        return re.findall(r'stats .* page=\d+ opera_cpu=(\S+) opera_pid=(\d+)', open(log).read()) if os.path.exists(log) else []
    def next_stats(secs=8):
        n = len(stats()); end = time.time() + secs
        while time.time() < end:
            ws.latest()
            st = stats()
            if len(st) > n:
                return st[-1]
            time.sleep(0.05)
        return None
    try:
        ws = Ws(port, starting=d)
        first = next_stats()
        check(first == ('0.00%', '4321'), f'stats: the browser found by name once, its CPU use logged (nothing used: {first})')
        task(4321, 'opera', 1500 + 30, 777)   # 300 ms of CPU (at 100 ticks/s) in the next interval
        x = next_stats()
        v = float(x[0].rstrip('%')) if x and x[0] != '-' else -1
        want = 30 * 1000 / hz
        check(x and x[1] == '4321' and want * 100 / (rep + 400) <= v <= want * 100 / rep + 0.01,
              f'stats: opera_cpu = the utime + stime delta in the interval, % of one core ({x}, {want:.0f} ms in {rep}+ ms)')
        task(4321, 'opera', 1600, 778)        # the same pid, started again
        x = next_stats()
        check(x == ('-', '4321'), f'stats: a browser started again (same pid, another start time): no value for that interval ({x})')
        y = next_stats()
        check(y == ('0.00%', '4321'), f'stats: then measured again from the new baseline ({y})')
        gone(4321); task(5555, 'opera', 40, 900)
        x = next_stats()
        check(x == ('-', '5555'), f'stats: the browser gone and another one running: looked for again, no value for that interval ({x})')
        task(5555, 'opera', 40 + 15, 900)
        y = next_stats()
        check(y and y[1] == '5555' and y[0] != '-' and float(y[0].rstrip('%')) > 0, f'stats: the new browser measured ({y})')
        gone(5555)
        x = next_stats(); y = next_stats()
        check(x == ('-', '0') and y == ('-', '0'), f'stats: no browser: opera_cpu=- opera_pid=0 ({x}, {y})')
        check(d.poll() is None, 'stats: the daemon keeps running without a browser')
        # the page report: what it says is logged as it is, with the drawing path and the whole drawings
        def logged(s):
            return f'page {s}' in open(log).read()
        r1 = '{"fps":40.1,"draw_ms":3.2,"page":"TRACE","win":60,"paints":120,"paint_ms":17.5,"gfx":"layer","whole":2}'
        ws.send_report(r1)
        check(logged(r1), 'page report with the drawing path and whole drawings: the first one logged as it is')
        r2 = r1.replace('"whole":2', '"whole":3'); ws.send_report(r2)
        check(not logged(r2), 'page report: the next ones within 5 minutes are only kept')
        r3 = '{"fps":12.0,"draw_ms":40.0,"page":"TRACE","win":60,"paints":100,"paint_ms":80.0,"gfx":"direct/error:TypeError","whole":100}'
        ws.send_report(r3)
        check(logged(r3), 'page report: a fallback of the drawing path ("direct/...") is logged at once')
        r4 = r3.replace('"paints":100', '"paints":101'); ws.send_report(r4)
        check(not logged(r4), 'page report: the same fallback again is not logged again')
        r5 = '{"fps":20.0,"draw_ms":30.0,"page":"DRIVE","paints":190,"paint_ms":30.0,"gfx":"direct/pixel"}'
        ws.send_report(r5)
        check(logged(r5), 'page report: another fallback (DRIVE, pixel check) logged at once')
        r6 = '{"fps":20.0,"draw_ms":30.0,"page":"DRIVE","paints":190,"paint_ms":30.0,"new_field":[1,2],"gfx":"direct/pixel"}'
        ws.send_report(r6)
        r7 = '{"fps":27.5,"page":"DRIVE"}'   # an older page: no drawing path
        ws.send_report(r7)
        check(not logged(r6) and not logged(r7) and d.poll() is None, 'page report: unknown fields and an older page\'s report are kept like any other')
        ws.s.close()
        end = time.monotonic() + 30
        while time.monotonic() < end and f'page last {r7}' not in open(log).read():
            time.sleep(0.1)
        check(f'page last {r7}' in open(log).read(), 'page report: the last one is logged when the page leaves')
        ws = Ws(port)
        r8 = '{"fps":12.0,"draw_ms":40.0,"page":"TRACE","win":60,"paints":100,"paint_ms":80.0,"gfx":"direct/error:TypeError","whole":7}'
        ws.send_report(r8)
        check(logged(r8), 'page report: a fallback other than the last one logged is logged at once (a new screen)')
    finally:
        d.terminate()
        try:
            d.wait(3)
        except subprocess.TimeoutExpired:
            d.kill()


def main():
    tmp = tempfile.mkdtemp(prefix='cmumeters-test-')
    exe = os.path.join(tmp, 'cmumetersd')
    extra = os.environ.get('METERS_CFLAGS', '').split()   # e.g. -g -fsanitize=address,undefined
    cc = ['gcc', '-std=gnu99', '-O2', '-Wall', '-Wextra', '-Werror'] + extra
    clock_exe = os.path.join(tmp, 'meters-clock')
    subprocess.check_call(cc + ['-o', clock_exe, os.path.join(REPO, 'tests/meters_poll_clock.c'), '-lm'])
    chart_exe = os.path.join(tmp, 'fuel_chart')
    subprocess.check_call(cc + ['-o', chart_exe, os.path.join(REPO, 'tests', 'meters_fuel_chart_test.c'), '-lm'])
    if os.environ.get('METERS_EXE'):
        # a prebuilt binary, e.g. the ARM release build run by qemu on the firmware's libraries:
        #   METERS_EXE=out/cmutune/meters/cmumetersd METERS_RUN="qemu-arm-static -L <rootfs>"
        import shlex
        run = shlex.split(os.environ.get('METERS_RUN', ''))
        wrapper = os.path.join(tmp, 'cmumetersd')
        with open(wrapper, 'w') as w:
            w.write('#!/bin/sh\nexec ' + shlex.join(run + [os.path.abspath(os.environ['METERS_EXE'])]) + ' "$@"\n')
        os.chmod(wrapper, 0o755)
    else:
        subprocess.check_call(cc + ['-o', exe,
                               os.path.join(REPO, 'meters/daemon/cmumetersd.c'), '-lm'])
    shm = os.path.join(tmp, 'smdb')
    log = os.path.join(tmp, 'logs', 'meters.txt'); state = os.path.join(tmp, 'meters', 'state.txt')   # folders not created here
    s = socket.socket(); s.bind(('127.0.0.1', 0)); port = s.getsockname()[1]; s.close()
    pid = os.path.join(tmp, 'cmumetersd.pid')
    d = subprocess.Popen([exe, '--shm', shm, '--port', str(port), '--log', log, '--state', state, '--pid', pid, '--period-ms', '50',
                          '--idle-after-ms', '-1'])   # only with a page (the gap rules); background_test covers the rest
    try:
        ws = Ws(port, starting=d)
        check(b'101 Switching Protocols' in ws.head, 'handshake 101')
        # RFC 6455 sample key -> sample accept
        check(b's3pPLMBiTxaQ9kYGzzhZRbK+xOo=' in ws.head, 'Sec-WebSocket-Accept is the RFC 6455 sample value')
        j = ws.json()
        check(j is not None and j['smdb'] == 0 and j['v'] is None and j['live'] == 0, 'no SMDB: smdb 0, values null')

        db = Smdb(shm)
        db.vals.update({'VehicleSpeed': 6421, 'EngineSpeed': 1725, 'YawRate': 2047 + 265, 'AccelPedalPosition': 123,
                        'BrakePressure': 152, 'EngClnt_Te_Actl': 128, 'DR_IntakeAirTemp': 70, 'Out-CarTemperature': 0,
                        'LongitudinalAccelerometer': 4000, 'LateralAcceleration': 4000,
                        'LongitudinalAccelerometer_Qf': 1, 'LateralAccelaration_Qf': 1})
        db.write()
        wait_for(ws, lambda j: j['smdb'] == 1, 3)
        # a mapped database becomes live only when values move (an idling engine jitters)
        j0 = ws.latest()
        check(j0 and j0['smdb'] == 1 and j0['live'] == 0, 'mapped but unchanged values are not live yet')
        for k in range(4):
            db.vals['EngineSpeed'] = 1726 if k % 2 == 0 else 1725; db.write(); time.sleep(0.1)
        j = wait_for(ws, lambda j: j['smdb'] == 1 and j['live'] == 1)
        check(j and j['smdb'] == 1, 'SMDB mapped within the retry period')
        check(j and abs(j['v'] - 64.21) < 1e-6, f'speed raw 6421 -> 64.21 km/h ({j and j["v"]})')
        check(j and j['rpm'] in (3450, 3452), f'rpm raw 1725/1726 -> 3450/3452 ({j and j["rpm"]})')
        check(j and j['gear'] == 3, f'64.21 km/h at 3450 rpm -> gear 3 ({j and j["gear"]})')
        check(j and j['ay'] is None and j['ax'] is None, f'accelerometer quality flag 1: no G (sensor only) ({j and (j["ax"], j["ay"])})')
        check(j and j['ct'] == 88 and j['it'] == 30 and j['ot'] is None, 'temperatures raw-40, raw 0 -> null')
        check(j and abs(j['thr'] - 12.3) < 1e-6, f'throttle raw 123 -> 12.3 % (0.1 %/count) ({j and j["thr"]})')
        check(j and j['brk'] == 0.0, 'brake released (152) -> 0 bar (negative clamped)')
        check(j and j['volt'] is None, 'no D-Bus: voltage null')

        # the field is 10 bits (VDM rejects more): 275 -> 27.5 %, 1000 -> 100 %, above 1023 -> null
        for raw, want in ((275, 27.5), (1000, 100.0), (1023, 100.0)):
            db.vals['AccelPedalPosition'] = raw; db.vals['EngineSpeed'] += 1; db.write()
            j = wait_for(ws, lambda j, w=want: j['thr'] is not None and abs(j['thr'] - w) < 1e-6, 3)
            check(j and abs(j['thr'] - want) < 1e-6, f'throttle raw {raw} -> {want} %')
        db.vals['AccelPedalPosition'] = 5000; db.vals['EngineSpeed'] += 1; db.write()
        j = wait_for(ws, lambda j: j['thr'] is None, 3)
        check(j and j['thr'] is None, 'throttle raw above 1023 -> null')
        db.vals['AccelPedalPosition'] = 123
        # values frozen for more than 1.5 s -> not live, motion values null
        j = wait_for(ws, lambda j: j['live'] == 0, 3.5)
        check(j and j['live'] == 0 and j['v'] is None and j['rpm'] is None and j['ct'] == 88,
              'frozen motion values -> live 0, motion null, temperature kept for a while')
        j = wait_for(ws, lambda j: j['ct'] is None, 6)
        check(j and j['ct'] is None and j['it'] is None, 'feed stopped for 5 s -> temperatures null too')

        # speeding up: G stays empty without a good accelerometer (no computed fallback)
        v = 5000
        last = None
        for _ in range(20):
            v += 200; db.vals['VehicleSpeed'] = v; db.vals['EngineSpeed'] += 7; db.write()
            time.sleep(0.1)
            last = ws.latest()
        check(last and last['live'] == 1 and last['ax'] is None, f'accelerating, quality flag 1 -> no ax ({last and last["ax"]})')
        # braking with pressure: deceleration and brake percent
        for _ in range(20):
            v -= 200; db.vals['VehicleSpeed'] = v; db.vals['BrakePressure'] = 352; db.vals['EngineSpeed'] -= 7; db.write()
            time.sleep(0.1)
            last = ws.latest()
        check(last and abs(last['brk'] - (352 * 0.32768 - 50)) < 0.06, f'brake raw 352 -> 65.3 bar ({last and last["brk"]})')
        # accelerometers with a good quality flag: shown as they are (sign fixed +, checked on this car)
        db.vals['LongitudinalAccelerometer_Qf'] = 3; db.vals['LateralAccelaration_Qf'] = 3
        for k in range(20):
            db.vals['LongitudinalAccelerometer'] = 4000 + 196 + (k % 2)     # +1.96 m/s^2 = +0.2 g
            db.vals['LateralAcceleration'] = 4000 - 350 + (k % 2)           # -3.5 m/s^2 = -0.357 g
            db.vals['EngineSpeed'] += 1 if k % 2 else -1; db.write()
            time.sleep(0.1)
        last = ws.latest()
        check(last and last['ax'] is not None and abs(last['ax'] - 0.2) < 0.01, f'longitudinal sensor +196 -> +0.2 g ({last and last["ax"]})')
        check(last and last['ay'] is not None and abs(last['ay'] + 0.357) < 0.01, f'lateral sensor -350 -> -0.357 g, sign kept ({last and last["ay"]})')
        check('g sensor in use lon=1 lat=1' in open(log).read(), 'sensor use logged')
        # a sensor that freezes (quality flag still 3) is dropped after 1.5 s: no value
        for k in range(25):
            db.vals['LateralAcceleration'] = 4000 - 350 + (k % 2); db.vals['EngineSpeed'] += 1 if k % 2 else -1; db.write()
            time.sleep(0.1)
        last = ws.latest()
        check(last and last['ax'] is None and last['ay'] is not None, f'frozen longitudinal sensor -> no ax, lateral kept ({last and (last["ax"], last["ay"])})')
        check('g sensor in use lon=0 lat=1' in open(log).read(), 'frozen sensor: change logged')
        db.vals['LongitudinalAccelerometer_Qf'] = 1; db.vals['LateralAccelaration_Qf'] = 1
        db.vals['LongitudinalAccelerometer'] = 4000; db.vals['LateralAcceleration'] = 4000; db.write()

        # pedal held while stopped stays a brake reading (the released level is not learned upwards)
        db.vals['VehicleSpeed'] = 0
        for _ in range(40):
            db.vals['BrakePressure'] = 252; db.vals['EngineSpeed'] += 1 if _ % 2 else -1; db.write()
            time.sleep(0.1)
            last = ws.latest()
        check(last and abs(last['brk'] - (252 * 0.32768 - 50)) < 0.06, f'brake held at a stop: raw 252 -> 32.6 bar ({last and last["brk"]})')
        db.vals['BrakePressure'] = 532; db.vals['EngineSpeed'] += 1; db.write(); time.sleep(0.3)
        last = ws.latest()
        check(last and abs(last['brk'] - 124.3) < 0.1, f'firm press raw 532 -> 124.3 bar, not capped ({last and last["brk"]})')
        # TRACE history: a page that connects gets the last 60 s of pedals first (100 ms slots).
        # (after the accelerometer section: a second page opened earlier upsets its timing)
        time.sleep(2.0)   # nothing moves: not live after 1.5 s -> empty slots
        w2 = Ws(port, key='HHHHHHHHHHHHHHHHHHHHHH==')
        h = w2.json(hist=True)
        check(h is not None and h.get('hist') == 1 and len(h['thr']) == 1200 and len(h['brk']) == 1200 and h['ms'] == 100,
              'new page: first message is the 60 s pedal history (600 slots of 100 ms)')
        if h and h.get('hist') == 1:
            thr = [int(h['thr'][i:i + 2], 16) for i in range(0, 1200, 2)]
            brk = [int(h['brk'][i:i + 2], 16) for i in range(0, 1200, 2)]
            check(124 in brk[-30:] and 33 in brk[-80:], 'history has the held brake (33 bar) and the firm press (124 bar)')
            check(12 in thr[-30:], 'and the throttle (12 %)')
            check(brk[-1] == 255 and thr[-1] == 255, 'frozen (not live) time is empty slots (ff)')
            check(abs(h['slot'] * 100 - last['t']) < 3000, f'history slot on the frame clock ({h["slot"]}, {last["t"]})')
        j2 = w2.json()
        check(j2 is not None and 'hist' not in j2 and 'thr' in j2, 'then ordinary frames follow')
        w2.s.close()
        db.vals['BrakePressure'] = 152; db.write()
        # ping on a connection the peer has already closed: the daemon must survive
        z = Ws(port, key='BBBBBBBBBBBBBBBBBBBBBB==')
        p = b'zz'; mask = b'\x01\x02\x03\x04'
        z.s.sendall(bytes([0x89, 0x80 | len(p)]) + mask + bytes(c ^ mask[i % 4] for i, c in enumerate(p)) * 1)
        z.s.close()
        time.sleep(0.3)
        check(d.poll() is None, 'ping from a closed peer does not crash the daemon')
        # page report is logged
        ws.send_report('{"fps":27.5,"page":"DRIVE"}')
        check('page {"fps":27.5,"page":"DRIVE"}' in open(log).read(), 'page text frame logged')
        # shift alert settings from the page: kept, rounded and clamped, echoed, saved
        j = ws.latest()
        check(j and j['shift'] == 7000 and j['shon'] == 1 and j['beep'] == 1, 'shift alert defaults 7000, on, beep on')
        ws.send_text('{"set":1,"shift":3049,"beep":0}')
        j = wait_for(ws, lambda j: j['shift'] == 3000, 2)
        check(j and j['shift'] == 3000 and j['beep'] == 0 and j['shon'] == 1, 'set shift 3049 -> 3000, beep off')
        check('shift 3000 on 1 beep 0' in open(state).read(), 'shift settings saved at once')
        ws.send_text('{"set":1,"shift":99999,"shon":0}')
        j = wait_for(ws, lambda j: j['shift'] == 7500, 2)
        check(j and j['shift'] == 7500 and j['shon'] == 0, 'shift clamped to 7500, alert off')
        ws.send_text('{"set":1,"shift":-5,"shon":1,"beep":1}')
        j = wait_for(ws, lambda j: j['shift'] == 2000, 2)
        check(j and j['shift'] == 2000 and j['shon'] == 1 and j['beep'] == 1, 'shift clamped to 2000')
        check(j and j['scale'] == 0, 'rpm scale default AUTO (0)')
        ws.send_text('{"set":1,"scale":2}')
        j = wait_for(ws, lambda j: j['scale'] == 2, 2)
        check(j and j['scale'] == 2, 'rpm scale set to TRACK')
        ws.send_text('{"set":1,"scale":7}')
        time.sleep(0.3)
        check(ws.latest()['scale'] == 2, 'an unknown rpm scale is ignored')
        check(ws.latest()['win'] == 10, 'TRACE window default 10 s')
        ws.send_text('{"set":1,"win":20}')
        j = wait_for(ws, lambda j: j['win'] == 20, 2)
        check(j and j['win'] == 20 and j['scale'] == 2, 'TRACE window set to 20 s, the other settings stay')
        ws.send_text('{"set":1,"win":30}')
        time.sleep(0.3)
        check(ws.latest()['win'] == 20, 'a TRACE window other than 10, 20, 60 is ignored')
        # ping -> pong
        ws.send_text('hi', op=9)
        op = None
        for _ in range(200):
            op, data = ws.frame()
            if op == 10:
                break
        check(op == 10, 'ping answered with pong')

        # a page that reconnects right after the last change (within 1.5 s) on now frozen values:
        # the old change times do not count
        for k in range(5):
            poke(shm, 'EngineSpeed', db.vals['EngineSpeed'] + (k % 2)); time.sleep(0.1)
        wq = Ws(port, key='LLLLLLLLLLLLLLLLLLLLLL==')
        ws.s.close(); wq.s.close()
        time.sleep(0.3)
        ws = Ws(port, key='MMMMMMMMMMMMMMMMMMMMMM==')
        j = wait_for(ws, lambda j: True, 2)
        check(j and j['live'] == 0, f'quick reconnect on frozen values: first frame not live ({j and j["live"]})')
        # all pages closed above: the G sensor counts since the last report are in the log
        lg = open(log).read()
        gs = re.findall(r'g sensor (lon|lat) qf=(\d+) ticks ok=(\d+) badqf=(\d+) stale=(\d+)', lg)
        check({g[0] for g in gs} == {'lon', 'lat'} and any(int(g[2]) > 0 for g in gs) and any(int(g[3]) > 0 for g in gs)
              and any(g[0] == 'lon' and int(g[4]) > 0 for g in gs),
              f'G sensor report per sensor when the last page closes: good, bad-flag and frozen ticks ({gs[:2]})')
        # values that changed while no page was open, then froze: not live when a page comes back
        wtmp = Ws(port, key='JJJJJJJJJJJJJJJJJJJJJJ==')
        ws.s.close(); wtmp.s.close()
        time.sleep(0.4)                      # no page: sampling stops
        poke(shm, 'EngineSpeed', 1999); poke(shm, 'YawRate', 2100)
        db.vals['EngineSpeed'] = 1999; db.vals['YawRate'] = 2100
        time.sleep(1.8)                      # changed, then frozen, unseen
        ws = Ws(port, key='KKKKKKKKKKKKKKKKKKKKKK==')
        j = wait_for(ws, lambda j: True, 2)
        time.sleep(0.3)
        j = ws.latest()
        check(j and j['live'] == 0 and j['rpm'] is None and j['ct'] is None, 'reopened on frozen values: not live, no temperatures')
        # a frozen database that is re-mapped is not live (its values did not change)
        frozen_t = time.time()
        j = wait_for(ws, lambda j: j['live'] == 0, 4)
        db.write(new_inode=True)
        j2 = wait_for(ws, lambda j: j['smdb'] == 1, 4)
        time.sleep(2.5)
        j3 = ws.latest()
        check(j and j['live'] == 0 and j3 and j3['live'] == 0 and j3['v'] is None, 'frozen values after a re-map do not look live')
        # re-created database (new inode) is re-mapped with new values
        db.vals['VehicleSpeed'] = 1234; db.vals['EngineSpeed'] += 3; db.write(new_inode=True)
        j = None
        for k in range(60):   # live again once values move after the re-map
            poke(shm, 'EngineSpeed', db.vals['EngineSpeed'] + (k % 2)); time.sleep(0.1)
            j = ws.latest()
            if j and j['v'] is not None and abs(j['v'] - 12.34) < 1e-6:
                break
        check(j and abs(j['v'] - 12.34) < 1e-6, 'database re-created -> re-mapped')

        check(open(pid).read().strip() == str(d.pid), 'pid file written')
        # a frame sent in the same segment as the handshake is not lost
        q = socket.create_connection(('127.0.0.1', port), timeout=3)
        p = b'hello'; mk = b'\x05\x06\x07\x08'
        q.sendall(b'GET / HTTP/1.1\r\nHost: x\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n'
                  b'Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n'
                  + bytes([0x89, 0x80 | len(p)]) + mk + bytes(c ^ mk[i % 4] for i, c in enumerate(p)))
        got_pong = False
        q.settimeout(3)
        buf = b''
        try:
            while not got_pong:
                chunk = q.recv(4096)
                if not chunk:
                    break
                buf += chunk
                got_pong = b'\x8a\x05hello' in buf
        except socket.timeout:
            pass
        check(got_pong, 'ping pipelined with the handshake is answered')
        q.close()
        # bad handshake is closed; a fourth client is refused
        b = socket.create_connection(('127.0.0.1', port), timeout=2)
        b.sendall(b'GET / HTTP/1.1\r\nHost: x\r\n\r\n')
        try:
            got = b.recv(100)
        except socket.timeout:
            got = b'timeout'
        check(got == b'', 'request without a key is closed')
        b.close()
        extra = [Ws(port, key='AAAAAAAAAAAAAAAAAAAAAA==') for _ in range(2)]
        newest = Ws(port, key='GGGGGGGGGGGGGGGGGGGGGG==')   # all three slots hold open pages
        check(b'101 Switching Protocols' in newest.head, 'a new page gets a slot when three are open')
        oldest_closed = False
        for _ in range(400):   # the oldest open page (ws) was dropped for it
            op, _d = ws.frame(timeout=0.5)
            if op is None:
                oldest_closed = True
                break
        check(oldest_closed, 'the oldest page made room')
        for e in extra:
            e.s.close()
        newest.s.close()
        time.sleep(0.5)   # let the daemon notice the closed pages before the idle-socket test
        # idle connections that never send a handshake do not block a dashboard
        idle = [socket.create_connection(('127.0.0.1', port), timeout=2) for _ in range(3)]
        late = Ws(port, key='FFFFFFFFFFFFFFFFFFFFFF==')
        check(b'101 Switching Protocols' in late.head, 'a dashboard gets a slot despite idle sockets')
        late.s.close()
        closed = 0
        for sk in idle:
            sk.settimeout(STALL_SECONDS)  # the driven clock checks the exact expiry
            try:
                closed += sk.recv(10) == b''   # EOF only; a timeout means it was not closed
            except ConnectionResetError:
                closed += 1
            except socket.timeout:
                pass
            sk.close()
        check(closed == 3, f'unfinished handshakes expire ({closed}/3)')
        wc = Ws(port, key='IIIIIIIIIIIIIIIIIIIIII==')
        wc.send_text('', op=8)
        op = 1
        while op == 1:
            op, _ = wc.frame()
        check(op == 8, 'close frame answered')
        # file truncated in place under the mapping: no SIGBUS crash, values become null
        with open(shm, 'r+b') as fh:
            fh.truncate(16)
        j = wait_for(ws2_pre := Ws(port, key='CCCCCCCCCCCCCCCCCCCCCC=='), lambda j: j['smdb'] == 0, 5)
        check(d.poll() is None and j and j['smdb'] == 0, 'truncated database: no crash, unmapped')
        ws2_pre.s.close()
        # header first, entries later (same inode): mapped once the entries are there
        db.write(new_inode=True)
        with open(shm, 'r+b') as fh:
            hdr = fh.read(8); fh.seek(0); fh.write(hdr + bytes(os.path.getsize(shm) - 8))
        time.sleep(1.5)
        db.vals['EngineSpeed'] += 5; db.write()
        ws3 = Ws(port, key='DDDDDDDDDDDDDDDDDDDDDD==')
        j = wait_for(ws3, lambda j: j['smdb'] == 1 and j['v'] is not None, 5)
        check(j and j['smdb'] == 1, 'entries filled after the header -> mapped on retry')
        # a data offset still 0 (table being built) is not taken as a field
        b = bytearray(open(shm, 'rb').read())
        n = struct.unpack_from('<I', b, 4)[0]
        for i in range(n):
            no = struct.unpack_from('<I', b, 16 + 16 * i)[0]
            if bytes(b[no:b.index(0, no)]) == b'VehicleSpeed':
                struct.pack_into('<I', b, 16 + 16 * i + 12, 0)
        open(shm + '.z', 'wb').write(b); os.replace(shm + '.z', shm)
        time.sleep(2.5)
        wz = Ws(port, key='HHHHHHHHHHHHHHHHHHHHHH==')
        j = wait_for(wz, lambda j: True, 2)
        check(j and j['smdb'] == 0, 'speed entry with data offset 0 -> not mapped (no header read as speed)')
        wz.s.close()
        db.write(new_inode=True)
        # speed and rpm entries present but the rest not yet: filled in later without a restart
        FIELDS_LATE = ('EngClnt_Te_Actl', 'YawRate')
        b = bytearray(open(shm, 'rb').read())
        n = struct.unpack_from('<I', b, 4)[0]
        for i in range(n):
            no = struct.unpack_from('<I', b, 16 + 16 * i)[0]
            name = bytes(b[no:b.index(0, no)]).decode()
            if name in FIELDS_LATE:
                struct.pack_into('<I', b, 16 + 16 * i + 8, 0)   # type 0: not usable yet
        open(shm + '.p', 'wb').write(b); os.replace(shm + '.p', shm)
        ws4 = Ws(port, key='EEEEEEEEEEEEEEEEEEEEEE==')
        j = None
        for k in range(60):   # keep the engine "idling" (values move) while the daemon re-maps
            poke(shm, 'EngineSpeed', 1725 + (k % 2)); time.sleep(0.1)
            j = ws4.latest()
            if j and j['smdb'] == 1 and j['v'] is not None and j['ct'] is None:
                break
        check(j and j['ct'] is None and j['v'] is not None, 'coolant entry not ready -> null, speed shown')
        db.vals['EngineSpeed'] += 5; db.write()   # same inode, entries complete
        j = wait_for(ws4, lambda j: j['ct'] is not None, 6)
        check(j and j['ct'] == 88, 'late entries found without a restart')
        ws4.s.close()
        ws3.s.close()
        # corrupt header -> not mapped (values null, no crash)
        open(shm + '.bad', 'wb').write(b'\xff' * 64)
        os.replace(shm + '.bad', shm)
        ws2 = Ws(port)
        j = wait_for(ws2, lambda j: j['smdb'] == 0, 5)
        check(j and j['smdb'] == 0 and j['v'] is None, 'corrupt database is refused')
        check(d.poll() is None, 'daemon still running')
    finally:
        d.terminate()
        try:
            d.wait(3)
        except subprocess.TimeoutExpired:
            d.kill()
    check(d.returncode == 0, f'clean exit on SIGTERM (rc={d.returncode})')
    check(os.path.exists(state) and 'k_rpm_per_kmh' in open(state).read(), 'learned factors saved')
    check('shift 2000 on 1 beep 1 scale 2 win 20\n' in open(state).read(), 'shift, scale and TRACE window settings kept in the state file')
    window_setting_test(exe, tmp)
    dbus_voltage_test(exe, tmp)
    background_test(exe, tmp)
    downshift_test(exe, tmp)
    downshift_replay_test(exe, tmp)
    fuel_chart_test(chart_exe)
    fuel_cut_test(chart_exe, tmp)
    fuel_test(exe, tmp)
    fuel_no_odo_test(exe, tmp)
    fuel_gap_test(exe, tmp)
    busy_port_test(exe, tmp)
    log_files_test(exe, tmp)
    boot_marker_test(exe, tmp)
    slip_rows_cap_test(exe, tmp)
    slip_turn_test(exe, tmp)
    candidates_test(exe, tmp)
    hook_note_test(exe, tmp)
    handshake_clock_test(clock_exe, tmp)
    browser_and_report_test(exe, tmp)
    print(f'{fails} failed')
    sys.exit(1 if fails else 0)


if __name__ == '__main__':
    main()
