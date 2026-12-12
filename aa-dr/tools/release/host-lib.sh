# shellcheck shell=sh
# Sourced by host.sh (and the MacBook mirror of the release host stage) for the private inputs that let
# the AA DR `make test` run without a skip, and by host.sh, arm.sh and stock.sh for the one skip count
# that fails each stage (AGENTS.md "Tests come first", rule 5: a skipped test is a failed test).

# aadr_test_inputs DIR: export the inputs the merge gate gives the AA DR suites, unpacked under DIR:
# pyosmium from the MX5DR_PYOSMIUM wheel; trips 2, 3, 4 and 6 from the car uploads beside
# MX5DR_VEHICLE_EXPORT (trips.py); the pinned map-aid uploads (MX5DR_MAP_AID_UPLOADS, one upload
# folder per line, read in the merge gate's order). MX5DR_MAP_AID_DB, MX5DR_ND_CAN_CSV and
# LIVI_RIG_DRIVER come exported as set.
# A missing input is left out: its tests skip and the skip fails the stage, by name.
aadr_test_inputs() {
    rm -rf "$1" && mkdir -p "$1" || return 1
    logs=$(dirname "$(dirname "${MX5DR_VEHICLE_EXPORT:-/missing/logs}")")
    # a wheel this python3 cannot load is left out (the host's own pyosmium, if any, is used)
    if [ -f "${MX5DR_PYOSMIUM:-}" ] && python3 -I -m zipfile -e "$MX5DR_PYOSMIUM" "$1/pyosmium" &&
        PYTHONPATH=$1/pyosmium python3 -c 'import osmium' 2>/dev/null; then
        PYTHONPATH=$1/pyosmium${PYTHONPATH:+:$PYTHONPATH}; export PYTHONPATH
    fi
    if python3 -I "$REL_TOOLS/trips.py" "$logs" "$1/trips"; then
        t=$1/trips
        MX5DR_TRIP_DIR=$t/trip2 MX5DR_YAW_TRIP_DIR=$t/trip2 MX5DR_TRIP6_TRACE=$t/trip6/trace.0.jsonl
        MX5DR_G3_TRIPS=$t/trip2:$t/trip3:$t/trip4
        export MX5DR_TRIP_DIR MX5DR_YAW_TRIP_DIR MX5DR_TRIP6_TRACE MX5DR_G3_TRIPS
    fi
    if [ -f "${MX5DR_MAP_AID_UPLOADS:-}" ]; then
        MX5DR_MAP_AID_LOGS=$(sed -e '/^#/d' -e '/^$/d' -e "s|^|$logs/|" "$MX5DR_MAP_AID_UPLOADS" | LC_ALL=C sort | paste -sd: -)
        export MX5DR_MAP_AID_LOGS
    fi
}

# aadr_skips FILE [NAME]: the skips in a test log, in the shapes the merge gate counts (k3s-job.sh
# skip_summary: unittest "OK (skipped=N)" / "FAILED (..., skipped=N)", lines starting "skip ", "skip:",
# "SKIP", "CHECK SKIP:"), the Makefile's "...: ... skipped" notes, the "; SKIP ..." of a test that
# passed its other parts and exits 77 (tests/navigation/test_channel.cpp, which the Makefile and the
# ARM suite accept) and G7's "SKIP-CHECK". Prints "NAME skips: N" (NAME defaults to AA DR), then each
# skip as a "FAIL skip: " line (the release summary collects those).
aadr_skips() {
    skip_re='^(skip[ :]|SKIP[ :]|CHECK SKIP:|SKIP-CHECK)|; SKIP[ :]|^[A-Za-z0-9_.-]+: .* skipped$'
    n=$(grep -aE '^(OK|FAILED) \([^)]*skipped=[0-9]+[^)]*\)$' "$1" | grep -oE 'skipped=[0-9]+' |
        awk -F= '{s+=$2} END {print s+0}')
    m=$(grep -aE "$skip_re" "$1" | grep -vc ' \.\.\. ok$')
    echo "${2:-AA DR} skips: $((n + m))"
    grep -aE " \.\.\. skipped '|$skip_re" "$1" | grep -v ' \.\.\. ok$' | sed 's/^/FAIL skip: /'
}
