#!/bin/sh
# Developer PC only. Runs authored ARM fixtures in QEMU. When MX5DR_LDS_STOCK
# is provided, the LDS installation suite also executes private OEM libraries.
set -eu
# MX5DR_ARM_SHARD=i/n selects a one-based round-robin shard. With no
# selector all cases run in their original order. --list-cases prints the
# same selection without requiring the build, QEMU or the private inputs.
list_cases=0
case $#:${1:-} in
    0:) ;;
    1:--list-cases) list_cases=1 ;;
    *) echo "usage: $0 [--list-cases]" >&2; exit 2 ;;
esac
invalid_shard() { echo "invalid MX5DR_ARM_SHARD: $shard (expected i/n)" >&2; exit 2; }
shard=${MX5DR_ARM_SHARD:-1/1}
case $shard in */*) ;; *) invalid_shard ;; esac
shard_index=${shard%/*}
shard_count=${shard#*/}
case $shard_index in ''|0*|*[!0-9]*) invalid_shard ;; esac
case $shard_count in ''|0*|*[!0-9]*) invalid_shard ;; esac
[ "$shard_index" -le "$shard_count" ] || invalid_shard
case_number=0
arm_case() {
    case_number=$((case_number + 1))
    [ "$(( (case_number - 1) % shard_count + 1 ))" -eq "$shard_index" ] || return 1
    if [ "$list_cases" -eq 1 ]; then
        printf '%s\n' "$1"
        return 1
    fi
    printf 'ARM_CASE=%s\n' "$1"
}
# Match build_arm.build_environment for every compiler and QEMU child, not
# only the identity probe. Preserve explicit CROSS_COMPILE/QEMU_SYSROOT.
unset MAKEFLAGS GNUMAKEFLAGS MFLAGS MAKEOVERRIDES MAKEFILES MAKELEVEL \
    GCC_EXEC_PREFIX COMPILER_PATH LIBRARY_PATH CPATH C_INCLUDE_PATH \
    CPLUS_INCLUDE_PATH DEPENDENCIES_OUTPUT SUNPRO_DEPENDENCIES LD_RUN_PATH
# QEMU also inherits guest loader settings. The loader test adds only its
# selected production preload explicitly with qemu-arm -E below.
unset LD_LIBRARY_PATH LD_PRELOAD LD_AUDIT QEMU_SET_ENV QEMU_UNSET_ENV QEMU_LD_PREFIX
# MX5DR_ARM_GUEST_LIBDIR (optional): the guest LD_LIBRARY_PATH for every qemu-arm
# run. The toolchain sysroot has no zlib and the collector dlopens libz.so.1, so
# release.sh points it at a directory holding only the stock root's libz.so.1.
if [ -n "${MX5DR_ARM_GUEST_LIBDIR:-}" ]; then
    QEMU_SET_ENV=LD_LIBRARY_PATH=$MX5DR_ARM_GUEST_LIBDIR
    export QEMU_SET_ENV
fi
LC_ALL=C
MX5_PHYSICAL_LANE=0
MX5DR_TEST_EMULATED=1
export LC_ALL MX5_PHYSICAL_LANE MX5DR_TEST_EMULATED
[ "$list_cases" -eq 1 ] || echo 'functional evidence only under emulation; the host lane judges'
project=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
build=$project/build/arm-full-tests
QEMU_SYSROOT=${QEMU_SYSROOT:-}
if [ "$shard_count" -gt 1 ]; then
    build=$build-$shard_index-of-$shard_count
fi
verify_inputs() {
    if [ -n "${MX5DR_ARM_BUILD:-}" ]; then
        python3 tools/check_arm_test_inputs.py --library "$preload" \
            --cross-prefix "$CROSS_COMPILE" --sysroot "$QEMU_SYSROOT" \
            --release-build "$MX5DR_ARM_BUILD"
    else
        python3 tools/check_arm_test_inputs.py --library "$preload" \
            --cross-prefix "$CROSS_COMPILE" --sysroot "$QEMU_SYSROOT"
    fi
}
# Legacy physical cases run through tests/run_arm_timing.sh. These are the
# LDS association/lease fixtures, writer age/lag cases, unpaced BETA
# store/token drives, and runtime ASSIST against the release DSO.
# Converted cases run once. Their hard failures reach the shard directly.
# The report lists each legacy retry as ARM_TIMING_RETRIES
# (tests/gates/README_KO.md, validation/ARM_TIMING_STABILISATION_2026-10-10.md).
timing="sh $project/tests/run_arm_timing.sh"
timing_report() {
    status=$?
    set +e
    retried=$(grep -c '^RETRIED' "$MX5DR_TIMING_LEDGER" 2>/dev/null)
    failed=$(grep -c '^FAILED' "$MX5DR_TIMING_LEDGER" 2>/dev/null)
    echo '== ARM legacy timing retry report'
    if [ "${retried:-0}" -eq 0 ] && [ "${failed:-0}" -eq 0 ]; then
        echo 'No timing-class test needed more than one attempt.'
    else
        while IFS='	' read -r kind name attempts load first; do
            echo "$kind: $name attempts=$attempts first_failure_load=$load first_failure: $first"
        done <"$MX5DR_TIMING_LEDGER"
    fi
    echo "ARM_TIMING_RETRIES=${retried:-0}"
    echo "ARM_TIMING_FAILED=${failed:-0}"
    [ "$status" -eq 0 ] || echo "ARM suite stopped with exit $status"
    exit "$status"
}
if [ "$list_cases" -eq 0 ]; then
    : "${CROSS_COMPILE:?Set the CMU-compatible compiler prefix}"
    : "${QEMU_SYSROOT:?Set its sysroot}"
    cd "$project"
    preload=${MX5DR_ARM_LIBRARY:-$project/build/libmx5dr.so}
    if [ -n "${MX5DR_ARM_BUILD:-}" ]; then
        preload=$MX5DR_ARM_BUILD/libmx5dr.so
    fi
    [ -s "$preload" ] || { echo "Missing production preload: $preload" >&2; exit 1; }
    verify_inputs
    mkdir -p "$build"
    dbus="-I$QEMU_SYSROOT/usr/include/dbus-1.0 -I$QEMU_SYSROOT/usr/lib/dbus-1.0/include"
    MX5DR_TIMING_LEDGER=$build/timing-ledger.tsv
    export MX5DR_TIMING_LEDGER
    : >"$MX5DR_TIMING_LEDGER"
    trap timing_report EXIT
fi
arch='-march=armv7-a -mtune=cortex-a9 -mfpu=neon -mfloat-abi=softfp -marm'
warn='-O2 -Wall -Wextra -Werror'
if arm_case motion-batch-test; then
    "${CROSS_COMPILE}g++" -std=c++11 $warn $arch -Isrc tests/runtime/test_motion_batch.cpp -o "$build/motion-batch-test"
    qemu-arm -L "$QEMU_SYSROOT" "$build/motion-batch-test"
fi
if arm_case data-patch-test; then
    "${CROSS_COMPILE}g++" -std=c++11 $warn $arch -Isrc tests/adapter/data_patch_test.cpp -o "$build/data-patch-test"
    qemu-arm -L "$QEMU_SYSROOT" "$build/data-patch-test"
fi
lds_fixture='tests/runtime/lds_sender_fixture.cpp -Wl,--wrap=sendto,--wrap=sendmsg'
if arm_case lds-tap-test; then
    "${CROSS_COMPILE}g++" -std=c++11 $warn $arch -Isrc tests/sensors/test_lds_tap.cpp src/runtime/config.cpp src/runtime/sha256.cpp src/runtime/lds_sideband.cpp src/runtime/lds_association_channel.cpp -pthread -lrt $lds_fixture -o "$build/lds-tap-test"
    for scenario in off invalid missing_mode missing_config disabled marker_symlink marker_error observe scrub install_failed rollback_failed cold_lost normal late_receiver sender_failed unrequested null_handle repeated association association_fork association_failed association_invalidate; do
        qemu-arm -L "$QEMU_SYSROOT" "$build/lds-tap-test" "$scenario"
    done
fi
if arm_case lds-install; then
    if [ -n "${MX5DR_LDS_STOCK:-}" ]; then
        LDS_INSTALL_BUILD="$build/lds-install" sh tests/adapter/run_lds_install.sh
    else
        echo 'SKIP: original LDS cold installer needs private MX5DR_LDS_STOCK'
    fi
fi
# The real AA BLM with the product preload and the user's third-party oem-aa-mod patch (not stored in
# this repository). Skipped, and reported as skipped, unless both private inputs are provided.
if arm_case aa-install-probe-0.10.0; then
    if [ -n "${MX5DR_AA_STOCK:-}" ] && [ -n "${MX5DR_LIBPATCH:-}" ]; then
        if MX5DR_ARM_BUILD="${MX5DR_ARM_BUILD:-$(dirname -- "$preload")}" sh tests/adapter/run_aa_install_probe.sh; then
            :
        else
            probe_status=$?
            [ "$probe_status" -eq 77 ] || exit "$probe_status"
            echo 'SKIP: AA install probe prerequisites are incomplete (see message above)'
        fi
    else
        echo 'SKIP: AA install probe needs private MX5DR_AA_STOCK and MX5DR_LIBPATCH'
    fi
fi
if arm_case lds-hooks-and-sideband; then
    "${CROSS_COMPILE}g++" -std=c++11 $warn $arch -Isrc tests/adapter/lds_hooks_test.cpp tests/adapter/lds_relay.S src/adapter/lds_hooks.cpp src/sensors/lds_lineage.cpp src/sensors/nmea_course_token.cpp src/runtime/lds_sideband.cpp -pthread -lrt -o "$build/lds-hooks-test"
    for scenario in chain prepare inactive register inline retained read_copy snapshot missing_read wrong_pointer lifetime late unwind cancel chain_mismatch endpoint endpoint_post nested_path failed_send failed_build path_unwind all_ids initialize_overlap initialize_unwind locked locked_pair locked_unknown locked_unthreaded locked_null locked_generation locked_mutex locked_native_pc locked_message_pc locked_native_fail locked_no_native locked_native_twice locked_message_twice locked_reply locked_destination locked_endpoint locked_failed_send locked_unwind locked_extra_send locked_inactive locked_clock locked_type locked_zero_request locked_endpoint_changed locked_snapshot locked_nested_send course_values course_bindings course_nested_callback course_boundary_overlap course_identity course_parse_nested course_unwind course_cancel course_open course_close course_reset course_write_boundary course_saved_read course_routes course_callback_parse course_inactive course_one_commit course_copy_twice status_values status_inheritance status_no_commit; do
        qemu-arm -L "$QEMU_SYSROOT" "$build/lds-hooks-test" "$scenario"
    done
    "${CROSS_COMPILE}g++" -std=c++11 $warn $arch -Isrc tests/runtime/test_lds_sideband.cpp src/runtime/lds_sideband.cpp -pthread -lrt -o "$build/lds-sideband-test"
    qemu-arm -L "$QEMU_SYSROOT" "$build/lds-sideband-test"
    MX5DR_LDS_FIXTURE="qemu-arm -L $QEMU_SYSROOT $build/lds-sideband-test" \
        MX5DR_LDS_HOOK_FIXTURE="qemu-arm -L $QEMU_SYSROOT $build/lds-hooks-test" \
        python3 -m unittest discover -s tests/journal -p test_lds_sideband.py -v
fi
if arm_case core-test; then
    "${CROSS_COMPILE}gcc" -std=c99 $warn -pedantic $arch -Isrc/core src/core/dr_core.c tests/core/test_core.c -lm -o "$build/core-test"
    qemu-arm -L "$QEMU_SYSROOT" "$build/core-test"
fi
if [ "$list_cases" -eq 0 ]; then
    "${CROSS_COMPILE}gcc" -std=c99 $warn -pedantic $arch -Isrc/core -c src/core/dr_core.c -o "$build/core.o"
fi
if arm_case lds-association-channel-test; then
    "${CROSS_COMPILE}g++" -std=c++11 $warn $arch -Isrc tests/runtime/test_lds_association_channel.cpp src/runtime/lds_association_channel.cpp -Wl,--wrap=pwrite -Wl,--wrap=mmap -pthread -lrt $lds_fixture -o "$build/lds-association-channel-test"
    for scenario in basic exact capacity invalidation fork stop allocation scalar_bits old_offer loss borrowing exhaustion fd_validation drain_bound malformed_map concurrent retirement_scheduled heading_presence rmc_status protocol_version; do
        qemu-arm -L "$QEMU_SYSROOT" "$build/lds-association-channel-test" "$scenario"
    done
fi
if arm_case runtime-lds-association-test; then
    "${CROSS_COMPILE}g++" -std=c++11 $warn $arch -Isrc tests/adapter/runtime_lds_association_test.cpp src/runtime/lds_sideband.cpp src/runtime/lds_request_source.cpp src/runtime/lds_association_channel.cpp src/adapter/adapter.cpp src/adapter/arm_entry.cpp src/adapter/v74_install.cpp src/adapter/arm_veneer.S src/adapter/bus_hooks.cpp src/adapter/session_hooks.cpp src/adapter/request_hooks.cpp src/adapter/request_veneer.S src/runtime/request_observer.cpp src/runtime/request_trace.cpp src/runtime/config.cpp src/runtime/sha256.cpp src/runtime/loader.cpp src/runtime/assist_worker.cpp src/navigation/pipeline.cpp src/navigation/holdout.cpp src/navigation/channel.cpp src/runtime/core_bridge.cpp "$build/core.o" -ldl -pthread -lrt -lm $lds_fixture -o "$build/runtime-lds-association-test"
    for scenario in adopted freeze audit journal_failure pre_stopped fork journal bounds drain_bus drain_session; do
        $timing "runtime-lds-association-test $scenario" qemu-arm -L "$QEMU_SYSROOT" "$build/runtime-lds-association-test" "$scenario"
    done
fi
if arm_case worker-lds-test; then
    "${CROSS_COMPILE}g++" -std=c++11 $warn $arch -Isrc tests/runtime/test_worker_lds.cpp src/runtime/lds_sideband.cpp src/runtime/lds_request_source.cpp src/runtime/lds_association_channel.cpp src/adapter/adapter.cpp src/adapter/arm_entry.cpp src/adapter/v74_install.cpp src/adapter/arm_veneer.S src/adapter/bus_hooks.cpp src/adapter/session_hooks.cpp src/adapter/request_hooks.cpp src/adapter/request_veneer.S src/runtime/request_observer.cpp src/runtime/request_trace.cpp src/runtime/config.cpp src/runtime/sha256.cpp src/runtime/loader.cpp src/runtime/assist_worker.cpp src/navigation/pipeline.cpp src/navigation/holdout.cpp src/navigation/channel.cpp src/runtime/core_bridge.cpp "$build/core.o" -ldl -pthread -lrt -lm $lds_fixture -o "$build/worker-lds-test"
    for scenario in capture occupied pre_stopped bounded malformed wrong_uid; do
        qemu-arm -L "$QEMU_SYSROOT" "$build/worker-lds-test" "$scenario"
    done
fi
if arm_case lds-request-source-test; then
    "${CROSS_COMPILE}g++" -std=c++11 $warn $arch -Isrc tests/runtime/test_lds_request_source.cpp src/runtime/lds_request_source.cpp src/runtime/lds_sideband.cpp src/runtime/request_trace.cpp -pthread -lrt -o "$build/lds-request-source-test"
    qemu-arm -L "$QEMU_SYSROOT" "$build/lds-request-source-test"
fi
if arm_case lds-source-bus-test; then
    "${CROSS_COMPILE}g++" -std=c++11 $warn $arch -Isrc tests/runtime/test_lds_source_bus.cpp src/runtime/lds_request_source.cpp src/runtime/lds_sideband.cpp src/runtime/request_trace.cpp -pthread -lrt -o "$build/lds-source-bus-test"
    qemu-arm -L "$QEMU_SYSROOT" "$build/lds-source-bus-test"
fi
if arm_case worker-lds-source-test; then
    "${CROSS_COMPILE}g++" -std=c++11 $warn $arch -Isrc tests/runtime/test_worker_lds_source.cpp src/runtime/lds_sideband.cpp src/runtime/lds_request_source.cpp src/runtime/lds_association_channel.cpp src/adapter/adapter.cpp src/adapter/arm_entry.cpp src/adapter/v74_install.cpp src/adapter/arm_veneer.S src/adapter/bus_hooks.cpp src/adapter/session_hooks.cpp src/adapter/request_hooks.cpp src/adapter/request_veneer.S src/runtime/request_observer.cpp src/runtime/request_trace.cpp src/runtime/config.cpp src/runtime/sha256.cpp src/runtime/loader.cpp src/runtime/assist_worker.cpp src/navigation/pipeline.cpp src/navigation/holdout.cpp src/navigation/channel.cpp src/runtime/core_bridge.cpp "$build/core.o" -ldl -pthread -lrt -lm $lds_fixture -o "$build/worker-lds-source-test"
    for scenario in position_first sideband_first mismatch late_conflict pre_stopped malformed_recovery first_bus startup_bus bus_reconnect; do
        $timing "worker-lds-source-test $scenario" qemu-arm -L "$QEMU_SYSROOT" "$build/worker-lds-source-test" "$scenario"
    done
fi
if arm_case pipeline-test; then
    "${CROSS_COMPILE}g++" -std=c++11 $warn $arch -Isrc src/runtime/core_bridge.cpp tests/integration/test_pipeline.cpp src/adapter/adapter.cpp src/adapter/arm_entry.cpp src/adapter/v74_install.cpp src/adapter/arm_veneer.S src/adapter/bus_hooks.cpp src/adapter/session_hooks.cpp src/adapter/request_hooks.cpp src/adapter/request_veneer.S src/runtime/request_observer.cpp src/runtime/request_trace.cpp "$build/core.o" -lm -ldl -pthread -o "$build/pipeline-test"
    qemu-arm -L "$QEMU_SYSROOT" "$build/pipeline-test"
fi
if arm_case runtime-test; then
    "${CROSS_COMPILE}g++" -std=c++11 $warn $arch src/runtime/config.cpp src/runtime/sha256.cpp tests/runtime/test_runtime.cpp -o "$build/runtime-test"
    qemu-arm -L "$QEMU_SYSROOT" "$build/runtime-test"
fi
if arm_case request-trace-test; then
    "${CROSS_COMPILE}g++" -std=c++11 $warn $arch -Isrc src/runtime/request_trace.cpp tests/runtime/test_request_trace.cpp -pthread -o "$build/request-trace-test"
    qemu-arm -L "$QEMU_SYSROOT" "$build/request-trace-test"
fi
if arm_case request-observer-test; then
    "${CROSS_COMPILE}g++" -std=c++11 $warn $arch -Isrc src/runtime/request_trace.cpp src/runtime/request_observer.cpp tests/runtime/test_request_observer.cpp -pthread -o "$build/request-observer-test"
    qemu-arm -L "$QEMU_SYSROOT" "$build/request-observer-test"
fi
if arm_case bus-endpoint-test; then
    "${CROSS_COMPILE}g++" -std=c++11 $warn $arch -Isrc tests/adapter/bus_endpoint_test.cpp tests/adapter/bus_endpoint_relay.S src/adapter/bus_hooks.cpp src/adapter/adapter.cpp src/runtime/request_observer.cpp src/runtime/request_trace.cpp -pthread -o "$build/bus-endpoint-test"
    for scenario in normal missing_guid missing_unique empty long failed_register failed_connect early_close wrong_raw wrong_caller duplicate nested getter_nested register_throw getter_throw getter_cancel connect_throw raw_mismatch reconnect_before_send reconnect_in_send transition_send reconnect address_reuse readers no_api; do
        qemu-arm -L "$QEMU_SYSROOT" "$build/bus-endpoint-test" "$scenario"
    done
fi
if arm_case endpoint-dso; then
    python3 tests/adapter/run_unwind_dso.py --library "$preload" \
        --cross-prefix "$CROSS_COMPILE" --sysroot "$QEMU_SYSROOT" \
        --suite endpoint --output-dir "$build/endpoint-dso"
fi
if arm_case model-session-test; then
    "${CROSS_COMPILE}g++" -std=c++11 $warn $arch -Isrc tests/runtime/test_model_session.cpp -o "$build/model-session-test"
    qemu-arm -L "$QEMU_SYSROOT" "$build/model-session-test"
fi
if arm_case request-handoff-test; then
    "${CROSS_COMPILE}g++" -std=c++11 $warn $arch -Isrc tests/runtime/test_request_handoff.cpp -pthread -o "$build/request-handoff-test"
    qemu-arm -L "$QEMU_SYSROOT" "$build/request-handoff-test"
fi
if arm_case request-status-test; then
    "${CROSS_COMPILE}g++" -std=c++11 $warn $arch -Isrc src/runtime/request_trace.cpp tests/runtime/test_request_status.cpp -pthread -o "$build/request-status-test"
    qemu-arm -L "$QEMU_SYSROOT" "$build/request-status-test"
fi
if arm_case session-callback-test; then
    "${CROSS_COMPILE}g++" -std=c++11 $warn $arch -Isrc tests/packaging/test_oem_session_callbacks.cpp src/runtime/sha256.cpp -ldl -pthread -lrt -o "$build/session-callback-test"
    qemu-arm -L "$QEMU_SYSROOT" "$build/session-callback-test"
fi
if arm_case request-publication; then
    MX5DR_PUBLICATION_BUILD="$build/request-publication" sh tests/runtime/run_request_publication.sh
fi
if arm_case journal-boundaries; then
    MX5DR_JOURNAL_BOUNDARY_BUILD="$build/journal-boundaries" sh tests/runtime/run_journal_boundaries.sh
fi
if arm_case journal-queue-test; then
    "${CROSS_COMPILE}g++" -std=c++11 $warn $arch -Isrc tests/runtime/test_journal_queue.cpp -pthread -o "$build/journal-queue-test"
    qemu-arm -L "$QEMU_SYSROOT" "$build/journal-queue-test"
fi
# Journal writer ring and the persistent log profile (2026-10-06).
if arm_case journal-ring-test; then
    "${CROSS_COMPILE}g++" -std=c++11 $warn $arch -Isrc tests/runtime/test_journal_ring.cpp -Wl,--wrap=pthread_cond_timedwait -pthread -lrt -o "$build/journal-ring-test"
    qemu-arm -L "$QEMU_SYSROOT" "$build/journal-ring-test"
fi
if arm_case log-profile-test; then
    "${CROSS_COMPILE}g++" -std=c++11 $warn $arch -Isrc tests/runtime/test_log_profile.cpp -o "$build/log-profile-test"
    qemu-arm -L "$QEMU_SYSROOT" "$build/log-profile-test"
fi
# RAW stream hold and gzip members (2026-11-15); its readers need the guest's libz.so.1.
if arm_case raw-hold-test; then
    "${CROSS_COMPILE}g++" -std=c++11 $warn $arch -Isrc tests/runtime/test_raw_hold.cpp -ldl -pthread -o "$build/raw-hold-test"
    qemu-arm -L "$QEMU_SYSROOT" "$build/raw-hold-test"
fi
if arm_case yaw-rows-test; then
    "${CROSS_COMPILE}g++" -std=c++11 $warn $arch -Isrc tests/runtime/test_yaw_rows.cpp -o "$build/yaw-rows-test"
    qemu-arm -L "$QEMU_SYSROOT" "$build/yaw-rows-test"
fi
if arm_case chan-rows-test; then
    "${CROSS_COMPILE}g++" -std=c++11 $warn $arch -Isrc tests/runtime/test_chan_rows.cpp -o "$build/chan-rows-test"
    qemu-arm -L "$QEMU_SYSROOT" "$build/chan-rows-test"
fi
if arm_case journal-test; then
    "${CROSS_COMPILE}g++" -std=c++11 $warn $arch -Isrc -DMX5DR_TEST_JOURNAL_TURN src/adapter/adapter.cpp src/adapter/arm_entry.cpp src/adapter/v74_install.cpp src/adapter/arm_veneer.S src/adapter/bus_hooks.cpp src/adapter/session_hooks.cpp src/adapter/request_hooks.cpp src/adapter/request_veneer.S src/runtime/request_observer.cpp src/runtime/request_trace.cpp src/runtime/config.cpp src/runtime/sha256.cpp src/runtime/loader.cpp src/runtime/assist_worker.cpp src/runtime/lds_sideband.cpp src/runtime/lds_request_source.cpp src/runtime/lds_association_channel.cpp src/navigation/pipeline.cpp src/navigation/holdout.cpp src/navigation/channel.cpp src/runtime/core_bridge.cpp "$build/core.o" tests/runtime/test_journal.cpp -ldl -pthread -lrt -lm -o "$build/journal-test"
    qemu-arm -L "$QEMU_SYSROOT" "$build/journal-test"
    MX5_PHYSICAL_LANE=0 sh tests/runtime/run_fixture_case.sh qemu-arm -L "$QEMU_SYSROOT" "$build/journal-test" --writer-isolation
    $timing "journal-test --writer-other" qemu-arm -L "$QEMU_SYSROOT" "$build/journal-test" --writer-other
    for scenario in startup during query invalid healthy; do
        qemu-arm -L "$QEMU_SYSROOT" "$build/journal-test" --storage "$scenario"
    done
    for journal_suite in test_shadow_results.py test_request_log.py; do
        MX5DR_JOURNAL_FIXTURE="qemu-arm -L $QEMU_SYSROOT $build/journal-test" \
            python3 -m unittest discover -s tests/journal -p "$journal_suite" -v
    done
fi

# These two binaries run many real-time scenarios. Build each once per
# participating shard and distribute the scenarios themselves.
run_worker_case() {
    label=$1
    builder=$2
    shift 2
    if arm_case "$label"; then
        "$builder"
        case $label in
            "worker-beta-test g3_send"* | "worker-beta-test g3_stop" | "worker-beta-test g3_fault") "$@" ;;
            "worker-beta-test g3_"*) $timing "$label" "$@" ;;
            *) "$@" ;;
        esac
    fi
}
worker_session_built=0
build_worker_session() {
    [ "$worker_session_built" = 0 ] || return 0
    "${CROSS_COMPILE}g++" -std=c++11 $warn $arch -Isrc -DMX5DR_TEST_STEP_CLOCK src/adapter/adapter.cpp src/adapter/arm_entry.cpp src/adapter/v74_install.cpp src/adapter/arm_veneer.S src/adapter/bus_hooks.cpp src/adapter/session_hooks.cpp src/adapter/request_hooks.cpp src/adapter/request_veneer.S src/runtime/request_observer.cpp src/runtime/request_trace.cpp src/runtime/config.cpp src/runtime/sha256.cpp src/runtime/loader.cpp src/runtime/assist_worker.cpp src/runtime/lds_sideband.cpp src/runtime/lds_request_source.cpp src/runtime/lds_association_channel.cpp src/navigation/pipeline.cpp src/navigation/holdout.cpp src/navigation/channel.cpp src/runtime/core_bridge.cpp "$build/core.o" tests/runtime/test_worker_session.cpp tests/runtime/stepped_clock_fixture.cpp -ldl -pthread -lrt -lm -o "$build/worker-session-test"
    worker_session_built=1
}
for scenario in destroy recreate status failed_create ambiguous inflight bus_disconnect bus_reconnect bus_reuse bus_closed bus_signal bus_ambiguous bus_inflight bus_free_inflight bus_late_same; do
    run_worker_case "worker-session-test $scenario" build_worker_session qemu-arm -L "$QEMU_SYSROOT" "$build/worker-session-test" "$scenario"
done
run_worker_case "worker-session-test STALE_RAW bus_reuse" build_worker_session env MX5DR_TEST_STALE_RAW=1 qemu-arm -L "$QEMU_SYSROOT" "$build/worker-session-test" bus_reuse
run_worker_case "worker-session-test SLOW_YAW bus_reuse" build_worker_session env MX5DR_TEST_SLOW_YAW=1 qemu-arm -L "$QEMU_SYSROOT" "$build/worker-session-test" bus_reuse
for scenario in bus_disconnect bus_reconnect bus_reuse bus_closed bus_signal bus_ambiguous bus_inflight; do
    run_worker_case "worker-session-test PREGAP $scenario" build_worker_session env MX5DR_TEST_PREGAP=1 qemu-arm -L "$QEMU_SYSROOT" "$build/worker-session-test" "$scenario"
done
if arm_case model-session-reset-and-input; then
    for fixture in reset input; do
        "${CROSS_COMPILE}g++" -std=c++11 $warn $arch -Isrc src/adapter/adapter.cpp src/adapter/arm_entry.cpp src/adapter/v74_install.cpp src/adapter/arm_veneer.S src/adapter/bus_hooks.cpp src/adapter/session_hooks.cpp src/adapter/request_hooks.cpp src/adapter/request_veneer.S src/runtime/request_observer.cpp src/runtime/request_trace.cpp src/runtime/config.cpp src/runtime/sha256.cpp src/runtime/loader.cpp src/runtime/assist_worker.cpp src/runtime/lds_sideband.cpp src/runtime/lds_request_source.cpp src/runtime/lds_association_channel.cpp src/navigation/pipeline.cpp src/navigation/holdout.cpp src/navigation/channel.cpp src/runtime/core_bridge.cpp "$build/core.o" "tests/runtime/test_model_session_$fixture.cpp" -ldl -pthread -lrt -lm -o "$build/model-session-$fixture-test"
        qemu-arm -L "$QEMU_SYSROOT" "$build/model-session-$fixture-test"
        if [ "$fixture" = reset ]; then qemu-arm -L "$QEMU_SYSROOT" "$build/model-session-$fixture-test" bus; fi
    done
fi
if arm_case collector-journal-test; then
    "${CROSS_COMPILE}g++" -std=c++11 $warn $arch $dbus tests/collector/test_journal.cpp src/runtime/config.cpp -ldbus-1 -ldl -pthread -lrt -o "$build/collector-journal-test"
    qemu-arm -L "$QEMU_SYSROOT" "$build/collector-journal-test"
    for scenario in startup during query invalid healthy; do
        qemu-arm -L "$QEMU_SYSROOT" "$build/collector-journal-test" --storage "$scenario"
    done
fi
if arm_case loader-test; then
    "${CROSS_COMPILE}g++" -std=c++11 $warn $arch tests/runtime/test_loader.cpp -ldl -pthread -o "$build/loader-test"
    qemu-arm -L "$QEMU_SYSROOT" -E "LD_PRELOAD=$preload" "$build/loader-test" "$preload"
fi
if arm_case assist-worker-test; then
    "${CROSS_COMPILE}g++" -std=c++11 $warn $arch -Isrc tests/runtime/test_assist_worker.cpp src/runtime/assist_worker.cpp src/runtime/core_bridge.cpp src/navigation/pipeline.cpp src/navigation/channel.cpp src/navigation/holdout.cpp src/adapter/adapter.cpp src/adapter/arm_entry.cpp src/adapter/v74_install.cpp src/adapter/arm_veneer.S src/adapter/bus_hooks.cpp src/adapter/session_hooks.cpp src/adapter/request_hooks.cpp src/adapter/request_veneer.S src/runtime/request_observer.cpp src/runtime/request_trace.cpp "$build/core.o" -pthread -ldl -lrt -lm -o "$build/assist-worker-test"
    qemu-arm -L "$QEMU_SYSROOT" "$build/assist-worker-test"
fi
if arm_case adapter-arm; then
    sh tests/adapter/run_arm.sh
fi
if arm_case unwind-dso; then
    python3 tests/adapter/run_unwind_dso.py --library "$preload" \
        --cross-prefix "$CROSS_COMPILE" --sysroot "$QEMU_SYSROOT" \
        --output-dir "$build/unwind-dso"
fi
if arm_case request-dso; then
    python3 tests/adapter/run_unwind_dso.py --library "$preload" \
        --cross-prefix "$CROSS_COMPILE" --sysroot "$QEMU_SYSROOT" \
        --suite request --output-dir "$build/request-dso"
fi
if arm_case request-wire-dso; then
    python3 tests/adapter/run_unwind_dso.py --library "$preload" \
        --cross-prefix "$CROSS_COMPILE" --sysroot "$QEMU_SYSROOT" \
        --suite request-wire --output-dir "$build/request-wire-dso"
fi
if arm_case provenance-context-dso; then
    python3 tests/adapter/run_unwind_dso.py --library "$preload" \
        --cross-prefix "$CROSS_COMPILE" --sysroot "$QEMU_SYSROOT" \
        --suite provenance-context --output-dir "$build/provenance-context-dso"
fi
if arm_case association-context-dso; then
    python3 tests/adapter/run_unwind_dso.py --library "$preload" \
        --cross-prefix "$CROSS_COMPILE" --sysroot "$QEMU_SYSROOT" \
        --suite association-context --output-dir "$build/association-context-dso"
fi
if arm_case context-pool-dso; then
    python3 tests/adapter/run_unwind_dso.py --library "$preload" \
        --cross-prefix "$CROSS_COMPILE" --sysroot "$QEMU_SYSROOT" \
        --suite context-pool --output-dir "$build/context-pool-dso"
fi
if arm_case context-pool-association-dso; then
    python3 tests/adapter/run_unwind_dso.py --library "$preload" \
        --cross-prefix "$CROSS_COMPILE" --sysroot "$QEMU_SYSROOT" \
        --suite context-pool-association --output-dir "$build/context-pool-association-dso"
fi
if arm_case small-stack-dso; then
    python3 tests/adapter/run_unwind_dso.py --library "$preload" \
        --cross-prefix "$CROSS_COMPILE" --sysroot "$QEMU_SYSROOT" \
        --suite small-stack --output-dir "$build/small-stack-dso"
fi
if arm_case session-dso; then
    python3 tests/adapter/run_unwind_dso.py --library "$preload" \
        --cross-prefix "$CROSS_COMPILE" --sysroot "$QEMU_SYSROOT" \
        --suite session --output-dir "$build/session-dso"
fi
if arm_case bus-dso; then
    python3 tests/adapter/run_unwind_dso.py --library "$preload" \
        --cross-prefix "$CROSS_COMPILE" --sysroot "$QEMU_SYSROOT" \
        --suite bus --output-dir "$build/bus-dso"
fi
if arm_case assist-dso; then
    python3 tests/adapter/run_unwind_dso.py --library "$preload" \
        --cross-prefix "$CROSS_COMPILE" --sysroot "$QEMU_SYSROOT" \
        --suite assist --output-dir "$build/assist-dso"
fi

if arm_case navigation-test; then
    "${CROSS_COMPILE}g++" -std=c++11 $warn $arch -Isrc src/navigation/pipeline.cpp src/navigation/holdout.cpp src/navigation/channel.cpp src/runtime/core_bridge.cpp tests/navigation/test_navigation.cpp src/adapter/adapter.cpp src/adapter/arm_entry.cpp src/adapter/v74_install.cpp src/adapter/arm_veneer.S src/adapter/bus_hooks.cpp src/adapter/session_hooks.cpp src/adapter/request_hooks.cpp src/adapter/request_veneer.S src/runtime/request_observer.cpp src/runtime/request_trace.cpp "$build/core.o" -lm -ldl -pthread -lrt -o "$build/navigation-test"
    qemu-arm -L "$QEMU_SYSROOT" "$build/navigation-test"
fi
if arm_case vim-parser-test; then
    "${CROSS_COMPILE}g++" -std=c++11 $warn $arch -Isrc tests/sensors/test_vim_source.cpp src/sensors/vim_source.cpp -o "$build/vim-parser-test"
    qemu-arm -L "$QEMU_SYSROOT" "$build/vim-parser-test"
fi
if arm_case lds-lineage-test; then
    "${CROSS_COMPILE}g++" -std=c++11 $warn $arch -Isrc tests/sensors/test_lds_lineage.cpp src/sensors/lds_lineage.cpp -o "$build/lds-lineage-test"
    qemu-arm -L "$QEMU_SYSROOT" "$build/lds-lineage-test"
fi
if arm_case nmea-course-token-test; then
    "${CROSS_COMPILE}g++" -std=c++11 $warn $arch -Isrc tests/sensors/test_nmea_course_token.cpp src/sensors/nmea_course_token.cpp -o "$build/nmea-course-token-test"
    for scenario in presence not_validity fields frames capacity limit immutable guard_page status status_bounds; do
        qemu-arm -L "$QEMU_SYSROOT" "$build/nmea-course-token-test" "$scenario"
    done
fi
if arm_case lds-course-lineage-test; then
    "${CROSS_COMPILE}g++" -std=c++11 $warn $arch -Isrc tests/sensors/test_lds_course_lineage.cpp src/sensors/lds_lineage.cpp -o "$build/lds-course-lineage-test"
    for scenario in assignment exact_read unknown_reset invalid status_inheritance status_invalid; do
        qemu-arm -L "$QEMU_SYSROOT" "$build/lds-course-lineage-test" "$scenario"
    done
fi
if arm_case vim-tap-test; then
    "${CROSS_COMPILE}g++" -std=c++11 $warn $arch -Isrc tests/sensors/test_vim_tap.cpp src/sensors/vim_source.cpp src/navigation/channel.cpp src/runtime/sha256.cpp src/runtime/config.cpp -ldl -pthread -lrt -o "$build/vim-tap-test"
    qemu-arm -L "$QEMU_SYSROOT" "$build/vim-tap-test"
fi
if arm_case motion-channel-test; then
    "${CROSS_COMPILE}g++" -std=c++11 $warn $arch -DMX5DR_CHANNEL_RECVMSG_WRAP -Wl,--wrap=recvmsg -Isrc tests/navigation/test_channel.cpp src/navigation/channel.cpp -pthread -lrt -o "$build/motion-channel-test"
    result=0
    qemu-arm -L "$QEMU_SYSROOT" "$build/motion-channel-test" || result=$?
    [ "$result" -eq 0 ] || [ "$result" -eq 77 ]
fi
if arm_case chan-channel-test; then
    "${CROSS_COMPILE}g++" -std=c++11 $warn $arch -Isrc tests/navigation/test_chan_channel.cpp src/navigation/channel.cpp -pthread -lrt -o "$build/chan-channel-test"
    qemu-arm -L "$QEMU_SYSROOT" "$build/chan-channel-test"
fi
if arm_case live-pipeline-test; then
    "${CROSS_COMPILE}g++" -std=c++11 $warn $arch -Isrc tests/navigation/test_live_pipeline.cpp src/sensors/vim_source.cpp src/navigation/channel.cpp src/navigation/pipeline.cpp src/runtime/core_bridge.cpp src/adapter/adapter.cpp src/adapter/arm_entry.cpp src/adapter/v74_install.cpp src/adapter/arm_veneer.S src/adapter/bus_hooks.cpp src/adapter/session_hooks.cpp src/adapter/request_hooks.cpp src/adapter/request_veneer.S src/runtime/request_observer.cpp src/runtime/request_trace.cpp "$build/core.o" -lm -ldl -pthread -lrt -o "$build/live-pipeline-test"
    qemu-arm -L "$QEMU_SYSROOT" "$build/live-pipeline-test"
fi

# The same worker algorithms and test fixtures on the release ARM32 ABI.
if arm_case gyro-bias-gps-wheel-and-holdout; then
    for fixture in gyro_bias gps_wheel holdout; do
      "${CROSS_COMPILE}g++" -std=c++11 $warn $arch -Isrc "tests/navigation/test_${fixture}.cpp" src/navigation/pipeline.cpp src/navigation/holdout.cpp src/runtime/core_bridge.cpp src/adapter/adapter.cpp src/adapter/arm_entry.cpp src/adapter/v74_install.cpp src/adapter/arm_veneer.S src/adapter/bus_hooks.cpp src/adapter/session_hooks.cpp src/adapter/request_hooks.cpp src/adapter/request_veneer.S src/runtime/request_observer.cpp src/runtime/request_trace.cpp "$build/core.o" -lm -ldl -pthread -o "$build/${fixture}-test"
      qemu-arm -L "$QEMU_SYSROOT" "$build/${fixture}-test"
    done
fi
if arm_case wheel-scale-test; then
    "${CROSS_COMPILE}g++" -std=c++11 $warn $arch -Isrc tests/navigation/test_wheel_scale.cpp -lm -o "$build/wheel-scale-test"
    env TMPDIR="$build" qemu-arm -L "$QEMU_SYSROOT" "$build/wheel-scale-test"
fi
if arm_case shadow-log-and-calibration-logs; then
    "${CROSS_COMPILE}g++" -std=c++11 $warn $arch -Isrc tests/runtime/test_shadow_log.cpp src/navigation/pipeline.cpp src/navigation/holdout.cpp src/runtime/core_bridge.cpp src/adapter/adapter.cpp src/adapter/arm_entry.cpp src/adapter/v74_install.cpp src/adapter/arm_veneer.S src/adapter/bus_hooks.cpp src/adapter/session_hooks.cpp src/adapter/request_hooks.cpp src/adapter/request_veneer.S src/runtime/request_observer.cpp src/runtime/request_trace.cpp "$build/core.o" -lm -ldl -pthread -o "$build/shadow-log-test"
    qemu-arm -L "$QEMU_SYSROOT" "$build/shadow-log-test"
    MX5DR_SHADOW_FIXTURE="qemu-arm -L $QEMU_SYSROOT $build/shadow-log-test" \
        python3 -m unittest discover -s tests/journal -p test_calibration_logs.py -v
fi

# G3 store functional and product read measurements. The mailbox physical
# lane is a separate native-host job.
if arm_case g3-test; then
    "${CROSS_COMPILE}g++" -std=c++11 $warn $arch -Isrc -DMX5DR_TEST_STORE_POLL tests/runtime/test_g3.cpp src/navigation/pipeline.cpp src/navigation/holdout.cpp src/navigation/channel.cpp src/runtime/core_bridge.cpp src/adapter/adapter.cpp src/adapter/arm_entry.cpp src/adapter/v74_install.cpp src/adapter/arm_veneer.S src/adapter/bus_hooks.cpp src/adapter/session_hooks.cpp src/adapter/request_hooks.cpp src/adapter/request_veneer.S src/runtime/request_observer.cpp src/runtime/request_trace.cpp "$build/core.o" -lm -ldl -pthread -lrt -o "$build/g3-test"
    env TMPDIR="$build" qemu-arm -L "$QEMU_SYSROOT" "$build/g3-test"
fi
# Map-steered tunnel heading and the cadence resume (validation/TUNNEL_MAP_STEER_2026-11-14.md):
# the loader and matcher, the BETA pipeline cases (steering, release, chain end) and the controller's
# hold/resume decisions with the vehicle's floating-point ABI. No wall-clock assertions.
if arm_case tunnel-map-test; then
    "${CROSS_COMPILE}g++" -std=c++11 $warn $arch -Isrc tests/runtime/test_tunnel_map.cpp -lm -o "$build/tunnel-map-test"
    env TMPDIR="$build" qemu-arm -L "$QEMU_SYSROOT" "$build/tunnel-map-test"
fi
# The health row's process memory (src/runtime/proc_mem.h): statm parse with the vehicle's ABI.
if arm_case proc-mem-test; then
    "${CROSS_COMPILE}g++" -std=c++11 $warn $arch -Isrc tests/runtime/test_proc_mem.cpp -o "$build/proc-mem-test"
    env TMPDIR="$build" qemu-arm -L "$QEMU_SYSROOT" "$build/proc-mem-test"
fi
if arm_case beta-and-beta-cadence; then
    for name in navigation/test_beta runtime/test_beta_cadence runtime/test_position_shift runtime/test_wheel_scale_store runtime/test_wheel_scale_pipeline; do
        out=$build/$(basename "$name" | tr _ -)
        "${CROSS_COMPILE}g++" -std=c++11 $warn $arch -Isrc "tests/$name.cpp" src/navigation/pipeline.cpp src/navigation/holdout.cpp src/navigation/channel.cpp src/runtime/core_bridge.cpp src/adapter/adapter.cpp src/adapter/arm_entry.cpp src/adapter/v74_install.cpp src/adapter/arm_veneer.S src/adapter/bus_hooks.cpp src/adapter/session_hooks.cpp src/adapter/request_hooks.cpp src/adapter/request_veneer.S src/runtime/request_observer.cpp src/runtime/request_trace.cpp "$build/core.o" -lm -ldl -pthread -lrt -o "$out"
        env TMPDIR="$build" qemu-arm -L "$QEMU_SYSROOT" "$out"
    done
fi
worker_beta_built=0
build_worker_beta() {
    [ "$worker_beta_built" = 0 ] || return 0
    "${CROSS_COMPILE}g++" -std=c++11 $warn $arch -Isrc -DMX5DR_TEST_STEP_CLOCK src/runtime/assist_worker.cpp src/runtime/config.cpp src/runtime/sha256.cpp src/runtime/lds_sideband.cpp src/runtime/lds_request_source.cpp src/runtime/lds_association_channel.cpp src/adapter/adapter.cpp src/adapter/arm_entry.cpp src/adapter/v74_install.cpp src/adapter/arm_veneer.S src/adapter/bus_hooks.cpp src/adapter/session_hooks.cpp src/adapter/request_hooks.cpp src/adapter/request_veneer.S src/runtime/request_observer.cpp src/runtime/request_trace.cpp src/navigation/pipeline.cpp src/navigation/channel.cpp src/navigation/holdout.cpp src/runtime/core_bridge.cpp "$build/core.o" src/runtime/loader.cpp tests/runtime/test_worker_beta.cpp tests/runtime/stepped_clock_fixture.cpp -Wl,--wrap=fsync -ldl -pthread -lrt -lm -o "$build/worker-beta-test"
    worker_beta_built=1
}
for scenario in motion_backpressure g3_park ws_park g3_garage g3_after_save g3_after_save_fault g3_cancel g3_move g3_stop g3_fault g3_send g3_send_conflict g3_send_off g3_send_abort g3_send_nofix g3_send_nofix_abort g3_send_nofix_late g3_send_nofix_stale g3_send_fence g3_send_premove g3_send_prestill g3_idle g3_restart g3_blind g3_unadmitted g3_token_dir; do
    run_worker_case "worker-beta-test $scenario" build_worker_beta qemu-arm -L "$QEMU_SYSROOT" "$build/worker-beta-test" "$scenario"
done
# The runtime-assist cases drive the real worker thread and poll its output
# against the wall clock (80 ms per window): timing class.
if arm_case runtime-assist-dso; then
    $timing "run_unwind_dso runtime-assist" python3 tests/adapter/run_unwind_dso.py --library "$preload" \
        --cross-prefix "$CROSS_COMPILE" --sysroot "$QEMU_SYSROOT" \
        --suite runtime-assist --output-dir "$build/runtime-assist-dso"
fi

if [ "$case_number" -lt "$shard_count" ]; then
    echo "MX5DR_ARM_SHARD requests $shard_count shards for $case_number cases" >&2
    exit 2
fi
if [ "$list_cases" -eq 0 ]; then verify_inputs; fi
