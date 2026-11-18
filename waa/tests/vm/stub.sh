#!/bin/sh
# VM stand-in for ONE hardware-bound service (named in $1): create its ready flag ($2, if any) and stay alive.
# It answers nothing; every service that talks to the real one sees it absent.
[ -n "$2" ] && { mkdir -p "$(dirname "$2")"; : > "$2"; }
exec sleep 1000000
