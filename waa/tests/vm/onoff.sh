#!/usr/bin/env bash
# One on/off VM boot (see README "On/off boots"). Usage:
#   onoff.sh <name> <plan> <bundle.zip> <previous run name | factory> [seconds]
# Boots the original kernel + stock rootfs with the persistent state left by <previous run> (or none),
# the bundle unpacked as the stick's contents, and onoff_init.sh as PID 1; the driver follows <plan>
# (onoff.py). Afterwards the persistent state the guest dumped at shutdown is verified (sha256) and
# unpacked to <out>/<name>/persist/ for the next boot. Env: WAA_ONOFF_OUT (default
# <main>/private/research/wireless-aa-20261118/vm/onoff-20261119/runs).
set -euo pipefail
name=$1; plan=$2; bundle=$3; prev=$4; seconds=${5:-1500}
here=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
main=$(dirname "$(git -C "$here" rev-parse --path-format=absolute --git-common-dir)")
export WAA_VM_OUT=${WAA_ONOFF_OUT:-$main/private/research/wireless-aa-20261118/vm/onoff-20261119/runs}
mkdir -p "$WAA_VM_OUT"
[ -e "$WAA_VM_OUT/$name" ] && { echo "exists: $WAA_VM_OUT/$name" >&2; exit 1; }
stage=$(mktemp -d "$WAA_VM_OUT/.stage-$name.XXXXXX")
trap 'rm -rf "$stage"' EXIT
mkdir -p "$stage/waa/usb" "$stage/waa/persist"
cp "$here/onoff_init.sh" "$stage/init"
cp "$here/vm_reduce.awk" "$here/vm_reduce.sh" "$here/mkstick.sh" "$here/evidence.sh" "$stage/waa/"
unzip -q "$bundle" -d "$stage/waa/usb"
if [ "${WAA_ONOFF_DIAG:-0}" = 1 ]; then  # diagnostic boot (README): VM peer stand-ins + launcher SM-name workaround
    mkdir -p "$stage/waa/diag"
    "${CROSS_COMPILE:-$main/aa-dr/tools/m3-toolchain/bin/arm-cortexa9_neon-linux-gnueabi-}gcc" -O2 -shared -fPIC \
        -o "$stage/waa/diag/vm_peers.so" "$here/vm_peers.c" -lpthread
    : > "$stage/waa/diag/launcher"
fi
if [ "$prev" != factory ]; then
    p=$WAA_VM_OUT/$prev/persist
    for f in rootfs.tgz dp.tgz deleted.list newdirs.list; do [ -f "$p/$f" ] || { echo "missing $p/$f" >&2; exit 1; }; done
    cp "$p/rootfs.tgz" "$p/dp.tgz" "$p/deleted.list" "$p/newdirs.list" "$stage/waa/persist/"
fi
export WAA_VM_OVERLAY=$stage
export WAA_VM_FLAGS="--tcg multi"
export WAA_VM_APPEND="waa_end=$((seconds + 600)) nohlt waa_date=$(date -u +%F_%T) waa_plan=$plan"
# Same graph as V2 (vm/REPORT.md V1/V2) plus blm_nms_svc (V3); bds is REAL here (the launcher needs
# its process and argv). Stubs replace only services that fail for hardware the VM lacks.
rc=0
"$here/run.sh" "$name" onoff:run "$seconds" --add jciCDRP --add jciLDS --add blm_nms_svc --probe \
    --stub jciVBS --stub system_mazda_my14 --stub jciBLMTIME --stub audio_control --stub jciNativegui \
    --stub jciMMUI --stub jciUpdateS --stub jciUpdatea || rc=$?
out=$WAA_VM_OUT/$name
{ echo "bundle=$(sha256sum "$bundle")"; echo "previous=$prev"; echo "plan=$plan"; } > "$out/inputs.txt"
python3 - "$out" <<'EOF' || rc=3
import base64, hashlib, io, sys, tarfile
from pathlib import Path
out = Path(sys.argv[1])
lines = (out / 'console.log').read_text(errors='replace').splitlines()
try:
    i = max(k for k, l in enumerate(lines) if l.startswith('WAA_PERSIST_BEGIN '))
except ValueError:
    print('persist: no dump in console.log'); sys.exit(3)
_, sha, size = lines[i].split()[:3]
j = next(k for k in range(i + 1, len(lines)) if lines[k].startswith('WAA_PERSIST_END'))
data = base64.b64decode(''.join(l.strip() for l in lines[i + 1:j]))
ok = hashlib.md5(data).hexdigest() == sha and len(data) == int(size)
print(f'persist: {len(data)} B md5 (stock BusyBox has no sha256sum) {"ok" if ok else "MISMATCH"}')
if not ok:
    sys.exit(3)
(out / 'persist').mkdir()
tarfile.open(fileobj=io.BytesIO(data)).extractall(out / 'persist', filter='data')
print('persist files:', sorted(p.name for p in (out / 'persist').iterdir()))
EOF
exit $rc
