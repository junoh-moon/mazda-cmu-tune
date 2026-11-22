#!/bin/sh
# adv1 C9 (fable-b F4): run by the stock ash with NO environment. Helpers
# started through "busybox timeout" must still resolve /usr/sbin commands.
. /tmp/ap/lib.sh || exit 1
for c in "iw --version" "iptables -V" "hostapd_cli -v"; do
    set -- $c
    busybox timeout -t 2 -s KILL "$@" >/dev/null 2>&1
    rc=$?
    [ "$rc" != 127 ] || { echo "FAIL $1 not found (rc=127), PATH=${PATH-unset}"; exit 1; }
done
# The route line of ap.sh is iproute2 syntax: the car's /bin/ip (-> /sbin/ip.iproute2), not
# BusyBox's own ip applet, must be what "busybox timeout" runs.
case $(busybox timeout -t 2 -s KILL ip -V 2>&1) in
    *iproute2-ss120105*) ;;
    *) echo "FAIL busybox timeout ip is not the stock iproute2"; exit 1;;
esac
echo 'PASS stock ash resolves helpers with an empty environment'
