#!/usr/bin/env python3
"""Item radio on the car's own kernel: the stock NA 74.00.324A zImage (3.0.35) in the system VM (QEMU 7.2.22
sabrelite, image cmutune-qemu:7.2.22 from vm/Dockerfile, CMU machine id via aa-dr's oem_system_emulation).
Everything the guest runs is made at test time from the stock root and this repository, nothing kept:
  - the diagnostic wl12xx.ko made by car/lib.sh grow_edit from the stock module and the package's recipe
    (the car's own path at INSTALL), its md5 the pinned one;
  - /jci/scripts/start_wifi.sh = the stock script with the item's recipe (car/textedit.awk);
  - the selector car/radio-pick with an armed admission record, AA DR's wireless setting, a calibration file;
  - the stock BusyBox, its libraries and the stock modules at their stock paths.
The guest's PID 1 mounts proc/sys/tmpfs/debugfs, loads mmc_core and rfkill (on the car loaded before),
runs the edited start_wifi.sh as the Service Manager would, then reports. Checked: the selector chose the
copy and recorded the attempt before inserting it, the kernel loaded it (Live, mac80211 and cfg80211 used by
it, wl12xx_sdio after it), the script went on to its end, and the stock firmware helper delivered the selected bytes.
A second selector run in the same boot does nothing. The full-tmpfs boot checks stock delivery on ENOSPC.
Not provable without the chip: no SDIO card is present, so the driver never probes, no wiphy, no wlan0
and no debugfs node (the node and the fixed reads are checked by tests/wl12xx_diag_test.py and
waa/tests/daemon/fwread_test.c instead).
Usage: python3 tests/radio_vm_test.py <stock rootfs> <out dir (new)>   (after tools/build_package.py --arm-cc)
  RADIO_VM_KERNEL: the stock zImage (default <main>/private/research/wireless-aa-20261118/vm/fw/zImage)
  One VM at a time: run it under the heavy lock (release.conf HEAVY_LOCK).
"""
import gzip, hashlib, os, re, stat, subprocess, sys

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
MAIN = os.path.dirname(subprocess.run(['git', '-C', REPO, 'rev-parse', '--path-format=absolute', '--git-common-dir'],
                                      capture_output=True, text=True, check=True).stdout.strip())
sys.path.insert(0, os.path.join(REPO, 'patches'))
import wl12xx_diag  # noqa: E402
import wl128x_fw  # noqa: E402

ROOTFS, OUT = sys.argv[1], os.path.abspath(sys.argv[2])
KERNEL = os.environ.get('RADIO_VM_KERNEL', os.path.join(MAIN, 'private/research/wireless-aa-20261118/vm/fw/zImage'))
PKG = os.path.join(REPO, 'out/cmutune')
MOD = 'lib/modules/3.0.35/kernel/'
WL = MOD + 'drivers/net/wireless/wl12xx/wl12xx.ko'
os.makedirs(OUT)

def md5(b):
    return hashlib.md5(b).hexdigest()

# the copy, as the car makes it at INSTALL
made = os.path.join(OUT, 'wl12xx-diag.ko')
r = subprocess.run(['sh', '-c', '. "$1" && grow_edit "$2" "$3" "$4" "$5"', 'grow', os.path.join(PKG, 'lib.sh'),
                    os.path.join(PKG, 'recipes/wl12xx-diag.grow'), os.path.join(PKG, 'recipes/wl12xx-diag.ours'),
                    os.path.join(ROOTFS, WL), made], capture_output=True, text=True)
copy = open(made, 'rb').read() if os.path.exists(made) else b''
os.unlink(made) if os.path.exists(made) else None
if r.returncode or md5(copy) != wl12xx_diag.RESULT_MD5:
    raise SystemExit(f'FAIL the copy was not made: {r.stdout} {r.stderr}')
script = subprocess.run(['awk', '-v', 'RECIPE=' + os.path.join(PKG, 'recipes/startwifi.txt'), '-f',
                         os.path.join(REPO, 'car/textedit.awk'), os.path.join(ROOTFS, 'jci/scripts/start_wifi.sh')],
                        capture_output=True, check=True).stdout
stock = open(os.path.join(ROOTFS, WL), 'rb').read()
def record():
    head = (f'cmutune-radio 1\nboot=-\nout=0\nretired=-\nstock={md5(stock)}\ncand={md5(copy)}\n').encode()
    return head + f'sum={md5(head)}\n'.encode()

INIT = '''#!/bin/sh
export PATH=/bin:/sbin:/usr/bin:/usr/sbin
/bin/busybox --install -s
mount -t proc proc /proc
mount -t sysfs sysfs /sys
mount -t tmpfs -o size=1m tmpfs /tmp
mount -t debugfs none /sys/kernel/debug
mkdir -p /tmp/var/run
# /data_persist is its own file system on the car (relfs on mmcblk0p2), as here: a tmpfs with the same files
# (the kernel refuses a bind whose source lies on the initramfs root itself: EINVAL)
mkdir -p /dp-files && cp -a /data_persist/. /dp-files/ && mount -t tmpfs tmpfs /data_persist && cp -a /dp-files/. /data_persist/
radio=/data_persist/cmu-tune/radio
pin=$(awk '$1 == "tim" {print $2}' "$radio/fw.pins")
mkdir -p "$radio/images/$pin/ti-connectivity"
ln "$radio/fw-tim/ti-connectivity/wl128x-fw-4-sr.bin" "$radio/images/$pin/ti-connectivity/"
echo "DATA_PERSIST $(grep -c ' /data_persist ' /proc/mounts)"
echo "BOOT_ID=$(cat /proc/sys/kernel/random/boot_id)"
for m in drivers/mmc/core/mmc_core net/rfkill/rfkill; do insmod /lib/modules/3.0.35/kernel/$m.ko; echo "PREREQ ${m##*/} rc=$?"; done
if [ -f "$radio/want" ]; then
    echo "FW_WANT $(cat "$radio/want")"
else
    echo "FW_WANT absent"
fi
if [ -e /full-tmp ]; then
    dd if=/dev/zero of=/tmp/fill bs=4096 count=512 2>/dev/null || echo TMP_ENOSPC
fi
/jci/scripts/start_wifi.sh
echo "START_WIFI rc=$?"
echo "PICK_LINE $(cat /tmp/cmutune-radio)"
echo MODULES_BEGIN; cat /proc/modules; echo MODULES_END
echo "STATE $(tr '\\n' ' ' < /data_persist/cmu-tune/radio/state)"
echo "FW_MOUNT $(grep -c ' /lib/firmware/updates ' /proc/mounts)"
echo "INITSTATE $(cat /sys/module/wl12xx/initstate)"
echo "FW_LOADABLE $(md5sum /lib/firmware/3.0.35/ti-connectivity/wl128x-fw-4-sr.bin 2>&1)"
echo "DEBUGFS $(ls /sys/kernel/debug/ieee80211 2>&1 | tr '\\n' ' ')"
/data_persist/cmu-tune/radio/pick; echo "PICK_AGAIN rc=$?"
echo "PICK_AGAIN_LINE $(cat /tmp/cmutune-radio)"
# The stock udev helper accepts SYSFS_PATH. Capture its real bytes at a
# synthetic firmware endpoint; this VM has no SDIO card to make that request.
# Hide the entire persistent filesystem before the stock helper opens its input.
mount -t tmpfs -o size=4k tmpfs /data_persist
echo "PERSIST_HIDDEN $?"
ep=/fw-request/class/firmware/dev/fw
mkdir -p "$ep"; : > "$ep/data"; : > "$ep/loading"
SYSFS_PATH=/fw-request /usr/libexec/firmware --firmware=ti-connectivity/wl128x-fw-4-sr.bin --devpath=/class/firmware/dev/fw
echo "HANDOFF $(cat "$ep/loading") $(md5sum "$ep/data")"
echo "VM_END_RC=0"
sync
poweroff -f
'''
BOOT = '''import sys, pathlib, subprocess, time
sys.path.insert(0, '/pack')
initrd, console = sys.argv[1], sys.argv[2]
from oem_system_emulation import select_cmu_machine
p = subprocess.Popen(['qemu-system-arm', '-machine', 'sabrelite', '-smp', '1', '-m', '640', '-display', 'none',
                      '-monitor', 'none', '-no-reboot', '-nic', 'none', '-serial', 'null', '-serial', 'file:' + console,
                      '-S', '-gdb', 'unix:/tmp/cmu.gdb,server=on,wait=off', '-kernel', '/zImage', '-initrd', initrd,
                      '-append', 'console=ttymxc1,115200 lpj=8495104 ldb=sin0 usbcore.authorized_default=0 panic=0 rdinit=/init nohlt'])
try:
    select_cmu_machine('/tmp/cmu.gdb', p, time.monotonic() + 45, {})
    deadline = time.monotonic() + 150
    while time.monotonic() < deadline and p.poll() is None:
        s = pathlib.Path(console).read_text(errors='replace') if pathlib.Path(console).exists() else ''
        if 'VM_END_RC=' in s or 'Kernel panic' in s:
            time.sleep(2)
            break
        time.sleep(0.5)
finally:
    p.terminate()
    try:
        p.wait(timeout=4)
    except subprocess.TimeoutExpired:
        p.kill()
        p.wait()
'''
files = {}
def put(name, data, mode=0o755):
    files[name] = (stat.S_IFREG | mode, data)
def stock_file(name, mode=0o755):
    put(name, open(os.path.join(ROOTFS, name), 'rb').read(), mode)
# No SDIO card is emulated. Exercise the real udev helper precisely at
# interface-up as well as after the service exits. The former still has the
# original ash's fd open; the latter can use only the persistent RAM name.
put('sbin/ifconfig', b"""#!/bin/sh
mount -t tmpfs -o size=4k tmpfs /data_persist || exit 1
ep=/interface/class/firmware/dev/fw
mkdir -p "$ep"; : > "$ep/data"; : > "$ep/loading"
SYSFS_PATH=/interface /usr/libexec/firmware --firmware=ti-connectivity/wl128x-fw-4-sr.bin --devpath=/class/firmware/dev/fw
echo "AT_INTERFACE $(cat "$ep/loading") $(md5sum "$ep/data")"
umount /data_persist
exec /bin/busybox ifconfig "$@"
""")
put('init', INIT.encode())
stock_file('bin/busybox')
stock_file('usr/libexec/firmware')
stock_file('lib/firmware/ti-connectivity/wl128x-fw-4-sr.bin', 0o644)
for lib in ('ld-linux.so.3', 'libc.so.6', 'libm.so.6', 'librt.so.1', 'libpthread.so.0'):
    put('lib/' + lib, open(os.path.realpath(os.path.join(ROOTFS, 'lib', lib)), 'rb').read())
for m in ('compat/compat.ko', 'net/wireless/cfg80211.ko', 'net/mac80211/mac80211.ko', 'net/rfkill/rfkill.ko',
          'drivers/mmc/core/mmc_core.ko', 'drivers/net/wireless/wl12xx/wl12xx.ko',
          'drivers/net/wireless/wl12xx/wl12xx_sdio.ko'):
    stock_file(MOD + m, 0o644)
put('jci/scripts/start_wifi.sh', script)
put('data_persist/cmu-tune/radio/pick', open(os.path.join(PKG, 'radio-pick'), 'rb').read())
put('data_persist/cmu-tune/radio/wl12xx-diag.ko', copy, 0o644)
put('data_persist/cmu-tune/radio/state', record(), 0o600)
put('data_persist/mx5-aa-dr/guard/waa-on', b'', 0o644)
# the tim firmware image as INSTALL makes it (bin_edit from the stock image), and the daemon's wish for it
fwstock = os.path.join(ROOTFS, 'lib/firmware/ti-connectivity/wl128x-fw-4-sr.bin')
made = os.path.join(OUT, 'fw-tim.bin')
r = subprocess.run(['sh', '-c', '. "$1" && bin_edit "$2" "$3" "$4"', 'b', os.path.join(PKG, 'lib.sh'),
                    os.path.join(PKG, 'recipes/fw-tim.bin'), fwstock, made], capture_output=True, text=True)
tim = open(made, 'rb').read() if os.path.exists(made) else b''
os.unlink(made) if os.path.exists(made) else None
if r.returncode or md5(tim) != wl128x_fw.IMAGES['tim'][1]:
    raise SystemExit(f'FAIL the tim image was not made: {r.stdout} {r.stderr}')
put('data_persist/cmu-tune/radio/fw-tim/ti-connectivity/wl128x-fw-4-sr.bin', tim, 0o644)
put('data_persist/cmu-tune/radio/fw.pins', f'stock {wl128x_fw.STOCK_MD5}\ntim {md5(tim)}\n'.encode(), 0o644)
want = 'data_persist/cmu-tune/radio/want'
put(want, b'fw=tim gen=1 seq=1\n', 0o600)
put('data_persist/cmu-tune/radio/updates-ours', b'', 0o644)
put('config-mfg/wl1271-nvs.bin', b'nvs', 0o644)
def write_initrd(name, files):
    dirs = {'proc', 'sys', 'dev', 'tmp', 'usr', 'usr/bin', 'usr/sbin', 'sbin', 'lib/firmware', 'lib/firmware/updates'}
    for n in files:
        p = os.path.dirname(n)
        while p:
            dirs.add(p)
            p = os.path.dirname(p)
    with gzip.open(os.path.join(OUT, name), 'wb', compresslevel=1) as f:
        ino = [1]
        def emit(n, mode, data=b'', major=0, minor=0):
            h = '070701' + ''.join('%08x' % x for x in [ino[0], mode, 0, 0, 1, 0, len(data), 0, 0, major, minor, len(n) + 1, 0])
            x = h.encode() + n.encode() + b'\0'
            f.write(x + bytes(-len(x) % 4) + data + bytes(-len(data) % 4))
            ino[0] += 1
        for n in sorted(dirs):
            emit(n, stat.S_IFDIR | 0o755)
        for n, (mode, data) in sorted(files.items()):
            emit(n, mode, data)
        emit('lib/firmware/3.0.35', stat.S_IFLNK | 0o777, b'/var/run/cmutune-radio-fw/active')
        emit('var', stat.S_IFLNK | 0o777, b'/tmp/var')
        emit('bin/sh', stat.S_IFLNK | 0o777, b'busybox')
        emit('dev/console', stat.S_IFCHR | 0o600, major=5, minor=1)
        emit('dev/zero', stat.S_IFCHR | 0o666, major=1, minor=5)
        emit('dev/null', stat.S_IFCHR | 0o666, major=1, minor=3)
        emit('TRAILER!!!', 0)
write_initrd('initrd.gz', files)
os.makedirs(os.path.join(OUT, 'first'))
write_initrd('first/initrd.gz', {k: v for k, v in files.items() if k != want})
os.makedirs(os.path.join(OUT, 'full'))
write_initrd('full/initrd.gz', {**files, 'full-tmp': (stat.S_IFREG | 0o600, b'')})
# the stock control: the same initrd without the selector (an INSTALL interrupted, or REMOVE's first step)
write_initrd('initrd-stock.gz', {k: v for k, v in files.items() if k != 'data_persist/cmu-tune/radio/pick'})
for folder in (OUT, os.path.join(OUT, 'first'), os.path.join(OUT, 'full')):
    with open(os.path.join(folder, 'boot.py'), 'w') as script_file:
        script_file.write(BOOT)
pack = os.path.join(REPO, 'aa-dr/tests/packaging')
def boot(initrd, console, folder=OUT):
    return subprocess.run(['docker', 'run', '--rm', '--network', 'none', '--memory', '890m', '--cpus', '1',
                           '--user', f'{os.getuid()}:{os.getgid()}', '-v', f'{folder}:/out', '-v', f'{pack}:/pack:ro',
                           '-v', f'{KERNEL}:/zImage:ro', '--env', 'PYTHONDONTWRITEBYTECODE=1', 'cmutune-qemu:7.2.22',
                           'python3', '/out/boot.py', '/out/' + initrd, '/out/' + console], capture_output=True, text=True,
                          timeout=400)
def console_of(name):
    p = os.path.join(OUT, name)
    return open(p, errors='replace').read().replace('\r', '') if os.path.exists(p) else ''
r = boot('initrd.gz', 'console.log')
log = console_of('console.log')
r2 = boot('initrd-stock.gz', 'console-stock.log')
stock_log = console_of('console-stock.log')
first_boot = boot('initrd.gz', 'console.log', os.path.join(OUT, 'first'))
first_log = console_of('first/console.log')
full_boot = boot('initrd.gz', 'console.log', os.path.join(OUT, 'full'))
full_log = console_of('full/console.log')
stock_wl = re.search(r'^wl12xx (\d+) \d+ \S+ Live', stock_log[stock_log.find('MODULES_BEGIN'):stock_log.find('MODULES_END')], re.M)
passed = failed = 0
def check(name, cond):
    global passed, failed
    print(('ok   ' if cond else 'FAIL ') + name)
    passed, failed = passed + bool(cond), failed + (not cond)
# The VM uses the stock BusyBox and the stock kernel's /proc/uptime.
timing = r" ms=(?:[0-9]+/){6}-/[0-9]+\n"


def timed_pick(log, label, image):
    return re.search(fr"^{label} radio_pick driver=diag reason=armed out=1 fw={image}" + timing, log, re.M)


boot = (re.search(r'BOOT_ID=(\S+)', log) or [None, '?'])[1]
check('the stock kernel reached the guest init (Linux version 3.0.35)', 'Linux version 3.0.35' in log and 'BOOT_ID=' in log)
if full_boot.returncode:
    print(full_boot.stderr.strip())
check('actual tmpfs ENOSPC: no override or mount, live core and SDIO, startup finished',
      full_boot.returncode == 0 and 'TMP_ENOSPC' in full_log and 'FW_MOUNT 0' in full_log
      and 'INITSTATE live' in full_log and 'START_WIFI rc=0' in full_log
      and 'FW_LOADABLE md5sum:' in full_log and re.search(r'^wl12xx_sdio .* Live', full_log, re.M))
check('prerequisites loaded (mmc_core, rfkill)', 'PREREQ mmc_core rc=0' in log and 'PREREQ rfkill rc=0' in log)
if first_boot.returncode:
    print(first_boot.stderr.strip())
check('first start without want selects the stock image with the diagnostic module',
      first_boot.returncode == 0 and 'FW_WANT absent' in first_log and
      timed_pick(first_log, 'PICK_LINE', 'stock') and
      f'HANDOFF 0 {wl128x_fw.STOCK_MD5}' in first_log)
check('first start finishes Wi-Fi startup with live SDIO and stock firmware at interface-up',
      'START_WIFI rc=0' in first_log and re.search(r'^wl12xx_sdio .* Live', first_log, re.M) and
      f'AT_INTERFACE 0 {wl128x_fw.STOCK_MD5}' in first_log)
check('the selector chose the copy with the tim image requested by the daemon',
      'FW_WANT fw=tim gen=1 seq=1\n' in log and
      timed_pick(log, 'PICK_LINE', 'tim'))
check('the attempt recorded with this boot and its image before the insertion (state boot, out=1, fw=tim)',
      f'STATE cmutune-radio 2 boot={boot} out=1 retired=- ' in log and ' fw=tim bad=- ' in log)
check('live sysfs state and pinned tim at the helper path with no boot-time mount',
      'INITSTATE live' in log and 'FW_MOUNT 0' in log and
      f'FW_LOADABLE {wl128x_fw.IMAGES["tim"][1]}  /lib/firmware/3.0.35/' in log)
check('stock firmware helper delivers pinned tim on acceptance, stock on fallback and ENOSPC',
      'PERSIST_HIDDEN 0' in log and f'HANDOFF 0 {wl128x_fw.IMAGES["tim"][1]}' in log and
      all(f'HANDOFF 0 {wl128x_fw.STOCK_MD5}' in text for text in (stock_log, full_log)))
check('stock helper at interface-up with all flash sources hidden',
      f'AT_INTERFACE 0 {wl128x_fw.IMAGES["tim"][1]}' in log and
      all(f'AT_INTERFACE 0 {wl128x_fw.STOCK_MD5}' in text for text in (stock_log, full_log)))
mods = log[log.find('MODULES_BEGIN'):log.find('MODULES_END')]
wl = re.search(r'^wl12xx (\d+) \d+ \S+ Live', mods, re.M)
check('the kernel loaded the copy: wl12xx Live', bool(wl))
check('wl12xx_sdio, mac80211 and cfg80211 loaded with it (mac80211 used by wl12xx)',
      bool(re.search(r'^wl12xx_sdio \d+ \d+ .* Live', mods, re.M)) and bool(re.search(r'^mac80211 \d+ \d+ wl12xx,', mods, re.M)))
check('the module in the kernel is the copy (core size above the stock control boot\'s)',
      bool(wl) and bool(stock_wl) and int(wl[1]) > int(stock_wl[1]))
check('start_wifi.sh ran to its end (exit 0)', 'START_WIFI rc=0' in log)
# no SDIO card: the driver never probes, so the ieee80211 debugfs directory exists and is EMPTY (no wiphy, so no
# txdiag_v2 node either: that node and the fixed reads are checked by wl12xx_diag_test.py and fwread_test)
check('no card in the VM: the ieee80211 debugfs directory is empty (no wiphy)', bool(re.search(r'^DEBUGFS $', log, re.M)))
check('a second selector run keeps the first admission witness',
      'PICK_AGAIN rc=1' in log and timed_pick(log, 'PICK_AGAIN_LINE', 'tim'))
# an oops from the guest init on (the module loads); the kernel's own boot under QEMU sometimes oopses in the
# display driver's ipu_task_thread at about 0.9 s, before any module (vm3 stock control, 2026-11-25): not ours
def clean(text):
    t = text[text.find('BOOT_ID='):] if 'BOOT_ID=' in text else text
    return 'Oops' not in t and 'Kernel panic' not in t and 'Unable to handle' not in t
check('no kernel oops or panic from the guest init on', clean(log))
smods = stock_log[stock_log.find('MODULES_BEGIN'):stock_log.find('MODULES_END')]
sw = re.search(r'^wl12xx (\d+) \d+ \S+ Live', smods, re.M)
check('stock control (selector absent): the stock module through the literal line (Live), no selector line, start_wifi rc 0',
      bool(sw) and 'PICK_LINE \n' in stock_log + '\n' and 'radio_pick driver=' not in stock_log and 'FW_MOUNT 0' in stock_log
      and 'START_WIFI rc=0' in stock_log and clean(stock_log))
print(f'(stock control: wl12xx core size {sw[1] if sw else "?"}; console: {os.path.join(OUT, "console-stock.log")})')
print(f'(wl12xx core size {wl[1] if wl else "?"}; console: {os.path.join(OUT, "console.log")}; docker rc {r.returncode})')
print(f'{passed} passed, {failed} failed')
sys.exit(1 if failed else 0)
