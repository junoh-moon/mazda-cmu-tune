# Map-aided tunnel counterfactual (host tools)

Record-only evidence for the map-aided tunnel heading idea
(`validation/MAP_AID_EVALUATOR_2026-10-14.md`) and the database of the BETA
tunnel centreline steering (`validation/TUNNEL_MAP_STEER_2026-11-14.md`).
Nothing here runs on the CMU; the `.bin` this document describes is data,
not code.

## 1. Tunnel database (`tools/osm_tunnels.py`)

The database is an ODbL derived database of OpenStreetMap data. It is not
committed: it goes to the git-ignored `private-data/osm/` and is rebuilt on
demand.

```sh
python3 -m venv /tmp/osm-venv
/tmp/osm-venv/bin/pip install osmium          # pyosmium 4.x (tested 4.3.1)
curl -LO https://download.geofabrik.de/asia/south-korea-latest.osm.pbf
/tmp/osm-venv/bin/python tools/osm_tunnels.py south-korea-latest.osm.pbf
# -> private-data/osm/tunnels-v1.json.gz, tunnels-v1.manifest.json
#    and tunnels-v1.bin (compact on-device database)
python3 tools/osm_tunnels.py --from-db private-data/osm/tunnels-v1.json.gz --bin /tmp/x/tunnels-v1.bin
# -> only the .bin, from an existing database (no extract needed)
```

The `.bin` is the little-endian `MX5TUN02` v2 format (int32 1e-7 degree points; v1 float files are rejected) described in
`src/navigation/tunnel_map.h`. `--bin PATH` places it elsewhere, `--no-bin`
skips it. `--min-length-m` (default 300 since 2026-12-10, 500 before;
`validation/TUNNEL_MAP_SHORT_2026-12-10.md`) leaves out chains the device
matcher never uses (`TUNNEL_MAP_MIN_LENGTH_M`). When the deployed `.bin` (the
one beside the database, also via `--from-db` without `--bin`) is written, the
manifest records its cut as `params.bin_min_length_m` and its md5 as
`bin.md5`; a `.bin` written elsewhere with `--bin` leaves both out, so an
experimental file never vouches for the deployed one. Reading an extract with
`--bin` elsewhere (or `--no-bin`) needs an `--out` with no `.bin` beside it:
the generator refuses to rewrite the database and manifest of a deployed set. The `.bin` is not committed; it is
generated for a release bundle, where the worker loads `tunnels-v1.bin` from
the package root once at start (`src/runtime/tunnel_map_switch.h`: the owner
marker `tunnelmap-off` skips it; a missing or invalid file means no map and
the ordinary BETA DR). Record its md5 in the release record; apart from
`bin` and `params.bin_min_length_m` the manifest describes the `json.gz`. The evaluator reads the `json.gz`, the CMU only
the `.bin`: a rebuilt database replaces both together.

### Release refresh (`tools/refresh_tunnel_db.sh`)

The release rule is "at every release, use the OSM that is the latest at that
time": `release.sh aadr` runs `tools/refresh_tunnel_db.sh "$TUNNEL_DB_DIR"`
before anything reads the database. One command, no arguments needed; it
downloads the extract and the `.md5` Geofabrik publishes beside it, verifies
the checksum, rebuilds the three files with today's manifest parameters and
renames them into place only after a complete build (a failed run leaves the
previous database; release.sh stops and names the cause). It prints one
summary line: old and new `osm_timestamp`, chain counts, `.bin` bytes and
md5. `REL_TUNNEL_REFRESH=keep` in release.sh is the one deliberate override
(the gate summary then says NOT REFRESHED with the database's
`osm_timestamp`). A database whose manifest records another
`params.bin_min_length_m` than `osm_tunnels.py` `BIN_MIN_LENGTH_M` (or none, as
every database before 2026-12-10), or whose `bin.md5` is not the md5 of the
`tunnels-v1.bin` beside it, is rebuilt even from the same extract. After the
refresh, and also with `REL_TUNNEL_REFRESH=keep`, release.sh checks the copy
in the gate run folder (the shared files may change while `RELEASE_WAIT=1`
waits for the lock) and stops unless the `.bin` it packages has the recorded md5 and a recorded cut equal to
`tunnel_map.h` `TUNNEL_MAP_MIN_LENGTH_M` of the commit it builds. The extract is cached under
`${XDG_CACHE_HOME:-$HOME/.cache}/mazda-aa-dr-osm/` and reused while its md5
matches the server's checksum file; it is never redistributed. The shipped
manifest's `source.osm_timestamp` says which data a release carries. The
refresh is a build step, not verification: no test reads the refreshed files
(see the private regression below for its fixed input). Repeated calls on
the same day do not rebuild: when the three files exist and the manifest's
`source.md5` equals the server's checksum, the script prints the summary with
old = new and "already current". A release that crosses Geofabrik's daily
republish rebuilds once more, so the later gate ZIPs carry a newer database
than the pinned ZIP. pyosmium is needed only where the refresh actually builds
(not when the database is already current, nor for `release.sh check` and `unified`); the builder runs under
`nice -n 10`.

Legal: the `json.gz`, the manifest and the `.bin` are an ODbL 1.0 derived
database of OpenStreetMap data. Any distribution must carry the ODbL notice
("Contains information from OpenStreetMap, (c) OpenStreetMap contributors"),
point to the machine-readable provenance, and declare the derived-database
status of the `.bin` (attribution string in `tunnels-v1.manifest.json`).
The `.osm.pbf` source itself is not redistributed.

Two streaming passes (tunnel ways, then only their nodes): about 3 minutes
and under 100 MB RSS for the 2026-10-13 extract (276 MB). Do not replace the
node pass by `osmium.filter.IdFilter`: its id bitmap needs about 1.5 GB.
The manifest records the source file name, OSM timestamp, md5, counts and the
ODbL attribution. Refresh it about once a year (tunnel ways change; a missing
tunnel only means "no match") — a release does it by itself through
`tools/refresh_tunnel_db.sh` (above).

## 2. Evaluator (`tools/map_aid_eval.py`, standard library only)

```sh
python3 tools/map_aid_eval.py --db private-data/osm/tunnels-v1.json.gz \
    mx5dr-logs-*.tar            # or the uploaded .zip, a directory, JSONL
python3 tools/analyze_logs.py --map-db private-data/osm/tunnels-v1.json.gz mx5dr-logs-*.tar
```

Archives are read in memory (no extraction); overlapping exports are
deduplicated per boot. The default text and `--json` outputs contain no
coordinates, tunnel names or OSM ids (episodes are `<boot>@<return time>`);
`--private` prints those to the terminal only. Never paste `--private`
output into the repository or a public place.

The report also carries the yaw-mismatch release counterfactual (TANG, TANG15)
and its scan (`validation/MAP_AID_YAW_RELEASE_2026-11-12.md`): the pre-registered
rule was not met on the drives up to 2026-11-12.

Replay with the device map: `build/replay_beta --trip DIR --real-only --map
tunnels-v1.bin --report r.json` adds `real_outage_list` (per recorded
outage: duration, return jump, cross-track, lock, release, chain length and
the sensor-only jump); without `--map` it is the ordinary BETA DR.

Tests: `tests/tools/test_map_aid.py` (synthetic fixtures; the pyosmium
fixture test is skipped without pyosmium) and
`tests/tools/test_refresh_tunnel_db.py` (the release refresh script, on
local fixtures). Private regression:
`MX5DR_MAP_AID_LOGS=private-data/vehicle-logs
MX5DR_MAP_AID_DB=private-data/osm/tunnels-v1-2026-10-13.json.gz make test-tools`.
The regression's numbers are the two 2026-10-14 studies, so it reads a kept
copy of the October database, not the refreshed one: a release refresh
replaces `tunnels-v1.json.gz` in place and leaves
`tunnels-v1-2026-10-13.json.gz` untouched.
