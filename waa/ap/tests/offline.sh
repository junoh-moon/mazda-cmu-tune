#!/bin/sh
# Invoke from a host shell or with the private ARM BusyBox ash.
set -eu
here=$(cd "$(dirname "$0")/.." && pwd)
[ -r "$here/lib.sh" ] || { echo "FAIL missing AP configuration and rule implementation"; exit 1; }
. "$here/lib.sh"
s=$(mktemp -d)
trap 'rm -rf "$s"' EXIT
ssid='AA #1'
key='some $ecret = #1'
channel=6
port=5288
validate
for addr in '127.0.0.2' '127..0.1' '192.168.053.1' '256.0.0.1' '1.2.3.4.1'; do
    if (set_network "$addr"); then exit 1; fi
done
(set_network 127.0.0.1 && write_configs plain &&
    has_line 'start 127.0.0.100' "$s/dhcp.conf" && has_line 'end 127.0.0.105' "$s/dhcp.conf")
if (write_configs); then exit 1; fi
if (write_configs other); then exit 1; fi
# "plain" is the car configuration (c69c81f) with the three stock hostapd
# liveness defaults spelled out. "tuned" is it plus four lines.
printf '%s\n' interface=wlan0 driver=nl80211 "ctrl_interface=$s/control" "ssid=$ssid" hw_mode=g channel=6 \
    auth_algs=1 ignore_broadcast_ssid=0 ieee80211n=1 wmm_enabled=1 disassoc_low_ack=0 ap_max_inactivity=300 \
    skip_inactivity_poll=0 'ht_capab=[SHORT-GI-20]' wpa=2 \
    wpa_key_mgmt=WPA-PSK rsn_pairwise=CCMP wpa_pairwise=CCMP "wpa_passphrase=$key" > "$s/plain.expected"
{ cat "$s/plain.expected"
  printf '%s\n' dtim_period=1 'supported_rates=60 90 120 180 240 360 480 540' 'basic_rates=60 120 240' \
      wmm_ac_be_txop_limit=94
} > "$s/tuned.expected"
write_configs plain
cmp "$s/plain.expected" "$s/hostapd.conf"
write_configs tuned
cmp "$s/tuned.expected" "$s/hostapd.conf"
# The fallback turns the tuned file back into the plain one, byte for byte.
plain_config
cmp "$s/plain.expected" "$s/hostapd.conf"
[ "$(stat -c %a "$s/hostapd.conf")" = 600 ]
plain_config
cmp "$s/plain.expected" "$s/hostapd.conf"
has_line 'interface wlan0' "$s/dhcp.conf"
# A standalone ap.sh has no daemon to answer DNS. The supervised stock
# fallback has the coordinator's responder even when its DHCP child exits.
if has_line "option dns $ap_ip" "$s/dhcp.conf"; then echo 'FAIL standalone advertises a missing DNS responder'; exit 1; fi
WAA_DHCP=/fixture/waa-daemon WAA_GUARD=/fixture/waa-daemon
write_configs plain
has_line "option dns $ap_ip" "$s/dhcp.conf" || { echo 'FAIL DHCP must offer the AP as DNS'; exit 1; }
if grep -E '^(opt|option) router' "$s/dhcp.conf"; then exit 1; fi
for channel in 0 12 '6=1'; do if (validate); then exit 1; fi; done
channel=11
for port in 0 36000 65536 -1 05288; do if (validate); then exit 1; fi; done
port=5288
for key in short 'abcdefgh
wpa=0'; do if (validate); then exit 1; fi; done
key=12345678
for ssid in '' 'bad
ssid' 'abcdefghijklmnopqrstuvwxyz1234567'; do if (validate); then exit 1; fi; done
# Record complete rules including matches, in insertion order.
iptables() {
    action=$1; shift
    case "$action ${fail_dot:-no} $*" in "-A yes "*"--dport 853 "*) return 1;; esac
    case $action in
        -C) has_line "$*" "$s/rules";;
        -A) echo "$*" >> "$s/rules";;
        -D) awk -v rule="$*" '$0 != rule' "$s/rules" > "$s/next"; mv "$s/next" "$s/rules";;
        *) return 2;;
    esac
}
for existing in neither dhcp tcp both diagnostics; do
    echo 'INPUT -i lo -j ACCEPT' > "$s/rules"
    case $existing in dhcp|both) dhcp_rule -A;; esac
    case $existing in tcp|both) tcp_rule -A;; esac
    if [ "$existing" = diagnostics ]; then
        echo "INPUT -i wlan0 -s $subnet -d $ap_ip -p tcp --dport 853 -j REJECT --reject-with tcp-reset" >> "$s/rules"
    fi
    cp "$s/rules" "$s/before"
    add_rules; add_rules
    tcp_rule -C; dhcp_rule -C
    for proto in udp tcp; do
        has_line "INPUT -i wlan0 -s $subnet -d $ap_ip -p $proto --dport 53 -j ACCEPT" "$s/rules"
    done
    has_line "INPUT -i wlan0 -s $subnet -d $ap_ip -p tcp --dport 853 -j REJECT --reject-with tcp-reset" "$s/rules"
    [ "$(wc -l < "$s/rules")" -eq 6 ]
    remove_rules; remove_rules
    cmp "$s/before" "$s/rules"
done
fail_dot=yes
add_rules
tcp_rule -C; dhcp_rule -C
remove_rules
echo 'PASS configuration (plain, tuned, fallback), validation, firewall ownership and idempotence'
# ap.sh's clock and station count (teardown only; ap.sh cannot be sourced): its own
# definitions, with /proc/uptime replaced by a file of the kernel's format (%lu.%02lu %lu.%02lu).
fns=$(awk '/^(now|uptime_ms|count_stations)\(\) /{p=1} p{print} p && /(^}|; })$/{p=0}' "$here/ap.sh")
[ "$(printf '%s\n' "$fns" | grep -c -e '^now() ' -e '^uptime_ms() ' -e '^count_stations() ')" = 3 ]
eval "$(printf '%s\n' "$fns" | sed "s|/proc/uptime|$s/uptime|")"
for c in '0.00 0.00=0' '0.08 0.10=80' '1.00 1.99=1000' '9.99 1.00=9990' '37.08 70.00=37080' \
    '123.45 6.00=123450' '4567.29 9.00=4567290' '86399.99 1.00=86399990' '2147483.64 1.00=2147483640'; do
    printf '%s\n' "${c%=*}" > "$s/uptime"
    [ "$(uptime_ms)" = "${c#*=}" ] || { echo "FAIL uptime_ms $c: $(uptime_ms)"; exit 1; }
    printf '%s' "${c%=*}" > "$s/uptime"   # no final newline
    [ "$(uptime_ms)" = "${c#*=}" ] || { echo "FAIL uptime_ms $c (no newline): $(uptime_ms)"; exit 1; }
    # now: the same value in $now_ms, and the kernel's text in $now_up, from one read
    now && [ "$now_ms" = "${c#*=}" ] && [ "$now_up" = "${c%% *}" ] ||
        { echo "FAIL now $c: $now_up $now_ms"; exit 1; }
done
printf 'garbage\n' > "$s/uptime"
! now && [ -z "$now_up$now_ms" ] || { echo "FAIL now on a bad file: $now_up $now_ms"; exit 1; }
stations() { [ "$listed" != fail ] || return 1; for a in $listed; do echo "$a"; done; }
for c in '=0' '7a:11:22:33:44:55=1' '7a:11:22:33:44:55 02:00:00:00:00:01=2' \
    '7a:11:22:33:44:55 02:00:00:00:00:01 02:00:00:00:00:02=3' 'fail=unknown'; do
    listed=${c%=*}
    [ "$(count_stations)" = "${c#*=}" ] || { echo "FAIL count_stations $c: $(count_stations)"; exit 1; }
done
echo "PASS ap.sh now, uptime_ms and count_stations on fixed inputs"
# No whole-system sync in ap.sh: the try mark is flushed alone (dd conv=fsync;
# BusyBox 1.19.2 dd fsyncs once it has written, so the mark carries one byte).
if grep -nE '(^|[;&|{(]|then|do|else)[[:space:]]*sync([[:space:];)]|$)' "$here/ap.sh"; then
    echo "FAIL ap.sh calls sync"; exit 1
fi
grep -q 'conv=fsync' "$here/ap.sh" || { echo "FAIL ap.sh does not flush the try mark"; exit 1; }
echo "PASS ap.sh flushes only its own mark"

# Failure evidence uses the car's awk in the stock-shell leg of this fixture.
eval "$(sed -n '/^start_evidence() {/,/^}/p; /^mode_query() {/,/^}/p' "$here/ap.sh")"
radio_evidence() { :; }
log() { echo "$*"; }
dmesg() { printf '%s\n' 'wlcore: ERROR ELP wakeup timeout! private' \
    'wl12xx: ERROR Tx stuck (in FW) for 5000 ms. Starting recovery' \
    'wlcore: WARNING private' 'wlcore: firmware booted (private)' \
    'wlcore: ERROR command complete timeout private'; }
start_evidence > "$s/errors"
for label in 'ELP wakeup timeout' 'Tx stuck' 'WARNING' 'firmware booted' 'command complete timeout'; do
    grep -Fq "$label" "$s/errors" || { echo "FAIL missing driver label $label"; exit 1; }
done
if grep -q private "$s/errors"; then exit 1; fi
service_call() { echo private; return 19; }
mode_query || [ "$?" = 2 ]
[ "$mode_diag" = "unavailable rc=19" ] || { echo "FAIL mode query: $mode_diag"; exit 1; }
echo "PASS driver failure labels and mode query status"
