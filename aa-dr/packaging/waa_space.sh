#!/bin/sh
# Extra flash bytes beyond the WAA_FILES payload sizes already counted by menu 1.
# Allow active + sealed log (2 x 2,328 KiB, waa/daemon/storage.c LOG_SEGMENT), two snapshots and one atomic snapshot temporary,
# both launch logs, metadata, and simultaneous XML/candidate editor outputs,
# and the daemon's kept stock log segments (32 MiB, one 256 KiB copy in flight).
# Segments already kept (waa/daemon/snapshot.c kept_scan: final names only)
# occupy flash now and count toward those 32 MiB; summed in awk, which does
# not wrap at 32 bits.
HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
. "$HERE/common.sh"
sm=$(wc -c < "$ROOT/jci/sm/sm.conf") || exit 1
xml=$(wc -c < "$ROOT/jci/bds/BdsConfiguration.xml") || exit 1
kept=$(for file in "$ROOT"/data_persist/waa/oem/[0-9][0-9][0-9][0-9][0-9][0-9].*.log_*.tar.gz; do
    [ -f "$file" ] && [ ! -L "$file" ] && wc -c < "$file"
done | awk '{s += $1} END {if (s > 33554432) s = 33554432; printf "%d\n", s}') || exit 1
echo $((4656*1024 + 3*65536 + 2*8192 + 65536 + 6*(sm+4096) + 2*(xml+1024) + 32*1024*1024 - kept + 256*1024))
