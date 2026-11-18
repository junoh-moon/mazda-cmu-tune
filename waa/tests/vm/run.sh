#!/usr/bin/env bash
# Run one waa system-VM scenario in a disposable container (see README.md).
# Usage: run.sh <name> <scenario mod:func> <seconds> [mkconf args...]
# Env: WAA_VM_OUT (default <main>/private/research/wireless-aa-20261118/vm/runs), WAA_VM_KERNEL (zImage),
#      WAA_VM_APPEND (extra kernel args), WAA_VM_OVERLAY (extra dir merged over the rootfs; caller reports it),
#      WAA_VM_SHIM (libwaa-jciaapa.so to install as /waa/libwaa-jciaapa.so), WAA_VM_FLAGS (extra vmrun flags).
set -euo pipefail
name=$1; scenario=$2; seconds=$3; shift 3
here=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd)
main=$(dirname "$(git -C "$here" rev-parse --path-format=absolute --git-common-dir)")
stock=${WAA_STOCK:-$main/private/firmware/na-74.00.324A/rootfs}
outroot=${WAA_VM_OUT:-$main/private/research/wireless-aa-20261118/vm/runs}
kernel=${WAA_VM_KERNEL:-$main/private/research/wireless-aa-20261118/vm/fw/zImage}
for f in "$stock/jci/sm/sm.conf" "$kernel"; do [ -r "$f" ] || { echo "SKIP missing $f" >&2; exit 77; }; done
docker image inspect cmutune-qemu:7.2.22 >/dev/null 2>&1 || { echo 'SKIP image cmutune-qemu:7.2.22 (build vm/Dockerfile)' >&2; exit 77; }
out=$outroot/$name
[ -e "$out" ] && { echo "exists: $out" >&2; exit 1; }
mkdir -p "$out/overlay/waa"
cp "$here/guest_init.sh" "$out/overlay/init"
cp "$here/stub.sh" "$out/overlay/waa/stub.sh"
python3 "$here/mkconf.py" "$stock/jci/sm/sm.conf" "$out/overlay/waa/sm.conf" "$@" | tee "$out/mkconf.txt"
[ -n "${WAA_VM_SHIM:-}" ] && install -m 0755 "$WAA_VM_SHIM" "$out/overlay/waa/libwaa-jciaapa.so"
[ -n "${WAA_VM_OVERLAY:-}" ] && cp -a "$WAA_VM_OVERLAY/." "$out/overlay/"
(cd "$out/overlay" && find . -type f | sort | xargs sha256sum) > "$out/overlay.sha256"
free -h | tee "$out/host-free.txt"; uptime | tee -a "$out/host-free.txt"
cname=waa-vm-$name-$$
trap 'docker rm -f "$cname" >/dev/null 2>&1 || true' EXIT
docker run --rm --name "$cname" --cpus 1.5 --memory 2300m --cap-add NET_ADMIN --device /dev/net/tun \
    -v "$stock:/stock:ro" -v "$kernel:/zImage:ro" -v "$here:/vmtests:ro" -v "$here/..:/waatests:ro" \
    -v "$main/aa-dr/tests/packaging:/aadr-pack:ro" -v "$out:/out" \
    cmutune-qemu:7.2.22 sh -c "
        sh /vmtests/build_initrd.sh /stock /out/overlay /tmp/initrd.cpio.gz > /out/build.log 2>&1 &&
        sha256sum /tmp/initrd.cpio.gz >> /out/build.log &&
        PYTHONDONTWRITEBYTECODE=1 python3 /vmtests/vmrun.py --kernel /zImage --initrd /tmp/initrd.cpio.gz --out /out \
            --seconds $seconds --scenario $scenario --append '${WAA_VM_APPEND:-}' ${WAA_VM_FLAGS:-}
        rc=\$?; chown -R $(id -u):$(id -g) /out; exit \$rc"
