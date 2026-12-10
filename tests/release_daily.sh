#!/usr/bin/env bash
# Run one daily slice or all slices in a provisioned Linux checkout.
set -euo pipefail
cd "$(dirname "$0")/.."
ROOT=$PWD
groups=(host pack arm stock blm replay unified)
if (( $# )); then groups=("$@"); fi

# Workers may supply absolute paths. Standalone runs use the release settings.
configured_path() (
    name=$1
    if [[ -z ${!name:-} ]]; then
        . ./release.conf
        if [[ -f release.local.conf ]]; then . ./release.local.conf; fi
    fi
    realpath -m "${!name}"
)
MX5DR_STOCK_ROOT=$(configured_path MX5DR_STOCK_ROOT)
QEMU_ARM=$(configured_path QEMU_ARM)
MX5DR_PROOT=$(configured_path MX5DR_PROOT)
MX5_TOOLCHAIN=$(configured_path MX5_TOOLCHAIN)
export MX5DR_STOCK_ROOT QEMU_ARM MX5DR_PROOT MX5_TOOLCHAIN
export CROSS_COMPILE=${CROSS_COMPILE:-$MX5_TOOLCHAIN/bin/arm-cortexa9_neon-linux-gnueabi-}
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT

arm_build() {
    if [[ -z ${MX5DR_ARM_BUILD:-} ]]; then
        export MX5DR_ARM_BUILD=$work/arm
        python3 aa-dr/tools/build_arm.py --toolchain "$MX5_TOOLCHAIN" --wireless --build-dir "$MX5DR_ARM_BUILD"
    fi
    test -s "$MX5DR_ARM_BUILD/libmx5dr.so"
}
bundle() {
    if [[ -z ${BUNDLE:-} ]]; then
        arm_build
        BUNDLE=$work/bundle
        sh aa-dr/packaging/make_bundle.sh --wireless --shell-only --default-mode=BETA "$MX5DR_ARM_BUILD/libmx5dr.so" "$BUNDLE"
    fi
    export MX5DR_RELEASE_BUNDLE=$BUNDLE
}

for group in "${groups[@]}"; do
    echo "== release daily $group"
    case $group in
        host)
            sh waa/tests/proot_leftovers_test.sh
            make -C aa-dr test-core test-sensors test-build-deps
            ;;
        pack)
            arm_build
            bundle
            capture=test_waa_capture.MonitorSave
            big_stick=$capture.test_monitor_save_accounts_for_large_stick_in_stock_ash
            test -x "$QEMU_ARM" && test -s "$MX5DR_STOCK_ROOT/bin/busybox" || { echo "Missing stock BusyBox or QEMU" >&2; exit 1; }
            (
                cd aa-dr/tests/packaging
                # The release host stage supplies stock binaries but no candidate ARM build.
                unset MX5DR_ARM_BUILD
                python3 -m unittest -v "$big_stick" \
                    "$capture.test_monitor_save_charges_both_members_against_one_space_budget" \
                    "$capture.test_monitor_save_budget_stops_if_path_does_not_shrink" 2>&1 | tee "$work/no-build.log"
            )
            if ! grep -qx OK "$work/no-build.log" &&
               ! { grep -q '^test_monitor_save_accounts_for_large_stick_in_stock_ash .* \.\.\. skipped ' "$work/no-build.log" &&
                   grep -qx 'OK (skipped=1)' "$work/no-build.log"; }; then
                echo "Unexpected no-build packaging skip list" >&2; exit 1
            fi
            (
                cd aa-dr/tests/packaging
                python3 -m unittest -v "$big_stick" test_capture_finish test_collector_accounts test_collector_no_smdb \
                    test_hash_helper test_install_defaults test_preload_exports test_reboot_cmu \
                    test_startup_diagnostics test_storage test_waa_selftest_timeout_qemu 2>&1 | tee "$work/pack.log"
            )
            grep -qx OK "$work/pack.log" || { echo "Built packaging slice skipped tests" >&2; exit 1; }
            ;;
        arm)
            arm_build
            make -C aa-dr gate-soak-build GATE_WORK="$work/gates"
            sysroot=$("${CROSS_COMPILE}gcc" -print-sysroot)
            make -C waa "$work/arm-tests/stream_fixture" ARM_BUILD="$work/arm-tests" \
                ARM_CC="${CROSS_COMPILE}gcc" ARM_SYSROOT="$sysroot"
            rc=0
            python3 waa/tests/daemon/selftest_live.py "$QEMU_ARM" "$MX5DR_PROOT" "$MX5DR_STOCK_ROOT" \
                "$work/arm-tests/stream_fixture" || rc=$?
            sh waa/tests/proot_leftovers.sh "$MX5DR_STOCK_ROOT" "$rc"
            mkdir -p "$work/bin"
            ln -sf "$QEMU_ARM" "$work/bin/qemu-arm"
            PATH="$work/bin:$PATH" QEMU_SYSROOT="$sysroot" \
                MX5DR_ARM_SHARD=7/56 sh aa-dr/tests/run_arm_all.sh
            ;;
        stock)
            arm_build
            bundle
            MX5DR_GATE_WORK="$work/g7" python3 -I aa-dr/tests/gates/g7_menus.py --bundle "$BUNDLE" | tee "$work/g7.log"
            grep -Eq '^SUMMARY G7 menus: [0-9]+/[0-9]+ checks passed, 0 skipped$' "$work/g7.log"
            MX5DR_GATE_WORK="$work/acc" python3 -I waa/tests/e2e/boot_powercut.py --bundle "$BUNDLE"
            sh waa/tests/vwin/run.sh
            ;;
        blm)
            arm_build
            WAA_STOCK=$MX5DR_STOCK_ROOT WAA_PROOT=$MX5DR_PROOT \
                WAA_LIBPATCH=${WAA_LIBPATCH:-$(configured_path MX5DR_LIBPATCH)} \
                WAA_LIBPATCH_CONF=$(configured_path WAA_LIBPATCH_CONF) \
                WAA_PROFILES=stock bash waa/tests/blm/run.sh --levels L1
            ;;
        replay)
            # Drive the same previous/candidate comparator using the host test's
            # authored tunnel trip. Keep both replay outputs in the temporary work dir.
            mkdir "$work/trip"
            (cd aa-dr/tests/replay && python3 -c '
import sys
from test_replay_beta import BOOT, write_fixture
write_fixture(sys.argv[1])
print(sys.argv[1], BOOT)' "$work/trip") > "$work/chain"
            (
                . ./release.conf
                if [[ -f release.local.conf ]]; then . ./release.local.conf; fi
                export G11_BASE_COMMIT G11_BASE_ARGS G11_CAND_ARGS
                git cat-file -e "$G11_BASE_COMMIT^{commit}"
                G11_CAND_SRC="$PWD/aa-dr" MX5DR_REPLAY_CHAIN="$work/chain" sh aa-dr/tests/gates/g11_replay.sh "$work/replay" || {
                    tail -n 25 "$work/replay/g11.log" >&2
                    exit 1
                }
                # Failing control (review 2026-12-11): one changed byte of one sent LOCATION (the latitude's
                # lowest byte of a replaced position in the middle of the tunnel) must fail the comparison,
                # and the sent-bytes dump must be the only file that differs.
                payload=$(ls "$work/replay/cand/"*.payload)
                python3 -I -c '
import sys
lines = open(sys.argv[1]).read().splitlines()
replaced = [i for i, line in enumerate(lines) if line.split()[2] == "3"]
assert len(replaced) > 10, len(replaced)
at = replaced[len(replaced) // 2]
t, mode, choice, data = lines[at].split()
lines[at] = " ".join((t, mode, choice, data[:16] + "%02x" % (int(data[16:18], 16) ^ 1) + data[18:]))
open(sys.argv[1], "w").write("\n".join(lines) + "\n")' "$payload"
                if G11_COMPARE_ONLY=1 G11_CAND_SRC="$PWD/aa-dr" MX5DR_REPLAY_CHAIN="$work/chain" \
                        sh aa-dr/tests/gates/g11_replay.sh "$work/replay" > "$work/control.log"; then
                    echo 'G11 control: a changed sent byte passed the comparison' >&2
                    exit 1
                fi
                [[ "$(grep -c '^DIFF' "$work/control.log")" == 1 ]] && grep -qx "DIFF ${payload##*/}" "$work/control.log" || {
                    echo 'G11 control: the sent-bytes dump must be the one file that differs' >&2
                    cat "$work/control.log" >&2
                    exit 1
                }
                echo "G11 control: one changed sent byte fails the comparison (DIFF ${payload##*/})"
            )
            # G11 allows private boots with no position rows. This fixture has positions.
            for csv in "$work/replay/cand/"*.csv; do test -s "$csv"; done
            ;;
        unified)
            SM=${SM:-$(configured_path MX5DR_VEHICLE_EXPORT)/jci/sm}
            libpatch=${WAA_LIBPATCH:-$(configured_path MX5DR_LIBPATCH)}
            python3 -I tests/release_sh_test.py
            python3 -I tools/build_package.py --car-sm "$SM" --rootfs "$MX5DR_STOCK_ROOT" \
                --out out/cmutune --arm-cc "${CROSS_COMPILE}gcc"
            python3 -I tests/syslog_rules_test.py "$MX5DR_STOCK_ROOT" "$QEMU_ARM" out/cmutune-oracle/rules.xml
            python3 -I tests/usbquiet_test.py "$MX5DR_STOCK_ROOT" "$QEMU_ARM" "${CROSS_COMPILE}gcc"
            python3 -I tests/wl128x_fw_test.py "$MX5DR_STOCK_ROOT"
            TEST_SHELL=sh sh tests/radio_pick_test.sh "$MX5DR_STOCK_ROOT"
            sh tests/touch_wireless_stock.sh "$SM" "$MX5DR_STOCK_ROOT"
            cat > "$work/carsh" <<'CARSH'
#!/bin/sh
exec "$QEMU_ARM" -L "$MX5DR_STOCK_ROOT" "$MX5DR_STOCK_ROOT/bin/busybox" sh "$@"
CARSH
            chmod +x "$work/carsh"
            for shell in sh 'busybox sh' "$work/carsh"; do
                TEST_SHELL="$shell" sh tests/aatouch_test.sh "$SM" "$MX5DR_STOCK_ROOT" "$(dirname "$libpatch")"
            done
            ;;
        *) echo "Usage: $0 [host|pack|arm|stock|blm|replay|unified ...]" >&2; exit 2 ;;
    esac
    echo "PASS release daily $group"
done
