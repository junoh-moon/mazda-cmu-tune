#!/bin/sh
# Release stage 6 (G7, G8, G9, G16, WAA): the tracked stock-BusyBox gates of
# tests/gates on the unpacked release bundle, then the wireless AA qemu
# proofs of the in-memory changes to the stock aap_service (waa/tests:
# aacfix = adapter, slot repair, video measurement; receiver = stock
# aap_service with the fake phone, AAC first, either sink, oem-aa-mod
# alongside; vwin = the video window; ping = the ping and receive timeouts; vpudec = the
# decoder's display drop), the shim in the real BLM (blm), the joined daemon + BLM + receiver
# chain (e2e) and the ARM daemon under qemu-user (daemon-arm). Each gate writes
# WORK/evidence/stock-NAME.txt; WORK/evidence/stock-summary.txt lists every
# gate with its exit code and skip count. A skipped gate (exit 77) fails the
# stage, and so does a skipped check inside a gate that exits 0 (host-lib.sh:
# G7's SKIP-CHECK, emu.py's CHECK SKIP; AGENTS.md rule 5).
#   sh tools/release/stock.sh [WORK]
# Inputs: MX5DR_STOCK_ROOT, MX5DR_PROOT, QEMU_ARM, MX5DR_LIBPATCH_DIR
# (oem-aa-mod 0.9.1 folder), MX5DR_VEHICLE_EXPORT (private, touch/menu-6 gates),
# REL_PREVIOUS_TAG and REL_PREVIOUS_SHA256 (previous public ZIP for G8/G16,
# downloaded with gh), REL_G9_STRIDE (1 = every cut point), REL_GATE_FLAGS
# (extra G8 flags, e.g. '--trace-cleanup no'),
# MX5DR_GATE_TOGGLES (G7 menu list of the candidate). The waa gates also use
# the pinned toolchain (build stage), MX5DR_LIBPATCH's folder (oem-aa-mod
# 0.10.0: libpatch-aap_service.so, resources/) and Python cryptography.
# WAA_CAR_PROFILE supplies the car profile to BLM and e2e, and WAA_LIBPATCH_CONF
# supplies the car's libpatch configuration to BLM's recovery cases.
. "$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)/common.sh"
. "$REL_TOOLS/host-lib.sh"
rel_work "${1:-}"
stage_begin stock
need MX5DR_STOCK_ROOT; need REL_PREVIOUS_TAG; need REL_PREVIOUS_SHA256; need MX5DR_LIBPATCH
need WAA_CAR_PROFILE; need WAA_LIBPATCH_CONF
qemu_env
# the waa gates' cross compiler: the pinned toolchain the build stage put into the source tree
cross=$SRC/tools/m3-toolchain/bin/arm-cortexa9_neon-linux-gnueabi-
[ -x "${cross}gcc" ] || die "toolchain missing at ${cross}gcc (run build.sh)"
cd "$SRC" || exit 1
export MX5DR_GATE_NICE=19
prev=$WORK/previous/mazda-aa-dr-$REL_PREVIOUS_TAG.zip
if [ ! -s "$prev" ]; then
    mkdir -p "$WORK/previous"
    gh release download "$REL_PREVIOUS_TAG" --repo "$REPO" --pattern "mazda-aa-dr-$REL_PREVIOUS_TAG.zip" --dir "$WORK/previous" || exit 1
fi
echo "$REL_PREVIOUS_SHA256  $prev" | sha256sum -c - || exit 1
cand=$WORK/unpacked
summary=$WORK/evidence/stock-summary.txt
: > "$summary"
rc=0
gate() {  # gate NAME CMD...
    name=$1; shift
    wait_load
    echo "== $name start $(date -u +%H:%M:%SZ)"
    f=$WORK/evidence/stock-$name.txt
    MX5DR_GATE_WORK=$WORK/gates/$name "$@" > "$f" 2>&1
    e=$?
    last=$(grep -E '^SUMMARY|^G[0-9]+:|PASS|^SKIP' "$f" | tail -1)
    sk=$(aadr_skips "$f" "$name"); printf '%s\n' "$sk" >> "$f"
    echo "$name exit=$e skips=$(printf '%s\n' "$sk" | sed -n '1s/.* skips: //p') $last" | tee -a "$summary"
    evidence "stock-$name.txt"
    [ "$e" = 0 ] && [ "$sk" = "$name skips: 0" ] || rc=1
}
gate g7-cmu-emulation python3 "$GATES"/g7_cmu_emulation.py --bundle "$cand"
gate g7-multiboot python3 "$GATES"/g7_multiboot.py --bundle "$cand"
gate g7-menus python3 "$GATES"/g7_menus.py --bundle "$cand"
gate g7-touch-A python3 "$GATES"/g7_touch.py --bundle "$cand" --scenario A
gate g7-touch-B python3 "$GATES"/g7_touch.py --bundle "$cand" --scenario B
if [ -n "${MX5DR_VEHICLE_EXPORT:-}" ] && [ -n "${MX5DR_LIBPATCH_DIR:-}" ]; then
    gate g7-menu6-replica nice -n 19 python3 tests/packaging/replica_clean_uninstall.py --stock "$MX5DR_STOCK_ROOT" \
        --bundle "$cand" --work "$WORK/gates/menu6" --proot "${MX5DR_PROOT:-proot}" --qemu "$QEMU_ARM" \
        --vehicle "$MX5DR_VEHICLE_EXPORT" --libpatch "$MX5DR_LIBPATCH_DIR"
else
    echo 'g7-menu6-replica exit=77 SKIP: MX5DR_VEHICLE_EXPORT/MX5DR_LIBPATCH_DIR unset' | tee -a "$summary"
    rc=1
fi
# shellcheck disable=SC2086
gate g8-upgrade python3 "$GATES"/g8_upgrade.py --previous "$prev" --previous-sha256 "$REL_PREVIOUS_SHA256" \
    --candidate "$cand" ${REL_GATE_FLAGS:-}
gate g16-rollback python3 "$GATES"/g16_rollback.py --candidate "$cand" --previous "$prev" \
    --previous-sha256 "$REL_PREVIOUS_SHA256"
gate g9-powerloss python3 "$GATES"/g9_powerloss.py --candidate "$cand" --stride "${REL_G9_STRIDE:-1}"
# The wireless AA proofs (about 6 min together on the 4-core server, tests/gates/README_KO.md): built from this
# commit's waa/ sources against the stock root, so they run whether or not REL_WIRELESS packs the payload.
# Both the stock and car profiles are required in release verification.
unset WAA_PROFILE WAA_PROFILES
oem=$(dirname "$MX5DR_LIBPATCH")
# WORK/source is a link to mono/aa-dr: a path through "source/.." only works physically (this
# server's sh resolves a script's own `cd "$(dirname "$0")"` textually and cannot enter it).
waa=$(cd -P -- "$SRC/.." && pwd -P)/waa/tests || die 'cannot resolve the waa tests beside the source'
pr=${MX5DR_PROOT:-$(command -v proot || echo proot)}
gate waa-aacfix env MX5DR_STOCK_ROOT="$MX5DR_STOCK_ROOT" MX5DR_PROOT="$pr" CROSS_COMPILE="$cross" \
    WAA_OEM_DIR="$oem" sh "$waa"/aacfix/run.sh
gate waa-receiver env WAA_STOCK="$MX5DR_STOCK_ROOT" WAA_PROOT="$pr" CROSS_COMPILE="$cross" \
    WAA_OEM_XML="$oem/resources/aap_system_attributes_UCP.xml" bash "$waa"/receiver/run.sh
gate waa-vwin env MX5DR_STOCK_ROOT="$MX5DR_STOCK_ROOT" MX5DR_PROOT="$pr" CROSS_COMPILE="$cross" \
    sh "$waa"/vwin/run.sh
gate waa-ping env MX5DR_STOCK_ROOT="$MX5DR_STOCK_ROOT" MX5DR_PROOT="$pr" CROSS_COMPILE="$cross" \
    sh "$waa"/ping/run.sh
gate waa-vpudec env MX5DR_STOCK_ROOT="$MX5DR_STOCK_ROOT" MX5DR_PROOT="$pr" CROSS_COMPILE="$cross" \
    sh "$waa"/vpudec/run.sh
# The shim, the joined chain and the ARM daemon (until 2026-11-25 in no release stage: the BLM gate's
# L4h failed in most full runs for three releases unseen). blm and e2e need an aa-dr ARM build with the
# wireless payload (e2e preloads its libwaa-aacfix.so); the build stage makes one only with
# REL_WIRELESS, so this stage builds its own (about 25 s) from the same source and toolchain.
warm=$WORK/gates/waa-arm
rm -rf "$warm"
nice -n "${REL_NICE:-10}" python3 tools/build_arm.py --toolchain "$SRC/tools/m3-toolchain" --build-dir "$warm" --wireless \
    > "$WORK/evidence/stock-waa-arm-build.txt" 2>&1 || { echo 'waa-arm-build exit=1' | tee -a "$summary"; rc=1; }
gate waa-blm env WAA_STOCK="$MX5DR_STOCK_ROOT" WAA_PROOT="$pr" QEMU_ARM="$QEMU_ARM" CROSS_COMPILE="$cross" \
    WAA_LIBPATCH="$MX5DR_LIBPATCH" MX5DR_ARM_BUILD="$warm" WAA_CAR_PROFILE="$WAA_CAR_PROFILE" \
    WAA_LIBPATCH_CONF="$WAA_LIBPATCH_CONF" bash "$waa"/blm/run.sh
gate waa-e2e env WAA_STOCK="$MX5DR_STOCK_ROOT" WAA_PROOT="$pr" QEMU_ARM="$QEMU_ARM" CROSS_COMPILE="$cross" \
    WAA_LIBPATCH="$MX5DR_LIBPATCH" MX5DR_ARM_BUILD="$warm" WAA_CAR_PROFILE="$WAA_CAR_PROFILE" \
    sh "$waa"/e2e/run.sh
set --
[ "${REL_WIRELESS:-}" != 1 ] || set -- --bundle "$cand"
gate waa-boot-powercut env CROSS_COMPILE="$cross" MX5DR_PROOT="$pr" MX5DR_ARM_BUILD="$warm" \
    WAA_LIBPATCH="$MX5DR_LIBPATCH" python3 -I "$waa"/e2e/boot_powercut.py "$@"
gate waa-daemon-arm env QEMU_ARM="$QEMU_ARM" QEMU_ROOTFS="$MX5DR_STOCK_ROOT" ARM_TOOLCHAIN="$SRC/tools/m3-toolchain" \
    sh "$waa"/daemon/run_arm.sh
cat "$summary"
evidence stock-summary.txt
exit $rc
