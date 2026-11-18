#!/bin/sh
# Extra flash bytes beyond the four payload sizes already counted by menu 1.
# Allow active + sealed log, two snapshots and one atomic snapshot temporary,
# both launch logs, metadata, and simultaneous XML/candidate editor outputs.
HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
. "$HERE/common.sh"
sm=$(wc -c < "$ROOT/jci/sm/sm.conf") || exit 1
xml=$(wc -c < "$ROOT/jci/bds/BdsConfiguration.xml") || exit 1
echo $((2560*1024 + 3*65536 + 2*8192 + 65536 + 6*(sm+4096) + 2*(xml+1024)))
