#!/bin/sh
# release.sh: the release procedure as one script (README.md "릴리즈 절차", aa-dr/tests/gates/README_KO.md).
#
#   ./release.sh check [X.Y.Z | X.Y.Z.N]
#                                cheap preflight: inputs, tools, versions, pins; runs nothing heavy
#   ./release.sh aadr [--stages "STAGE..."] [--g9-stride N]
#                                AA DR gates on HEAD in a fresh clone under out/aadr-gates/
#   ./release.sh pin             put the gated AA DR ZIP into out/ and AA_DR_PUBLISHED, commit that
#   ./release.sh unified X.Y.Z   package, release ZIP, ZIP checks and every release test
#   ./release.sh test X.Y.Z.N    the same for a test build (README.md "시험판"): its ZIP only, never a tag or release
#   ./release.sh draft X.Y.Z --notes FILE [--accept-summary]
#                                push master, GitHub DRAFT release, ntfy. Never publishes.
#
# Settings: release.conf, then release.local.conf (git-ignored). RELEASE_DRY_RUN=1 prints the heavy
# commands (and what pin/draft would change) instead of running them. RELEASE_WAIT=1 waits for the
# heavy-job lock instead of failing. Exit: 0 passed, 1 failed, 2 usage, 3 passed but shortened.
# SC1091: the config files are sourced at run time. SC2015: every `A && B || die` is meant (die exits).
# shellcheck disable=SC1091,SC2015
set -u
# The caller's environment must not weaken or parallelise a run, nor replace the configured D-Bus flags.
unset SOAK_HOST SOAK_SECONDS SOAK_BOOTS MAKEFLAGS MFLAGS HOST_DBUS_FLAGS HOST_DBUS_LIBS G11_BASE_ARGS G11_CAND_ARGS MX5DR_ARM_SHARD
ROOT=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd) || exit 1
cd "$ROOT" || exit 1
OUT=$ROOT/out
DRY=${RELEASE_DRY_RUN:-0}
AADR_STAGES='build zip host pack arm stock soak replay'   # dependency order; build and zip always run
TC_PREFIX=bin/arm-cortexa9_neon-linux-gnueabi-

usage() { sed -n '2,16p' "$0" | sed 's/^# \{0,1\}//'; exit "${1:-2}"; }
die() { echo "release.sh: $*" >&2; exit 1; }

# q ARG...: the arguments as one shell-quoted line (for printing commands)
q() {
    line=
    for a in "$@"; do
        case $a in
            '' | *[!A-Za-z0-9_./:=,+@%-]*) a="'$(printf '%s' "$a" | sed "s/'/'\\\\''/g")'" ;;
        esac
        line="$line${line:+ }$a"
    done
    printf '%s\n' "$line"
}

# x CMD...: a setup or publishing command; printed instead of run in a dry run
x() {
    if [ "$DRY" = 1 ]; then echo "would run: [$PWD] $(q "$@")"; return 0; fi
    "$@" || die "failed: $(q "$@")"
}

xyz() {  # xyz V: V must be a release version X.Y.Z
    case $1 in *[!0-9.]* | *..* | .* | *.) usage ;; esac
    case $1 in *.*.*.*) usage ;; *.*.*) ;; *) usage ;; esac
}
xyzn() {  # xyzn V: V must be a test build X.Y.Z.N (README.md "시험판")
    case $1 in *[!0-9.]* | *..* | .* | *.) usage ;; esac
    case $1 in *.*.*.*.*) usage ;; *.*.*.*) ;; *) usage ;; esac
}

dur() { printf '%dm%02ds' $(($1 / 60)) $(($1 % 60)); }
abs() { case $1 in /*) printf '%s\n' "$1" ;; *) printf '%s\n' "$ROOT/$1" ;; esac; }
sha() { sha256sum "$1" | cut -c1-64; }

load_conf() {
    [ -f "$ROOT/release.conf" ] || die "release.conf missing"
    . "$ROOT/release.conf"
    if [ -f "$ROOT/release.local.conf" ]; then . "$ROOT/release.local.conf"; fi
    for n in MX5DR_STOCK_ROOT MX5_TOOLCHAIN QEMU_ARM MX5DR_PROOT MX5DR_LIBPATCH MX5DR_LIBPATCH_091 \
             MX5DR_LIBPATCH_DIR MX5DR_VEHICLE_EXPORT MX5DR_REPLAY_CHAIN TUNNEL_DB_DIR DBUS_DEV_ROOT \
             DBUS_LIB_DIR HEAVY_LOCK WAA_CAR_PROFILE WAA_LIBPATCH_CONF MX5DR_PYOSMIUM MX5DR_MAP_AID_UPLOADS \
             MX5DR_MAP_AID_DB MX5DR_ND_CAN_CSV LIVI_RIG_DRIVER; do
        eval "$n=\$(abs \"\$$n\")"
        eval "case \$$n in *[[:space:]]*) ws=\"\${ws:-} $n\" ;; esac"
    done
    case $ROOT in *[[:space:]]*) ws="${ws:-} (repository root)" ;; esac
    [ -z "${ws:-}" ] || die "paths with spaces or tabs are not supported:$ws"
    CAR_SM=$MX5DR_VEHICLE_EXPORT/jci/sm
    ARM_CC=$MX5_TOOLCHAIN/${TC_PREFIX}gcc
    PREVIOUS_ZIP=$OUT/mazda-aa-dr-$REL_PREVIOUS_TAG.zip
    BUNDLE_VERSION=$(cat aa-dr/packaging/bundle-version)
}

dbus_env() {  # HOST_DBUS_FLAGS/LIBS as release.conf sets them, else pkg-config on the unpacked dev package
    DBUS_GIVEN=0
    if [ -n "${HOST_DBUS_FLAGS:-}" ] && [ -n "${HOST_DBUS_LIBS:-}" ]; then DBUS_GIVEN=1; return 0; fi
    PKG_CONFIG_PATH=$DBUS_DEV_ROOT/usr/lib/x86_64-linux-gnu/pkgconfig
    PKG_CONFIG_SYSROOT_DIR=$DBUS_DEV_ROOT
    export PKG_CONFIG_PATH PKG_CONFIG_SYSROOT_DIR
    HOST_DBUS_FLAGS=$(pkg-config --cflags dbus-1 2>/dev/null)
    # shellcheck disable=SC2034 # exported by aadr
    HOST_DBUS_LIBS="-L$DBUS_LIB_DIR -ldbus-1"
}

# facts BUNDLE [X.Y.Z [COMMIT]]: name=value lines computed by the release tools' own code
# (tools/release_build.py and tools/make_release_zip.py), so check applies their rules exactly.
# COMMIT: the CMU TUNE number that pairs with BUNDLE is the one in that commit (aadr: the commit it
# builds; pin: the commit the gates built), not the working file's.
facts() {
    python3 -I -B - "$ROOT" "$OUT" "$1" "${2:-}" "$PREVIOUS_ZIP" "${3:-}" <<'EOF'
import json, os, sys, zipfile
root, out, bundle, version, prev_zip, pair_commit = sys.argv[1:7]
sys.path.insert(0, os.path.join(root, 'tools'))
def say(k, v): print(f'{k}={v}')
try:
    import release_build as rb, make_release_zip as mrz, build_package as bp
    key = mrz.version_key
    def commit_of(z):  # the bundle's source commit as a commit of this repository
        with zipfile.ZipFile(z) as f:
            return mrz.mx5dr_commit_here(json.loads(f.read('build-info.json')).get('source_commit'))
    pins = rb.aadr_pins(bundle)
    lower = [p for p in pins if key(p) < key(bundle)]
    say('newest_pin', pins[-1])
    say('bundle_vs_pin', 'newer' if key(bundle) > key(pins[-1]) else 'same' if bundle == pins[-1] else 'older')
    say('pin_sha', rb.AA_DR_PUBLISHED.get(bundle, ''))
    say('prev_pin', lower[-1] if lower else '')
    say('prev_pin_sha', rb.AA_DR_PUBLISHED[lower[-1]] if lower else '')
    z = os.path.join(out, f'mazda-aa-dr-v{pins[-1]}.zip')
    try:
        say('drift', ' '.join(mrz.mx5dr_drift(commit_of(z))) or 'none')
    except (SystemExit, OSError, KeyError) as e:
        say('drift', f'unknown ({e})')
    if os.path.exists(prev_zip):
        say('prev_commit', commit_of(prev_zip))
    newest = rb.newest_tag() or 'v'
    changed = rb.changed_since(newest) if newest != 'v' else None
    aadr_prev = rb.file_at(newest, 'aa-dr/packaging/bundle-version')
    pair_cmu = rb.cmutune_version_at(pair_commit) if pair_commit else bp.VERSION
    say('aadr_rule', rb.component_rule('AA DR', bundle, aadr_prev, changed and changed['AA DR'])
        or (rb.test_pair_rule(pair_cmu, bundle) if pair_cmu else
            f'cannot read the CMU TUNE VERSION of commit {pair_commit} (tools/build_package.py)') or 'ok')
    if version:
        say('cmutune_version', bp.VERSION)
        say('version_rule', rb.version_rule(version, newest[1:], bp.VERSION, rb.file_at(newest, 'tools/build_package.py')
            and rb.cmutune_version_at(newest), bundle, aadr_prev, changed) or 'ok')
        prev = rb.previous_tag(version)
        say('prev_release', prev or '')
        if prev:
            changed = rb.git('diff', '--name-only', prev, 'HEAD', '--', *rb.CMUTUNE_SHIPPED, *rb.CMUTUNE_NOT_SHIPPED).strip()
            say('version_bump', 'needed' if changed and bp.VERSION == rb.cmutune_version_at(prev) else 'ok')
        say('tree', rb.tree_state().replace('\n', '; '))
except (Exception, SystemExit) as e:
    say('error', str(e).replace('\n', '; '))
EOF
}
fact() { printf '%s\n' "$FACTS" | sed -n "s/^$1=//p"; }

# ---------------------------------------------------------------- check
PROBLEMS=0
bad() { echo "PROBLEM: $*"; PROBLEMS=$((PROBLEMS + 1)); }
ok() { echo "ok: $*"; }
need() {  # need -d|-f|-x NAME PATH
    if test "$1" "$3"; then ok "$2 $3"; else bad "$2 missing: $3"; fi
}

cmd_check() {
    v=${1:-}
    PROBLEMS=0
    echo "== inputs (release.conf, release.local.conf)"
    need -d MX5DR_STOCK_ROOT "$MX5DR_STOCK_ROOT"
    need -f 'stock libz (ARM guest library)' "$MX5DR_STOCK_ROOT/usr/lib/libz.so.1.2.5"
    need -d MX5_TOOLCHAIN "$MX5_TOOLCHAIN"
    need -x QEMU_ARM "$QEMU_ARM"
    need -x MX5DR_PROOT "$MX5DR_PROOT"
    need -f MX5DR_LIBPATCH "$MX5DR_LIBPATCH"
    need -f MX5DR_LIBPATCH_091 "$MX5DR_LIBPATCH_091"
    need -d MX5DR_LIBPATCH_DIR "$MX5DR_LIBPATCH_DIR"
    # the waa gates of the stock stage: oem-aa-mod 0.10.0 beside MX5DR_LIBPATCH (aap_service library, its files)
    for f in libpatch-aap_service.so resources/libpatch.conf resources/aap_system_attributes_UCP.xml; do
        need -f "oem-aa-mod 0.10.0 $f (waa gates)" "$(dirname "$MX5DR_LIBPATCH")/$f"
    done
    need -d WAA_CAR_PROFILE "$WAA_CAR_PROFILE"
    for f in libpatch.conf libpatch-aap_service.so aap_system_attributes_UCP.xml; do
        need -f "WAA_CAR_PROFILE/$f" "$WAA_CAR_PROFILE/$f"
    done
    need -f WAA_LIBPATCH_CONF "$WAA_LIBPATCH_CONF"
    need -d MX5DR_VEHICLE_EXPORT "$MX5DR_VEHICLE_EXPORT"
    need -f 'car sm.conf' "$CAR_SM/sm.conf"
    need -f 'car version.ini' "$CAR_SM/../version.ini"
    need -f MX5DR_REPLAY_CHAIN "$MX5DR_REPLAY_CHAIN"
    need -f 'tunnel database' "$TUNNEL_DB_DIR/tunnels-v1.bin"
    need -f 'tunnel manifest' "$TUNNEL_DB_DIR/tunnels-v1.manifest.json"
    # the AA DR host tests' private inputs (aa-dr/tools/release/host-lib.sh): without one, tests skip and fail the host stage
    need -f MX5DR_PYOSMIUM "$MX5DR_PYOSMIUM"
    need -f MX5DR_MAP_AID_UPLOADS "$MX5DR_MAP_AID_UPLOADS"
    logs=$(dirname "$(dirname "$MX5DR_VEHICLE_EXPORT")")
    for d in $(sed -e '/^#/d' "$MX5DR_MAP_AID_UPLOADS" 2>/dev/null); do [ -d "$logs/$d" ] || bad "map-aid upload missing: $logs/$d"; done
    need -f MX5DR_MAP_AID_DB "$MX5DR_MAP_AID_DB"
    need -f MX5DR_ND_CAN_CSV "$MX5DR_ND_CAN_CSV"
    need -f LIVI_RIG_DRIVER "$LIVI_RIG_DRIVER"
    for f in $(python3 -I "$ROOT/aa-dr/tools/release/trips.py" --sources); do need -f 'trip replay input' "$logs/$f"; done
    if [ -d "$(dirname "$HEAVY_LOCK")" ]; then ok "heavy-job lock $HEAVY_LOCK"
    else echo "note: no heavy-job lock (directory of $HEAVY_LOCK missing)"; fi

    echo "== tools"
    for t in python3 node busybox zip unzip file sha256sum md5sum git make cc c++ g++ gcc flock \
             nice dbus-daemon dbus-send dbus-monitor bash; do
        if command -v "$t" >/dev/null 2>&1; then ok "$t"; else bad "tool missing: $t"; fi
    done
    # the waa receiver and vwin gates make the fixture phone's TLS identities with it
    if python3 -c 'import cryptography' 2>/dev/null; then ok 'Python cryptography'
    else bad 'Python cryptography missing (waa receiver and vwin gates)'; fi
    # the tunnel database refresh (aa-dr/tools/refresh_tunnel_db.sh) downloads and rebuilds
    if command -v curl >/dev/null 2>&1 || command -v wget >/dev/null 2>&1; then ok 'curl or wget (tunnel db refresh)'
    elif command -v python3 >/dev/null 2>&1; then ok 'no curl/wget: the tunnel db refresh fetches with python3 urllib'
    else bad 'tool missing: curl, wget or python3 (tunnel db refresh)'; fi
    # pyosmium is needed only where the refresh runs; the script names it before any download
    if python3 -c 'import osmium' 2>/dev/null; then ok 'Python osmium (pyosmium, tunnel db refresh)'
    else echo 'note: no Python osmium (pyosmium): only the tunnel db refresh needs it (pip install --user osmium)'; fi
    # g10_soak.sh calls GNU time by this path
    if [ -x /usr/bin/time ]; then ok /usr/bin/time; else bad 'tool missing: /usr/bin/time (G10 soak)'; fi
    cc_v=$("$ARM_CC" -dumpversion 2>/dev/null)
    if [ "$cc_v" = 4.9.1 ]; then ok "ARM gcc 4.9.1"; else bad "ARM gcc $ARM_CC reports '${cc_v:-nothing}', not 4.9.1"; fi
    if "$QEMU_ARM" --version >/dev/null 2>&1; then ok 'qemu-arm runs'; else bad "qemu-arm does not run: $QEMU_ARM"; fi
    dbus_env
    if [ "$DBUS_GIVEN" = 1 ]; then ok "HOST_DBUS_FLAGS and HOST_DBUS_LIBS as configured"
    else
        need -d DBUS_DEV_ROOT "$DBUS_DEV_ROOT"
        need -f 'DBUS_LIB_DIR libdbus-1.so' "$DBUS_LIB_DIR/libdbus-1.so"
        if ! command -v pkg-config >/dev/null 2>&1; then bad 'tool missing: pkg-config (or set HOST_DBUS_FLAGS and HOST_DBUS_LIBS)'
        elif [ -n "$HOST_DBUS_FLAGS" ]; then ok "dbus-1 flags $HOST_DBUS_FLAGS"
        else bad "pkg-config finds no dbus-1 under $DBUS_DEV_ROOT"; fi
    fi
    if [ "$(id -u)" = 0 ]; then bad 'running as root turns fixture checks into skips'; fi
    if [ -n "$v" ]; then
        for t in gh curl; do
            if command -v "$t" >/dev/null 2>&1; then ok "$t (draft)"; else bad "tool missing for draft: $t"; fi
        done
    fi

    echo "== AA DR"
    FACTS=$(facts "$BUNDLE_VERSION" "$v" "${PAIR_COMMIT:-}")
    e=$(fact error); [ -z "$e" ] || bad "release tools: $e"
    newest=$(fact newest_pin); drift=$(fact drift)
    case $(fact bundle_vs_pin) in
        same)
            case $drift in
                none) ok "bundle-version $BUNDLE_VERSION is pinned and its shipped inputs are unchanged: no AA DR gating needed" ;;
                unknown*) bad "cannot tell whether AA DR changed since $newest: $drift" ;;
                *) bad "AA DR shipped inputs changed since the pinned $newest ($drift): bump aa-dr/packaging/bundle-version, then aadr and pin" ;;
            esac ;;
        newer)
            echo "AA DR needs gating: bundle-version $BUNDLE_VERSION is newer than the newest pin $newest (aadr, then pin)"
            if [ -n "$v" ]; then bad "AA DR $BUNDLE_VERSION is not pinned yet: unified needs a pinned AA DR"; fi ;;
        *) bad "bundle-version $BUNDLE_VERSION is older than the newest pin $newest" ;;
    esac
    if [ "$(fact aadr_rule)" = ok ]; then ok "AA DR number $BUNDLE_VERSION follows the newest release"
    else bad "AA DR number: $(fact aadr_rule)"; fi
    prev=$(fact prev_pin)
    if [ "$REL_PREVIOUS_TAG" = "v$prev" ]; then ok "REL_PREVIOUS_TAG $REL_PREVIOUS_TAG (newest pin below $BUNDLE_VERSION)"
    else bad "REL_PREVIOUS_TAG is $REL_PREVIOUS_TAG; the newest pin below $BUNDLE_VERSION is v$prev"; fi
    if [ "$REL_PREVIOUS_SHA256" = "$(fact prev_pin_sha)" ]; then ok 'REL_PREVIOUS_SHA256 matches AA_DR_PUBLISHED'
    else bad "REL_PREVIOUS_SHA256 is not AA_DR_PUBLISHED[$prev]"; fi
    if [ ! -f "$PREVIOUS_ZIP" ]; then bad "previous AA DR ZIP missing: $PREVIOUS_ZIP"
    elif [ "$(sha "$PREVIOUS_ZIP")" != "$REL_PREVIOUS_SHA256" ]; then bad "$PREVIOUS_ZIP does not match REL_PREVIOUS_SHA256"
    else ok "previous ZIP $PREVIOUS_ZIP"
        if [ "$(fact prev_commit)" = "$G11_BASE_COMMIT" ]; then ok "G11_BASE_COMMIT is the previous ZIP's commit"
        else bad "G11_BASE_COMMIT $G11_BASE_COMMIT is not the previous ZIP's commit $(fact prev_commit)"; fi
    fi
    # G11 replay arguments (aa-dr/tests/gates/g11_replay.sh; unset = the gate's defaults)
    echo "G11 replay: G11_BASE_ARGS='${G11_BASE_ARGS:-}' G11_CAND_ARGS='${G11_CAND_ARGS:-}'"

    if [ -n "$v" ]; then
        echo "== unified v$v"
        if [ "$(fact version_bump)" = needed ]; then
            bad "CMU TUNE inputs changed since $(fact prev_release) but tools/build_package.py VERSION is still $(fact cmutune_version)"
        fi
        [ -n "$(fact prev_release)" ] || bad "no release tag below v$v"
        [ "$(fact version_rule)" = ok ] || bad "version numbers: $(fact version_rule)"
        if git rev-parse -q --verify "refs/tags/v$v" >/dev/null; then bad "tag v$v exists"; fi
        [ ! -e "$OUT/release-v$v" ] || bad "out/release-v$v exists"
        [ ! -e "$OUT/release-v$v.ci" ] || bad "out/release-v$v.ci exists (logs of an earlier failed run)"
        az=$OUT/mazda-aa-dr-v$BUNDLE_VERSION.zip
        if [ ! -f "$az" ] || [ ! -f "$az.sha256" ]; then bad "AA DR ZIP or its .sha256 missing: $az"
        elif [ "$(sha "$az")" != "$(cut -c1-64 "$az.sha256")" ]; then bad "$az does not match its .sha256"
        elif [ "$(sha "$az")" != "$(fact pin_sha)" ]; then bad "$az is not the pinned AA DR $BUNDLE_VERSION"
        else ok "AA DR ZIP $az (pinned)"; fi
        tree=$(fact tree)
        if [ -z "$tree" ]; then ok 'working tree clean'; else bad "working tree is not clean: $tree"; fi
    fi
    if [ "$PROBLEMS" = 0 ]; then echo "check: ok"; return 0; fi
    echo "check: $PROBLEMS problem(s)"
    return 1
}

preflight() {  # preflight [X.Y.Z]: check, and stop on problems (a dry run goes on)
    cmd_check "${1:-}" && return 0
    [ "$DRY" = 1 ] || die "fix the problems above first"
    echo "(dry run: going on despite the problems)"
}

lock() {  # the owner's one-heavy-job rule
    [ -d "$(dirname "$HEAVY_LOCK")" ] || return 0
    if [ "$DRY" = 1 ]; then echo "would take: flock -n $HEAVY_LOCK"; return 0; fi
    exec 9>>"$HEAVY_LOCK"
    if [ "${RELEASE_WAIT:-0}" = 1 ]; then flock 9 || die "flock failed on $HEAVY_LOCK"
    else flock -n 9 || die "another heavy job holds $HEAVY_LOCK (RELEASE_WAIT=1 waits for it)"; fi
}

# ---------------------------------------------------------------- results
# The summary file is written from the start with "result: incomplete"; every line is appended as
# it is known and the result line is replaced at the end.
SF=
FAILED=0
begin_summary() {  # begin_summary FILE HEADER-LINE...
    f=$1; shift
    if [ "$DRY" = 1 ]; then echo "would write the summary $f:"; printf '%s\n' "$@"; return 0; fi
    SF=$f
    printf '%s\n' "$@" 'result: incomplete' > "$SF" || die "cannot write $SF"
}
put() {  # put LINE...: append to the summary
    [ -z "$SF" ] && return 0
    printf '%s\n' "$@" >> "$SF" || die "cannot write $SF"
}
finish() {  # finish RESULT: replace the result line
    [ -z "$SF" ] && return 0
    { sed "s/^result: incomplete\$/result: $1/" "$SF" > "$SF.tmp" && mv "$SF.tmp" "$SF"; } || die "cannot write $SF"
    echo "summary: $SF"
    echo "result: $1"
}
# record RESULT NAME SECONDS NOTE: one summary line; anything but PASS fails the run
record() {
    line=$(printf '%-7s %-22s %8s  %s' "$1" "$2" "$(dur "$3")" "$4")
    echo "$line"
    put "$line"
    [ "$1" = PASS ] || FAILED=1
}

# ---------------------------------------------------------------- aadr
stage_evidence() {  # the evidence files that hold a stage's checks
    case $1 in
        build) echo arm-build.txt ;; zip) echo zipcheck.txt ;; host) echo host-tests.txt ;;
        pack) echo packaging-tests.txt ;; arm) echo arm-tests.txt ;; soak) echo soak.txt ;;
        replay) echo replay.txt ;;
        stock) for f in "$W"/evidence/stock-*.txt; do [ -e "$f" ] && echo "${f##*/}"; done ;;
    esac
}

tunnel_osm_timestamp() {  # the manifest's source.osm_timestamp, or unknown
    python3 -c 'import json, sys
try: print(json.load(open(sys.argv[1]))["source"]["osm_timestamp"])
except Exception: print("unknown")' "$1/tunnels-v1.manifest.json" 2>/dev/null
}

tunnel_refresh() {  # the tunnel database of the latest OSM extract, or the kept one (REL_TUNNEL_REFRESH=keep)
    if [ "${REL_TUNNEL_REFRESH:-refresh}" = keep ]; then
        tunnel_note="tunnel db: NOT REFRESHED (REL_TUNNEL_REFRESH=keep): osm_timestamp $(tunnel_osm_timestamp "$TUNNEL_DB_DIR")"
        echo "$tunnel_note"
    else
        x "$ROOT/aa-dr/tools/refresh_tunnel_db.sh" "$TUNNEL_DB_DIR"
        tunnel_note="tunnel db: refreshed: osm_timestamp $(tunnel_osm_timestamp "$TUNNEL_DB_DIR")"
    fi
}

tunnel_verify() {  # tunnel_verify DIR COMMIT: DIR's .bin is the one its manifest records, cut at COMMIT's floor
    if [ "$DRY" = 1 ] && [ "${REL_TUNNEL_REFRESH:-refresh}" != keep ]; then
        echo "would check: tunnel db after the refresh: tunnels-v1.bin md5 = manifest bin.md5, floor = tunnel_map.h"
        return 0
    fi
    floor=$(git show "$2:aa-dr/src/navigation/tunnel_map.h" 2>/dev/null |
        sed -n 's/^static const double TUNNEL_MAP_MIN_LENGTH_M=\([0-9.]*\);.*/\1/p')
    why=$(python3 -c 'import hashlib, json, sys
d, floor = sys.argv[1], sys.argv[2]
try:
    m = json.load(open(d + "/tunnels-v1.manifest.json"))
    have = hashlib.md5(open(d + "/tunnels-v1.bin", "rb").read()).hexdigest()
    rec = (m.get("bin") or {}).get("md5")
    cut = (m.get("params") or {}).get("bin_min_length_m")
except Exception as e:
    print("cannot read it: %s" % e); sys.exit()
if not floor:
    print("cannot read TUNNEL_MAP_MIN_LENGTH_M from tunnel_map.h of the build commit")
elif rec != have:
    print("tunnels-v1.bin md5 %s is not the .bin its manifest records (bin.md5 %s)" % (have, rec or "missing"))
elif cut is None or float(cut) != float(floor):
    print("the manifest records a .bin cut at %s m, tunnel_map.h TUNNEL_MAP_MIN_LENGTH_M is %s m" % (cut, floor))
else:
    print("")' "$1" "$floor" 2>&1)
    if [ -z "$why" ]; then
        ok "tunnel db: tunnels-v1.bin is the one its manifest records, cut at $floor m (tunnel_map.h)"
        return 0
    fi
    why="tunnel db $1 (from $TUNNEL_DB_DIR) does not match this build: $why; run release.sh aadr without REL_TUNNEL_REFRESH=keep, which rebuilds it"
    [ "$DRY" = 1 ] || die "$why"
    echo "would stop: $why"
}

cmd_aadr() {
    stages=$AADR_STAGES; shortened=
    while [ $# -gt 0 ]; do
        case $1 in
            --stages) [ $# -ge 2 ] || usage
                stages=
                for s in $AADR_STAGES; do
                    case " build zip $2 " in *" $s "*) stages="$stages${stages:+ }$s" ;; esac
                done
                for s in $2; do case " $AADR_STAGES " in *" $s "*) ;; *) echo "unknown stage: $s" >&2; usage ;; esac; done
                [ "$stages" = "$AADR_STAGES" ] || shortened="$shortened --stages \"$2\""
                shift 2 ;;
            --g9-stride) [ $# -ge 2 ] || usage
                case $2 in '' | *[!0-9]* | 0) die "--g9-stride needs a positive number" ;; esac
                [ "$2" -le "$REL_G9_STRIDE" ] || shortened="$shortened --g9-stride $2"
                REL_G9_STRIDE=$2; shift 2 ;;
            *) usage ;;
        esac
    done
    case " $stages " in *" soak "*) [ "${REL_SOAK:?}" != fast ] || shortened="$shortened REL_SOAK=fast" ;; esac
    # a wrong AA DR number stops here, before any download or gate (a dry run too)
    # the numbers of the commit aadr builds, here and in preflight's check (not the working files)
    BUNDLE_VERSION=$(git show HEAD:aa-dr/packaging/bundle-version) PAIR_COMMIT=HEAD
    FACTS=$(facts "$BUNDLE_VERSION" '' HEAD)
    [ "$(fact aadr_rule)" = ok ] || die "AA DR number: $(fact aadr_rule)$(fact error)"
    # The owner's rule: every release carries the OSM that is the latest at that time. The refresh
    # (after preflight, so a release that fails there spends no download) comes before anything reads
    # TUNNEL_DB_DIR; a failed download, checksum or build stops the release, and
    # REL_TUNNEL_REFRESH=keep releases with the existing database deliberately; either way tunnel_verify
    # (on the copy in the run folder) stops unless that .bin is the one its manifest records, cut at
    # tunnel_map.h's floor. A host with no database
    # yet (or a .bin without its manifest) refreshes first, because preflight needs the files the refresh makes.
    if [ "${REL_TUNNEL_REFRESH:-refresh}" != keep ] && \
            { [ ! -f "$TUNNEL_DB_DIR/tunnels-v1.bin" ] || [ ! -f "$TUNNEL_DB_DIR/tunnels-v1.manifest.json" ]; }; then
        tunnel_refresh
        preflight
    else
        preflight
        tunnel_refresh
    fi
    commit=$(git rev-parse HEAD) && short=$(git rev-parse --short HEAD) || die 'git rev-parse failed'
    version=$(git show HEAD:aa-dr/packaging/bundle-version) || die 'no committed bundle-version'
    n=1; while [ -e "$OUT/aadr-gates/$short-$n" ]; do n=$((n + 1)); done
    W=$OUT/aadr-gates/$short-$n
    lock
    echo "== AA DR $version gates on $commit in $W"
    # the work folder setup.sh would make, from the local repository (setup.sh clones the old
    # standalone repository over SSH)
    x mkdir -p "$W/jobs" "$W/evidence" "$W/dist" "$W/previous" "$W/guestlib" "$W/qbin"
    # the configured qemu-arm first on PATH (common.sh qemu_env then keeps PATH as it is)
    x ln -s "$QEMU_ARM" "$W/qbin/qemu-arm"
    x git clone -q "$ROOT" "$W/mono"
    x git -C "$W/mono" checkout -q --detach "$commit"
    if [ "$DRY" != 1 ]; then [ "$(git -C "$W/mono" rev-parse HEAD)" = "$commit" ] || die 'clone is not at the commit'; fi
    x ln -s mono/aa-dr "$W/source"
    x mkdir -p "$W/mono/aa-dr/private-data/osm"
    x cp "$TUNNEL_DB_DIR/tunnels-v1.bin" "$TUNNEL_DB_DIR/tunnels-v1.manifest.json" "$W/mono/aa-dr/private-data/osm/"
    # the copy is what the run packages; the shared files may change while RELEASE_WAIT=1 waits for the lock
    if [ "$DRY" = 1 ]; then tunnel_verify "$TUNNEL_DB_DIR" "$commit"; else tunnel_verify "$W/mono/aa-dr/private-data/osm" "$commit"; fi
    x cp "$PREVIOUS_ZIP" "$W/previous/"
    if [ "$DRY" != 1 ]; then [ "$(sha "$W/previous/${PREVIOUS_ZIP##*/}")" = "$REL_PREVIOUS_SHA256" ] || die 'previous ZIP hash'; fi
    x cp "$MX5DR_STOCK_ROOT/usr/lib/libz.so.1.2.5" "$W/guestlib/libz.so.1"
    env_file="TAG='v$version'
COMMIT='$commit'
REPO='$AADR_GITHUB_REPO'
NAME='mazda-aa-dr-v$version'
G11_BASE_ARGS='${G11_BASE_ARGS:-}'
G11_CAND_ARGS='${G11_CAND_ARGS:-}'"
    if [ "$DRY" = 1 ]; then printf 'would write %s:\n%s\n' "$W/release.env" "$env_file"
    else printf '%s\n' "$env_file" > "$W/release.env" || die "cannot write $W/release.env"; fi
    begin_summary "$W/SUMMARY.txt" "AA DR $version gate run ${W##*/}" "commit $commit" \
        "settings: REL_SOAK=$REL_SOAK REL_G9_STRIDE=$REL_G9_STRIDE REL_GATE_FLAGS='$REL_GATE_FLAGS' REL_WIRELESS=${REL_WIRELESS:-}" \
        "  G11_BASE_COMMIT=$G11_BASE_COMMIT G11_BASE_ARGS='${G11_BASE_ARGS:-}' G11_CAND_ARGS='${G11_CAND_ARGS:-}' previous=$REL_PREVIOUS_TAG" \
        "$tunnel_note" \
        "shortened:${shortened:- no}"

    dbus_env
    # REL_WIRELESS=1 (from the caller's environment): the build stage adds the optional wireless AA
    # payload and the zip stage packs it; unset, the ZIP is today's build
    REL_WIRELESS=${REL_WIRELESS:-}
    # shellcheck disable=SC2034 # exported through the list below
    REL_WORK=$W REL_POINTER=$W/pointer MX5DR_AA_STOCK=$MX5DR_STOCK_ROOT MX5DR_LDS_STOCK=$MX5DR_STOCK_ROOT
    # shellcheck disable=SC2034 # exported through the list below
    MX5DR_ARM_GUEST_LIBDIR=$W/guestlib
    exports='REL_WORK REL_POINTER MX5DR_STOCK_ROOT MX5DR_AA_STOCK MX5DR_LDS_STOCK MX5DR_LIBPATCH
        MX5DR_LIBPATCH_091 MX5DR_LIBPATCH_DIR MX5DR_VEHICLE_EXPORT MX5DR_REPLAY_CHAIN REL_PREVIOUS_TAG
        REL_PREVIOUS_SHA256 G11_BASE_COMMIT G11_BASE_ARGS G11_CAND_ARGS PKG_CONFIG_PATH PKG_CONFIG_SYSROOT_DIR QEMU_ARM
        MX5DR_PROOT MX5_TOOLCHAIN REL_SOAK REL_G9_STRIDE REL_GATE_FLAGS HOST_DBUS_FLAGS HOST_DBUS_LIBS
        MX5DR_ARM_GUEST_LIBDIR REL_WIRELESS WAA_CAR_PROFILE WAA_LIBPATCH_CONF MX5DR_PYOSMIUM MX5DR_MAP_AID_UPLOADS
        MX5DR_MAP_AID_DB MX5DR_ND_CAN_CSV LIVI_RIG_DRIVER'
    # shellcheck disable=SC2086,SC2163 # export the variables the list names
    export $exports
    PATH=$W/qbin:$PATH; export PATH
    if [ "$DRY" = 1 ]; then
        echo "environment of every stage:"
        for e in $exports; do eval "echo \"  export \$(q \"$e=\${$e:-}\")\""; done
        echo "  export PATH=$W/qbin:\$PATH"
    fi

    # Each stage runs under nice -n 10 (its own nice calls nest inside); it logs to
    # WORK/jobs/STAGE.log and keeps its checks in WORK/evidence.
    stop=
    for s in $stages; do
        if [ -n "$stop" ]; then record 'NOT RUN' "$s" 0 "$stop failed"; continue; fi
        cmd="nice -n 10 sh $W/source/tools/release/$s.sh $W"
        if [ "$DRY" = 1 ]; then echo "[$W] $cmd  (logs to $W/jobs/$s.log)"; continue; fi
        echo "== $s start $(date -u +%H:%M:%SZ) load $(cut -d' ' -f1-3 /proc/loadavg)"
        start=$(date +%s)
        (cd "$W" && nice -n 10 sh "$W/source/tools/release/$s.sh" "$W"); rc=$?
        took=$(($(date +%s) - start))
        note="exit $rc"
        case $s in
            arm) note="$note; $(grep -h '^ARM_TIMING_RETRIES=' "$W/evidence/arm-tests.txt" 2>/dev/null | tr '\n' ';')" ;;
            stock) note="$note; g9 stride $REL_G9_STRIDE" ;;
            soak) note="$note; REL_SOAK=${REL_SOAK:?}" ;;
        esac
        if [ "$rc" = 0 ]; then record PASS "$s" "$took" "$note"; else
            record FAILED "$s" "$took" "$note"
            # the failing check lines, for comparison with the previous release record
            files="$W/jobs/$s.log"
            for f in $(stage_evidence "$s"); do files="$files $W/evidence/$f"; done
            # shellcheck disable=SC2086 # file list without spaces
            lines=$(grep -hE 'CHECK FAIL|^FAIL|^FAILED|^ERROR|Error:|Assertion .* failed|^DIFF|exit=[1-9]|EXIT=[1-9]' $files 2>/dev/null | head -n 20 | sed 's/^/        /')
            [ -z "$lines" ] || put "$lines"
            case $s in build | zip) stop=$s ;; esac
        fi
    done
    if [ "$DRY" = 1 ]; then echo "would check: HEAD is still $commit"; return 0; fi
    now=$(git rev-parse HEAD)
    zcheck head-after "$([ "$now" = "$commit" ] && echo 1)" "HEAD $now"
    put "zip $(cat "$W/dist/mazda-aa-dr-v$version.zip.sha256" 2>/dev/null || echo 'not built')"

    if [ "$FAILED" = 1 ]; then result=FAILED; rc=1
    elif [ -n "$shortened" ]; then result='passed, shortened'; rc=3
    else result=passed; rc=0; fi
    finish "$result"
    exit $rc
}

# ---------------------------------------------------------------- pin
cmd_pin() {
    [ $# = 0 ] || usage
    short=$(git rev-parse --short HEAD) || die 'git rev-parse failed'
    n=1; W=
    while [ -e "$OUT/aadr-gates/$short-$n" ]; do W=$OUT/aadr-gates/$short-$n; n=$((n + 1)); done
    [ -n "$W" ] || die "no gate run of HEAD ($short) under out/aadr-gates: run ./release.sh aadr"
    result=$(sed -n 's/^result: //p' "$W/SUMMARY.txt" 2>/dev/null)
    case $result in '' | incomplete) die "$W/SUMMARY.txt has no final result (the run did not finish)" ;; esac
    grep -Eq '^PASS +build ' "$W/SUMMARY.txt" && grep -Eq '^PASS +zip ' "$W/SUMMARY.txt" ||
        die "the build and zip stages of ${W##*/} did not both pass"
    TAG='' NAME='' COMMIT=''
    . "$W/release.env"
    v=${TAG#v}; zip=$W/dist/$NAME.zip
    [ -f "$zip" ] && [ -f "$zip.sha256" ] || die "$zip or its .sha256 missing"
    s=$(sha "$zip")
    [ "$s" = "$(cut -c1-64 "$zip.sha256")" ] || die "$zip does not match its .sha256"
    FACTS=$(facts "$v" '' "$COMMIT")
    [ -z "$(fact error)" ] || die "release tools: $(fact error)"
    [ -z "$(fact pin_sha)" ] || die "AA DR $v is already in AA_DR_PUBLISHED"
    [ "$(fact aadr_rule)" = ok ] || die "AA DR number: $(fact aadr_rule)"
    [ ! -e "$OUT/$NAME.zip" ] || die "out/$NAME.zip exists"
    git diff --quiet -- tools/release_build.py && git diff --cached --quiet ||
        die 'tools/release_build.py has edits or the index has staged changes'
    echo "== gate summary of ${W##*/}"
    cat "$W/SUMMARY.txt"
    line="    '$v': '$s',"
    msg="chore(release): pin AA DR $v

게이트를 돌린 AA DR $v ZIP(커밋 ${COMMIT%"${COMMIT#???????}"})을 통합 빌더의 고정
목록(AA_DR_PUBLISHED)에 넣는다. ZIP과 .sha256은 out/에 두었다.
sha256 $s

게이트 요약: $result (out/aadr-gates/${W##*/}/SUMMARY.txt)"
    x cp "$zip" "$zip.sha256" "$OUT/"
    if [ "$DRY" = 1 ]; then
        echo "would add to AA_DR_PUBLISHED in tools/release_build.py:"
        echo "$line"
        echo "would commit tools/release_build.py with:"
        printf '%s\n' "$msg" | sed 's/^/    /'
        return 0
    fi
    tmp=$OUT/release_build.py.pin
    awk -v line="$line" '
        /^AA_DR_PUBLISHED = \{/ { inside = 1 }
        inside && /^\}/ { print line; inside = 0; done = 1 }
        { print }
        END { exit !done }' tools/release_build.py > "$tmp" || die 'AA_DR_PUBLISHED not found'
    cat "$tmp" > tools/release_build.py && rm -f "$tmp"
    python3 -I -B -c 'import sys; sys.path.insert(0, "tools"); import release_build as r
sys.exit(r.AA_DR_PUBLISHED.get(sys.argv[1]) != sys.argv[2])' "$v" "$s" || die 'the edited AA_DR_PUBLISHED does not hold the pin'
    git add tools/release_build.py && git commit -q -m "$msg" || die 'commit failed'
    echo "pinned AA DR $v: $(git log --oneline -1)"
}

# ---------------------------------------------------------------- unified
# t NAME CMD...: one unified step in $ROOT under nice 10, logged to $L/NAME.log
t() {
    tn=$1; shift
    log=$L/$tn.log
    if [ "$DRY" = 1 ]; then echo "[$ROOT] $(q nice -n 10 "$@") > $log 2>&1"; last=PASS; return 0; fi
    start=$(date +%s)
    nice -n 10 "$@" > "$log" 2>&1; rc=$?
    took=$(($(date +%s) - start))
    note=$(tail -n 1 "$log" | cut -c1-100)
    # A skip for want of a tool, an input or a non-root user fails the test; the skips some shells
    # need by design (built-in sync, nice, sleep) only show as skips=N.
    nsk=$(grep -ciE '^skip' "$log")
    sk=$(grep -iE '^skip' "$log" | grep -E '^SKIP:|\(no |running as root' | head -n 1 | cut -c1-100)
    if [ "$rc" != 0 ]; then last=FAIL; note="exit $rc: $note"
    elif [ -n "$sk" ]; then last=SKIPPED; note=$sk
    else last=PASS; fi
    [ "$nsk" = 0 ] || note="skips=$nsk; $note"
    record "$last" "$tn" "$took" "$note"
    [ "$last" = PASS ]
}

# zcheck NAME OK NOTE: one ZIP check line
zcheck() { if [ "$2" = 1 ]; then record PASS "$1" 0 "$3"; else record FAILED "$1" 0 "$3"; fi; }

cmd_unified() {  # the version is checked by the caller: X.Y.Z (unified) or X.Y.Z.N (test)
    [ $# = 1 ] || usage
    v=$1
    preflight "$v"
    commit=$(git rev-parse HEAD) || die 'git rev-parse failed'
    R=$OUT/release-v$v
    L=$R.ci
    ZIP=$R/mazda-cmu-tune-v$v.zip
    AZ=$OUT/mazda-aa-dr-v$BUNDLE_VERSION.zip
    RF=$MX5DR_STOCK_ROOT
    lock
    x mkdir -p "$L"
    begin_summary "$L/CI_SUMMARY.txt" "mazda-cmu-tune v$v release checks" "commit $commit" \
        "aa-dr zip $(cat "$AZ.sha256" 2>/dev/null)"
    stop=
    # the fixture tests read out/cmutune and out/cmutune-oracle: rebuild them with the arguments
    # release_build.py gives the same script
    t package python3 -I tools/build_package.py --car-sm "$CAR_SM" --rootfs "$RF" --out "$OUT/cmutune" \
        --arm-cc "$ARM_CC" || stop=package
    if [ -z "$stop" ]; then
        t build python3 tools/release_build.py --version "$v" --car-sm "$CAR_SM" --rootfs "$RF" \
            --arm-cc "$ARM_CC" --mx5dr-zip "$AZ" --out "$R" || stop=build
    fi
    if [ -n "$stop" ]; then finish "FAILED ($stop)"; exit 1; fi
    # release_build.py wants a new --out, so the logs move in only now
    x mv "$L" "$R/ci"
    L=$R/ci
    x mv "$L/CI_SUMMARY.txt" "$R/CI_SUMMARY.txt"
    [ "$DRY" = 1 ] || SF=$R/CI_SUMMARY.txt
    put "zip $(cat "$ZIP.sha256" 2>/dev/null)"
    x mkdir -p "$L/bin" "$L/unzip"
    for applet in sh awk; do
        bb="exec busybox $applet \"\$@\""
        car="exec $(q "$QEMU_ARM" -L "$RF" "$RF/bin/busybox") $applet \"\$@\""
        if [ "$DRY" = 1 ]; then
            echo "would write $L/bin/bb$applet: $bb"
            echo "would write $L/bin/car$applet: $car"
        else
            printf '#!/bin/sh\n%s\n' "$bb" > "$L/bin/bb$applet"
            printf '#!/bin/sh\n%s\n' "$car" > "$L/bin/car$applet"
            chmod +x "$L/bin/bb$applet" "$L/bin/car$applet"
        fi
    done
    U=$L/unzip
    x unzip -q "$ZIP" -d "$U"

    # checks on the real ZIP (the release_zip/release_build tests use synthetic archives)
    if [ "$DRY" = 1 ]; then
        echo "would check $ZIP: one .up (at the root), build-info release=$v commit=$commit dirty=no," \
             "every SHA256SUMS, tunnels-v1.bin, bundle-version $BUNDLE_VERSION, cmutune $(fact cmutune_version)"
    else
        root_up=$(unzip -Z1 "$ZIP" | grep -c '^[^/]*\.up$'); any_up=$(unzip -Z1 "$ZIP" | grep -c '\.up$')
        zcheck zip-entry "$([ "$root_up" = 1 ] && [ "$any_up" = 1 ] && echo 1)" ".up at root $root_up, anywhere $any_up"
        bi=$(tr '\n' ' ' < "$U/cmutune/build-info.txt")
        zcheck zip-build-info "$(grep -qx "release=$v" "$U/cmutune/build-info.txt" &&
            grep -qx "commit=$commit" "$U/cmutune/build-info.txt" &&
            grep -qx 'dirty=no' "$U/cmutune/build-info.txt" && echo 1)" "$(printf '%s' "$bi" | cut -c1-100)"
        sums_ok=1; sums=0
        for m in $(unzip -Z1 "$ZIP" | grep 'SHA256SUMS$'); do
            sums=$((sums + 1))
            (cd "$U/$(dirname "$m")" && sha256sum -c --quiet SHA256SUMS >/dev/null 2>&1) || { sums_ok=0; echo "SHA256SUMS fails: $m"; }
        done
        zcheck zip-sha256sums "$([ "$sums_ok" = 1 ] && [ "$sums" -gt 0 ] && echo 1)" "$sums SHA256SUMS files"
        zcheck zip-tunnel-db "$([ -s "$U/tunnels-v1.bin" ] && echo 1)" "md5 $(md5sum "$U/tunnels-v1.bin" 2>/dev/null | cut -c1-32)"
        bv=$(cat "$U/bundle-version" 2>/dev/null); cv=$(cut -d' ' -f1 "$U/cmutune/version.txt" 2>/dev/null)
        zcheck zip-versions "$([ "$bv" = "$BUNDLE_VERSION" ] && [ "$cv" = "$(fact cmutune_version)" ] && echo 1)" \
            "aa-dr $bv, cmutune $cv"
    fi

    SM=$CAR_SM
    t release_zip python3 -I tests/release_zip_test.py
    t release_build python3 -I tests/release_build_test.py
    t release_sh python3 -I tests/release_sh_test.py
    t meters_gui node tests/meters_gui_test.js
    t meters_daemon python3 tests/meters_daemon_test.py
    t recipe env "AWKS=awk|busybox awk|$QEMU_ARM -L $RF $RF/bin/busybox awk" sh tests/recipe_test.sh "$SM" "$RF"
    # the log pattern database with CMU TUNE's rules through the car's own syslog-ng (qemu-arm)
    t syslog_rules python3 -I tests/syslog_rules_test.py "$RF" "$QEMU_ARM" "$OUT/cmutune-oracle/rules.xml"
    # item usbquiet: the stock and the patched USB manager's real ping and recovery code side by side (qemu-arm)
    t usbquiet python3 -I tests/usbquiet_test.py "$RF" "$QEMU_ARM" "$ARM_CC"
    t camwarn_build "$ARM_CC" -std=gnu99 -O2 -Wall -Werror tests/camwarn_arm.c -o "$L/bin/camwarn"
    t camwarn "$QEMU_ARM" -L "$RF" "$L/bin/camwarn" "$RF/jci/nativegui/svcjcinativegui.so" "$OUT/cmutune-oracle/svcjcinativegui.so"
    # item btfast: the packaged tool and lib.sh against the stock settings server (the CMU's BusyBox, PRoot + qemu-arm)
    t btfast_stock env "QEMU_ARM=$QEMU_ARM" "MX5DR_PROOT=$MX5DR_PROOT" sh tests/btfast_stock_test.sh "$RF" "$ARM_CC"
    for f in car_fixture touch_fixture; do
        t "$f-sh" sh "tests/${f}_test.sh" "$SM" "$RF"
        t "$f-bb" env "TEST_SHELL=$L/bin/bbsh" "TEST_AWK=$L/bin/bbawk" sh "tests/${f}_test.sh" "$SM" "$RF"
        t "$f-car" env "TEST_SHELL=$L/bin/carsh" "TEST_AWK=$L/bin/carawk" sh "tests/${f}_test.sh" "$SM" "$RF"
    done
    # the wireless touch entry with the CMU's own BusyBox utilities (PRoot + qemu-arm over the stock root)
    t touch_wireless_stock env "QEMU_ARM=$QEMU_ARM" "MX5DR_PROOT=$MX5DR_PROOT" sh tests/touch_wireless_stock.sh "$SM" "$RF"
    # item radio at boot: the stock start_wifi.sh with its recipe, the selector and its admission record
    # (the CMU's own BusyBox through PRoot + qemu-arm, and the host shell)
    t radio_pick-car env "QEMU_ARM=$QEMU_ARM" "MX5DR_PROOT=$MX5DR_PROOT" sh tests/radio_pick_test.sh "$RF"
    t radio_pick-sh env TEST_SHELL=sh sh tests/radio_pick_test.sh "$RF"
    # item radio's diagnostic wl12xx.ko against the stock module, side by side on ARM (unicorn), made at test time
    t wl12xx_diag python3 tests/wl12xx_diag_test.py "$RF"   # unicorn: a user site package
    # item radio's two Wi-Fi firmware images against the stock image, executed side by side (unicorn: a server test)
    t wl128x_fw python3 tests/wl128x_fw_test.py "$RF"
    # the diagnostic module loaded by the stock 3.0.35 kernel through the edited start_wifi.sh, and the stock
    # control boot (system VM: a server test, the pod image has no system emulator; this run holds the heavy lock)
    t radio_vm python3 tests/radio_vm_test.py "$RF" "$L/radio-vm"
    A=$U/third_party/oem-aa-mod
    t aatouch-sh sh tests/aatouch_test.sh "$SM" "$RF" "$A"
    t aatouch-bb env "TEST_SHELL=$L/bin/bbsh" sh tests/aatouch_test.sh "$SM" "$RF" "$A"
    t aatouch-car env "TEST_SHELL=$L/bin/carsh" sh tests/aatouch_test.sh "$SM" "$RF" "$A"
    # the two upgrade cases: a clean stock car, and one that went through the previous official
    # release first (the test finds it itself: the highest published release below this version,
    # the ZIP GitHub published); then the short case of a car with AA TOUCH and only the LVDS speed
    # lock off (INSTALL only). The work folders hold a copy of the stock root each: one at a time
    E2E_ROOTFS=$RF E2E_EXPORT=$MX5DR_VEHICLE_EXPORT E2E_QEMU=$QEMU_ARM E2E_PROOT=$MX5DR_PROOT
    export E2E_ROOTFS E2E_EXPORT E2E_QEMU E2E_PROOT
    t e2e-stock python3 tests/e2e_release_test.py "$ZIP" stock "$L/e2e-stock"
    t e2e-previous python3 tests/e2e_release_test.py "$ZIP" previous "$L/e2e-previous"
    t e2e-partial python3 tests/e2e_release_test.py "$ZIP" partial "$L/e2e-partial"
    if [ "$DRY" = 1 ]; then echo "would check: the working tree is still clean and HEAD is still $commit"; return 0; fi
    st=$(git status --porcelain --untracked-files=normal | tr '\n' ';' | cut -c1-100)
    zcheck tree-after "$([ -z "$st" ] && echo 1)" "${st:-clean}"
    now=$(git rev-parse HEAD)
    zcheck head-after "$([ "$now" = "$commit" ] && echo 1)" "HEAD $now"

    if [ "$FAILED" = 1 ]; then result=FAILED; else result=passed; fi
    finish "$result"
    [ "$result" = passed ]
}

# ---------------------------------------------------------------- draft
cmd_draft() {
    [ $# -ge 1 ] || usage
    v=$1; shift; notes=; accept=0; xyz "$v"
    while [ $# -gt 0 ]; do
        case $1 in
            --notes) [ $# -ge 2 ] || usage; notes=$2; shift 2 ;;
            --accept-summary) accept=1; shift ;;
            *) usage ;;
        esac
    done
    [ -n "$notes" ] && [ -s "$notes" ] || die 'draft needs --notes FILE (the release notes)'
    R=$OUT/release-v$v; ZIP=$R/mazda-cmu-tune-v$v.zip
    [ -f "$ZIP" ] && [ -f "$ZIP.sha256" ] || die "$ZIP or its .sha256 missing: run ./release.sh unified $v"
    S=$R/CI_SUMMARY.txt
    [ -f "$S" ] || die "$S missing: run ./release.sh unified $v"
    # the summary must describe exactly this ZIP
    zsha=$(sha "$ZIP")
    [ "$zsha" = "$(cut -c1-64 "$ZIP.sha256")" ] || die "$ZIP does not match its .sha256"
    bi=$(unzip -p "$ZIP" cmutune/build-info.txt) || die "no cmutune/build-info.txt in $ZIP"
    commit=$(printf '%s\n' "$bi" | sed -n 's/^commit=//p')
    [ -n "$commit" ] || die "no commit= in the ZIP's cmutune/build-info.txt"
    [ "$(printf '%s\n' "$bi" | sed -n 's/^release=//p')" = "$v" ] || die "the ZIP's build-info is not release=$v"
    [ "$(sed -n '1s/^mazda-cmu-tune v\(.*\) release checks$/\1/p' "$S")" = "$v" ] || die "$S is not for v$v"
    [ "$(sed -n 's/^commit //p' "$S")" = "$commit" ] || die "$S names another commit than the ZIP's $commit"
    [ "$(sed -n 's/^zip \([0-9a-f]\{64\}\) .*/\1/p' "$S")" = "$zsha" ] || die "$S names another ZIP sha256 than $zsha"
    result=$(sed -n 's/^result: //p' "$S")
    nf=$notes
    if [ "$result" != passed ]; then
        [ "$accept" = 1 ] || die "CI_SUMMARY.txt for v$v says '${result:-nothing}', not passed (--accept-summary overrides)"
        nf=$R/ci/draft-notes.md
        if [ "$DRY" = 1 ]; then echo "would write $nf: the notes plus the accepted CI result '$result'"
        else
            mkdir -p "$R/ci" || die "cannot create $R/ci"
            { { cat "$notes"; printf '\n> 검증 요약(CI_SUMMARY.txt)은 통과가 아닙니다: %s. 유지보수자가 --accept-summary로 받아들였습니다.\n' \
                "$result"; } > "$nf.tmp" && mv "$nf.tmp" "$nf"; } || die "cannot write $nf"
        fi
    fi
    git merge-base --is-ancestor "$commit" master || die "the build commit $commit is not on master"
    x git push origin master
    if [ "$DRY" = 1 ]; then
        echo "would run: [$ROOT] git ls-remote --tags origin refs/tags/v$v 'refs/tags/v$v^{}' (refuse a tag at another commit)"
        echo "would run: [$ROOT] $(q gh release create "v$v" -R "$GITHUB_REPO" --draft --target "$commit" \
            --title "v$v" --notes-file "$nf" "$ZIP" "$ZIP.sha256")"
        echo "would run: $(q curl -fsS -d "mazda-cmu-tune v$v 릴리즈 초안을 만들었습니다(게시 전): <URL>" "$NTFY_URL")"
        return 0
    fi
    rt=$(git ls-remote --tags origin "refs/tags/v$v" "refs/tags/v$v^{}") || die 'git ls-remote failed'
    at=$(printf '%s\n' "$rt" | awk '$2 ~ /\^\{\}$/ {p = $1} NR == 1 {f = $1} END {print (p != "" ? p : f)}')
    [ -z "$at" ] || [ "$at" = "$commit" ] || die "tag v$v on origin points at $at, not the build commit $commit"
    url=$(gh release create "v$v" -R "$GITHUB_REPO" --draft --target "$commit" --title "v$v" \
        --notes-file "$nf" "$ZIP" "$ZIP.sha256") || die 'gh release create failed'
    echo "draft: $url"
    curl -fsS -d "mazda-cmu-tune v$v 릴리즈 초안을 만들었습니다(게시 전): $url" "$NTFY_URL" >/dev/null ||
        echo 'release.sh: ntfy notification failed' >&2
}

# ----------------------------------------------------------------
[ $# -ge 1 ] || usage
c=$1; shift
case $c in
    check) [ $# -le 1 ] || usage; [ $# = 0 ] || case $1 in *.*.*.*) xyzn "$1" ;; *) xyz "$1" ;; esac
        load_conf; cmd_check "$@" ;;
    aadr) load_conf; cmd_aadr "$@" ;;
    pin) load_conf; cmd_pin "$@" ;;
    unified) [ $# = 1 ] || usage; xyz "$1"; load_conf; cmd_unified "$@" ;;
    test) [ $# = 1 ] || usage; xyzn "$1"; load_conf; cmd_unified "$@" ;;
    draft) load_conf; cmd_draft "$@" ;;
    -h | --help | help) usage 0 ;;
    *) usage ;;
esac
