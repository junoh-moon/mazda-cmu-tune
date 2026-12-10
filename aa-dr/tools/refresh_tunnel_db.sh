#!/bin/sh
# refresh_tunnel_db.sh: rebuild the AA DR tunnel database from the latest OSM extract.
#
#   aa-dr/tools/refresh_tunnel_db.sh [OUTPUT_DIR]      (default: aa-dr/private-data/osm)
#
# The owner's release rule: every release carries the OSM that is the latest at that
# time. This downloads the Geofabrik South Korea extract and the md5 file published
# beside it, verifies the download, rebuilds tunnels-v1.json.gz, tunnels-v1.bin and
# tunnels-v1.manifest.json with tools/osm_tunnels.py (today's manifest parameters:
# default road classes, simplify 2 m, max chain 30 km, .bin from BIN_MIN_LENGTH_M) and renames
# the three files into OUTPUT_DIR only after a complete build, so a failed run leaves
# the previous database untouched. When the output already holds all three files, the manifest's
# source.md5 equals the server's checksum, its bin.md5 equals the md5 of tunnels-v1.bin and its
# params.bin_min_length_m equals osm_tunnels.py BIN_MIN_LENGTH_M, nothing is built
# ("already current"). One summary line on stdout: old and new
# osm_timestamp, chain counts, .bin bytes and .bin md5. Every failure exits non-zero
# with the cause on stderr; release.sh stops the release on it (REL_TUNNEL_REFRESH=keep
# there releases with the existing database deliberately).
#
# The extract (~290 MB) is cached under ${XDG_CACHE_HOME:-$HOME/.cache}/mazda-aa-dr-osm/
# and reused while its md5 matches the server's checksum file; it is never
# redistributed. The database is ODbL-derived OSM data: git-ignored, never committed
# (aa-dr/tools/README_MAP_AID.md).
#
# Test/override knobs (environment):
#   REFRESH_TUNNEL_SOURCE   the .pbf source (http(s)://, file:// or a local path);
#                           its checksum file is read at <source>.md5
#   REFRESH_TUNNEL_BUILDER  the builder command prefix, called as
#                           $BUILDER <extract> --out <db> --bin <bin> (word-split)
#   REFRESH_TUNNEL_CACHE    the extract cache directory
# SC2086: REFRESH_TUNNEL_BUILDER is a command prefix split into words on purpose.
# shellcheck disable=SC2086
set -u

die() { echo "refresh_tunnel_db: $*" >&2; exit 1; }

HERE=$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd) || exit 1
REPO=$(CDPATH='' cd -- "$HERE/../.." && pwd) || exit 1
OUT_DIR=${1:-$REPO/aa-dr/private-data/osm}
SOURCE_URL=${REFRESH_TUNNEL_SOURCE:-https://download.geofabrik.de/asia/south-korea-latest.osm.pbf}
BUILDER=${REFRESH_TUNNEL_BUILDER:-python3\ $HERE/osm_tunnels.py}
CACHE=${REFRESH_TUNNEL_CACHE:-${XDG_CACHE_HOME:-$HOME/.cache}/mazda-aa-dr-osm}
PBF_NAME=${SOURCE_URL##*/}
PBF=$CACHE/$PBF_NAME
TMPDIR_BUILD=
trap '[ -n "${TMPDIR_BUILD:-}" ] && rm -rf "$TMPDIR_BUILD"; true' EXIT
trap 'exit 1' INT TERM

fetch() {  # fetch SOURCE DEST: an http(s)/file URL (curl, then wget, then python3) or a local path
    case $1 in
        http://* | https://* | file://*)
            if command -v curl >/dev/null 2>&1; then
                curl -fsSL --retry 3 --retry-delay 2 -A 'tunnel-db-refresh/1.0' -o "$2" "$1"
            elif command -v wget >/dev/null 2>&1; then
                wget -q -T 60 -O "$2" "$1"
            elif command -v python3 >/dev/null 2>&1; then
                # the gate pods have neither curl nor wget; python3 is always there
                python3 -c 'import sys, urllib.request as u
opener = u.build_opener()
opener.addheaders = [("User-Agent", "tunnel-db-refresh/1.0")]
with opener.open(sys.argv[1], timeout=60) as r, open(sys.argv[2], "wb") as f:
    while True:
        chunk = r.read(1 << 20)
        if not chunk:
            break
        f.write(chunk)' "$1" "$2"
            else
                echo "refresh_tunnel_db: none of curl, wget, python3 is installed" >&2
                return 1
            fi
            ;;
        *) command cp -- "$1" "$2" ;;
    esac
}

md5_of() { md5sum "$1" | cut -d' ' -f1 | tr 'A-Z' 'a-z'; }

db_fields() {  # db_fields MANIFEST: "osm_timestamp chains" on stdout, empty on any problem
    python3 -c 'import json, sys
try:
    m = json.load(open(sys.argv[1]))
    print(m["source"]["osm_timestamp"], m["counts"]["chains"])
except Exception:
    pass' "$1" 2>/dev/null
}

command -v md5sum >/dev/null 2>&1 || die 'md5sum is not installed'
command -v python3 >/dev/null 2>&1 || die 'python3 is not installed'

mkdir -p "$CACHE" || die "cannot create the cache directory $CACHE"

# 1. the server's current checksum (always fetched: it decides cache reuse)
SUMS_NEW=$CACHE/$PBF_NAME.md5.new
fetch "$SOURCE_URL.md5" "$SUMS_NEW" || die "cannot download the checksum file $SOURCE_URL.md5"
set -- $(head -n 1 "$SUMS_NEW")
[ $# -ge 1 ] || die "the checksum file $SOURCE_URL.md5 is empty"
remote_sum=$(printf '%s' "$1" | tr 'A-Z' 'a-z')
case $remote_sum in
    [0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f][0-9a-f]*) ;;
    *) die "the checksum file $SOURCE_URL.md5 does not start with an md5 hash: $(head -n 1 "$SUMS_NEW")" ;;
esac
mv "$SUMS_NEW" "$CACHE/$PBF_NAME.md5" || die "cannot record the checksum file in $CACHE"

# 2. the previous database, for the summary line
old=$(db_fields "$OUT_DIR/tunnels-v1.manifest.json")
if [ -n "$old" ]; then
    old_ts=${old%% *} ; old_chains=${old##* }
else
    old_ts='-'; old_chains='-'
fi
if [ -f "$OUT_DIR/tunnels-v1.bin" ]; then
    old_bytes=$(wc -c < "$OUT_DIR/tunnels-v1.bin" | tr -d ' '); old_md5=$(md5_of "$OUT_DIR/tunnels-v1.bin")
else
    old_bytes='-'; old_md5='-'
fi

# 3. all three files there, built from this very extract (manifest source.md5 = the server's
# checksum), the .bin the one the manifest records (bin.md5) and cut at today's length
# (params.bin_min_length_m = osm_tunnels.py BIN_MIN_LENGTH_M): nothing to build; the owner's recipe
# calls release.sh aadr several times per release
if [ -f "$OUT_DIR/tunnels-v1.json.gz" ] && [ -f "$OUT_DIR/tunnels-v1.bin" ] && [ -f "$OUT_DIR/tunnels-v1.manifest.json" ]; then
    have_sum=$(python3 -c 'import json, sys
try:
    print(json.load(open(sys.argv[1]))["source"]["md5"])
except Exception:
    pass' "$OUT_DIR/tunnels-v1.manifest.json" 2>/dev/null | tr 'A-Z' 'a-z')
    same_cut=$(python3 -c 'import json, sys
sys.path.insert(0, sys.argv[2])
import osm_tunnels
try:
    m = json.load(open(sys.argv[1]))
    cut = m["params"]["bin_min_length_m"]
    print(1 if float(cut) == osm_tunnels.BIN_MIN_LENGTH_M and m["bin"]["md5"] == sys.argv[3] else 0)
except Exception:
    print(0)' "$OUT_DIR/tunnels-v1.manifest.json" "$HERE" "$old_md5" 2>/dev/null)
    if [ -n "$have_sum" ] && [ "$have_sum" = "$remote_sum" ] && [ "$same_cut" = 1 ]; then
        echo "refresh_tunnel_db: already current (built from extract md5 $remote_sum):" \
             "osm_timestamp $old_ts -> $old_ts; chains $old_chains -> $old_chains;" \
             "bin bytes $old_bytes -> $old_bytes; bin md5 $old_md5 -> $old_md5"
        exit 0
    fi
fi

# 4. the real builder needs pyosmium (tools/README_MAP_AID.md); name it before any download, but only
# now: a database that is already current needs neither pyosmium nor the cached extract
if [ -z "${REFRESH_TUNNEL_BUILDER:-}" ] && ! python3 -c 'import osmium' 2>/dev/null; then
    die 'pyosmium is not installed for python3 (import osmium failed); install it with: pip install --user osmium'
fi

# 5. reuse the cached extract while its md5 matches, else download and verify
if [ -f "$PBF" ] && [ "$(md5_of "$PBF")" = "$remote_sum" ]; then
    echo "refresh_tunnel_db: cached extract is current: $PBF" >&2
else
    fetch "$SOURCE_URL" "$PBF.new" || die "cannot download $SOURCE_URL"
    got=$(md5_of "$PBF.new")
    [ "$got" = "$remote_sum" ] ||
        die "checksum mismatch for the downloaded extract: got $got, the server's checksum file says $remote_sum"
    mv "$PBF.new" "$PBF" || die "cannot move the downloaded extract into $CACHE"
fi

# 6. build in a temporary directory beside the output (same filesystem), check, rename
mkdir -p "$OUT_DIR" || die "cannot create $OUT_DIR"
TMPDIR_BUILD=$(mktemp -d "$OUT_DIR/.refresh-tunnel.XXXXXX") || die "cannot create a build directory under $OUT_DIR"
NICE=; ! command -v nice >/dev/null 2>&1 || NICE='nice -n 10'
$NICE $BUILDER "$PBF" --out "$TMPDIR_BUILD/tunnels-v1.json.gz" --bin "$TMPDIR_BUILD/tunnels-v1.bin" ||
    die "the database builder failed: $BUILDER (its output is above)"
for f in tunnels-v1.json.gz tunnels-v1.bin tunnels-v1.manifest.json; do
    [ -s "$TMPDIR_BUILD/$f" ] || die "the builder did not write $f"
done
new=$(db_fields "$TMPDIR_BUILD/tunnels-v1.manifest.json")
[ -n "$new" ] || die 'the builder wrote a manifest without source.osm_timestamp or counts.chains'
new_ts=${new%% *} ; new_chains=${new##* }
new_bytes=$(wc -c < "$TMPDIR_BUILD/tunnels-v1.bin" | tr -d ' ')
new_md5=$(md5_of "$TMPDIR_BUILD/tunnels-v1.bin")

# 7. rename into place; the manifest (the completeness marker) moves last
mv "$TMPDIR_BUILD/tunnels-v1.json.gz" "$OUT_DIR/tunnels-v1.json.gz" ||
    die "cannot move tunnels-v1.json.gz into $OUT_DIR"
mv "$TMPDIR_BUILD/tunnels-v1.bin" "$OUT_DIR/tunnels-v1.bin" ||
    die "cannot move tunnels-v1.bin into $OUT_DIR"
mv "$TMPDIR_BUILD/tunnels-v1.manifest.json" "$OUT_DIR/tunnels-v1.manifest.json" ||
    die "cannot move tunnels-v1.manifest.json into $OUT_DIR"

echo "refresh_tunnel_db: osm_timestamp $old_ts -> $new_ts; chains $old_chains -> $new_chains;" \
     "bin bytes $old_bytes -> $new_bytes; bin md5 $old_md5 -> $new_md5"
