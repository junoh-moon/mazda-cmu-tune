#!/bin/sh
# Release stage 3 (G3, G4): exact-ARM suite tests/run_arm_all.sh under
# qemu-arm with the original LDS runtime, the AA stock root and libpatch
# 0.10.0, then the AA install probe again with libpatch 0.9.1 (the vehicle's
# version). Fails closed on any non-zero exit, ARM_TIMING_FAILED != 0, any
# skip (host-lib.sh, as the host stage: AGENTS.md rule 5) or a missing
# probe-0.9.1 input.
#   MX5DR_ARM_SHARD=i/n sh tools/release/arm.sh [WORK]
# Give each pod its own WORK, as for the unsharded stage. The 0.9.1 probe
# runs once, in shard 1. --list-cases lists coverage for the same selection.
. "$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)/common.sh"
. "$REL_TOOLS/host-lib.sh"
probe091_shard() {
    case ${MX5DR_ARM_SHARD:-1/1} in 1/*) return 0 ;; *) return 1 ;; esac
}
if [ "${1:-}" = --list-cases ]; then
    [ "$#" -eq 1 ] || exit 2
    sh "$REL_TOOLS/../../tests/run_arm_all.sh" --list-cases || exit $?
    if probe091_shard; then echo aa-install-probe-0.9.1; fi
    exit 0
fi
rel_work "${1:-}"
stage_begin arm
need MX5DR_STOCK_ROOT; need MX5DR_LIBPATCH
if probe091_shard; then need MX5DR_LIBPATCH_091; fi
toolchain_env; qemu_env
cd "$SRC" || exit 1
export MX5DR_ARM_BUILD="$WORK/arm"
export MX5DR_LDS_STOCK="${MX5DR_LDS_STOCK:-$MX5DR_STOCK_ROOT}"
export MX5DR_AA_STOCK="${MX5DR_AA_STOCK:-$MX5DR_STOCK_ROOT}"
export MX5DR_LIBPATCH MX5DR_PROOT="${MX5DR_PROOT:-$(command -v proot || true)}"
out=$WORK/evidence/arm-tests.txt
wait_load
nice -n "$REL_NICE" sh tests/run_arm_all.sh > "$out" 2>&1
e=$?; echo "EXIT=$e" >> "$out"
p=0
if probe091_shard; then
    echo 'ARM_CASE=aa-install-probe-0.9.1' >> "$out"
    echo '== AA install probe with libpatch 0.9.1 (vehicle version)' >> "$out"
    MX5DR_LIBPATCH=$MX5DR_LIBPATCH_091 nice -n "$REL_NICE" sh tests/adapter/run_aa_install_probe.sh >> "$out" 2>&1
    p=$?; echo "PROBE091_EXIT=$p" >> "$out"
fi
skipped=$(aadr_skips "$out"); printf '%s\n' "$skipped" >> "$out"
grep -E '^(ARM_TIMING_RETRIES|ARM_TIMING_FAILED)=|^EXIT=|^PROBE091_EXIT=' "$out"
printf '%s\n' "$skipped"
evidence arm-tests.txt
[ "$e" = 0 ] && [ "$p" = 0 ] || exit 1
grep -q '^ARM_TIMING_FAILED=0$' "$out" || exit 1
[ "$skipped" = 'AA DR skips: 0' ] || exit 1
