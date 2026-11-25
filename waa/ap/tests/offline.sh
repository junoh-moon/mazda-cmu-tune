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
if grep -E '^(opt|option) (router|dns)' "$s/dhcp.conf"; then exit 1; fi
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
    case $action in
        -C) has_line "$*" "$s/rules";;
        -A) echo "$*" >> "$s/rules";;
        -D) awk -v rule="$*" '$0 != rule' "$s/rules" > "$s/next"; mv "$s/next" "$s/rules";;
        *) return 2;;
    esac
}
for existing in neither dhcp tcp both; do
    echo 'INPUT -i lo -j ACCEPT' > "$s/rules"
    case $existing in dhcp|both) dhcp_rule -A;; esac
    case $existing in tcp|both) tcp_rule -A;; esac
    cp "$s/rules" "$s/before"
    add_rules; add_rules
    tcp_rule -C; dhcp_rule -C
    [ "$(wc -l < "$s/rules")" -eq 3 ]
    remove_rules; remove_rules
    cmp "$s/before" "$s/rules"
done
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
# ap.sh's scan and regulatory summaries (radio_scan, radio_reg), on the shell
# and awk running this file: the car's BusyBox 1.19.2 under run.sh's ARM pass.
# Input is what the car's /usr/sbin/iw (0.9.21) prints. iw-scan.txt and bss()
# below follow its format strings (strings of the stock binary, its scan.c and
# util.c of that release): "BSS %s (on %s)", "\tfreq: %d", "\tsignal: %d.%.2d dBm",
# "\tDS Parameter set: channel %d", "\tHT operation:" then "\t\t * primary channel: %d",
# the SSID printed as received (printable bytes as they are, spaces included),
# vendor data as hex. The rows may carry counts and signals only.
fns=$(awk '/^(scan_summary|reg_summary)\(\) \{$/{p=1} p{print} p && /^}$/{p=0}' "$here/ap.sh")
[ "$(printf '%s\n' "$fns" | grep -c -e '^scan_summary() {$' -e '^reg_summary() {$')" = 2 ] ||
    { echo "FAIL ap.sh has no scan_summary/reg_summary"; exit 1; }
eval "$fns"
check() {
    [ "$got" = "$1" ] || { echo "FAIL $2: got '$got' want '$1'"; exit 1; }
}
# One access point as iw prints it, the lines the summary reads and some it must skip.
bss() { # $1 BSSID $2 freq $3 dBm $4 SSID [$5 DS channel] [$6 HT primary channel]
    printf 'BSS %s (on wlan0)\n\tfreq: %s\n\tsignal: %s.00 dBm\n\tlast seen: 10 ms ago\n\tSSID: %s\n' "$1" "$2" "$3" "$4"
    [ -z "${5:-}" ] || printf '\tDS Parameter set: channel %s\n' "$5"
    [ -z "${6:-}" ] || printf '\tHT operation:\n\t\t * primary channel: %s\n\t\t * secondary channel offset: no secondary\n' "$6"
    printf '\tVendor specific: OUI 00:50:f2, data: 02 01 01 84 00 \n'
}
# Nine neighbours around 1-13: four on 6 (one heard on 2432, one whose SSID
# looks like an HT line), 1 by its DS element, 11 by its HT element only, 3 by
# frequency only, 9 and 13. Score in dB (1/6/11): -56/-48/-67; 1 and 11 are
# both 6 dB or more below 6, 11 lowest.
got=$(scan_summary < "$here/tests/iw-scan.txt")
check 'n=9 aps=1,0,1,0,0,4,0,0,1,0,1,0,1 top=-62,-,-55,-,-,-48,-,-,-66,-,-75,-,-85 score=-56/-48/-67 would=11' 'scan, the fixture'
case $got in *FIXTURE*|*0a:1b*|*freq:*|*primary*|*00:50*) echo "FAIL identifying text in $got"; exit 1;; esac
# Less than 6 dB better on 1 (4) and 11 (3): 6 stays.
got=$({ bss 02:00:00:00:00:01 2437 -60 'six'; bss 02:00:00:00:00:02 2412 -64 one 1; bss 02:00:00:00:00:03 2462 -63 eleven 11 11; } | scan_summary)
check 'n=3 aps=1,0,0,0,0,1,0,0,0,0,1,0,0 top=-64,-,-,-,-,-60,-,-,-,-,-63,-,- score=-64/-60/-63 would=6' 'scan, 6 kept'
# 7 dB better on 1: 1.
got=$({ bss 02:00:00:00:00:01 2437 -60 'six'; bss 02:00:00:00:00:02 2412 -67 one 1; bss 02:00:00:00:00:03 2462 -63 eleven 11 11; } | scan_summary)
check 'n=3 aps=1,0,0,0,0,1,0,0,0,0,1,0,0 top=-67,-,-,-,-,-60,-,-,-,-,-63,-,- score=-67/-60/-63 would=1' 'scan, 1 clearly emptier'
# Nobody within four channels of 1: empty beats any signal.
got=$({ bss 02:00:00:00:00:01 2437 -70 'six' 6; bss 02:00:00:00:00:03 2462 -80 eleven 11; } | scan_summary)
check 'n=2 aps=0,0,0,0,0,1,0,0,0,0,1,0,0 top=-,-,-,-,-,-70,-,-,-,-,-80,-,- score=-/-70/-80 would=1' 'scan, 1 empty'
# Only outside 1-13 (5 GHz, 14): counted, no channel, 6 stays.
got=$({ bss 02:00:00:00:00:01 5180 -50 five; bss 02:00:00:00:00:02 2484 -60 fourteen; } | scan_summary)
check 'n=2 aps=0,0,0,0,0,0,0,0,0,0,0,0,0 top=-,-,-,-,-,-,-,-,-,-,-,-,- score=-/-/- would=6' 'scan, nothing in 1-13'
# The channel is the HT primary, else DS, else the frequency: a beacon heard
# on 2412 from an AP on 6; one on 2437 whose HT says 4; one known by frequency only (7).
got=$({ bss 02:00:00:00:00:01 2412 -50 a 6; bss 02:00:00:00:00:02 2437 -60 b 5 4; bss 02:00:00:00:00:03 2442 -70 c; } | scan_summary)
check 'n=3 aps=0,0,0,1,0,1,1,0,0,0,0,0,0 top=-,-,-,-60,-,-50,-70,-,-,-,-,-,- score=-64/-50/-77 would=11' 'scan, channel source'
got=$(printf '' | scan_summary); check empty 'scan, no output'
got=$(printf 'scan aborted!\n' | scan_summary); check aborted 'scan, aborted'
# Regulatory: the stock world table; Korea's (12 and 13 usable); 12 disabled; failures.
reg00=$(printf 'country 00:\n\t(2402 - 2472 @ 40), (6, 20)\n\t(2457 - 2482 @ 20), (6, 20), PASSIVE-SCAN, NO-IBSS\n')
phy() { # $1 channel 12's text, $2 channel 13's
    printf 'Wiphy phy0\n\tBand 1:\n\t\tFrequencies:\n\t\t\t* 2462 MHz [11] (20.0 dBm)\n\t\t\t* 2467 MHz [12] %s\n\t\t\t* 2472 MHz [13] %s\n' "$1" "$2"
}
got=$(printf '%s\n@phy\n%s\n' "$reg00" "$(phy '(20.0 dBm) (passive scanning, no IBSS)' '(20.0 dBm) (passive scanning, no IBSS)')" | reg_summary)
check 'alpha2=00 ch12=passive+noibss ch13=passive+noibss' 'reg, world'
got=$(printf 'country KR:\n\t(2402 - 2482 @ 40), (N/A, 20)\n@phy\n%s\n' "$(phy '(20.0 dBm)' '(20.0 dBm) (radar detection)')" | reg_summary)
check 'alpha2=KR ch12=on ch13=radar' 'reg, Korea'
got=$(printf '@reg n/a\n@phy\n%s\n' "$(phy '(disabled)' '(20.0 dBm) (no IBSS)')" | reg_summary)
check 'alpha2=n/a ch12=disabled ch13=noibss' 'reg, reg get failed'
got=$(printf '%s\n@phy\n@phy n/a\n' "$reg00" | reg_summary)
check 'alpha2=00 ch12=n/a ch13=n/a' 'reg, phy failed'
got=$(printf 'country 0:\n@phy\nWiphy phy0\n' | reg_summary)
check 'alpha2=- ch12=- ch13=-' 'reg, nothing recognised'
# radio_reg itself (adv14c A2): a query cut off without its final newline that then fails must
# not join the failure line or the separator to that text (an earlier country value or channel
# flags would then pass as valid). ap.sh's own radio_reg, with iw, the clock and the row stubbed.
eval "$(awk '/^radio_reg\(\) \{$/{p=1} p{print} p && /^}$/{p=0}' "$here/ap.sh")"
command -v radio_reg >/dev/null || { echo "FAIL ap.sh has no radio_reg"; exit 1; }
now() { now_ms=7; }
log() { got=$*; }
iw() {
    case $1/$iwcut in
        reg/reg) printf 'country KR:\n\t(2402 - 2482 @ 40), (N/A, 20)\n\t(2457'; return 1;;
        reg/*) printf 'country KR:\n\t(2402 - 2482 @ 40), (N/A, 20)\n';;
        phy/phy) printf 'Wiphy phy0\n\t\tFrequencies:\n\t\t\t* 2467 MHz [12] (20.0 dBm)\n\t\t\t* 2472 MHz [13] (20.0 dBm)\n\t\t\t* 24'; return 1;;
        phy/*) phy '(20.0 dBm)' '(20.0 dBm) (radar detection)';;
    esac
}
iwcut=none; radio_reg; check 'radio_reg alpha2=KR ch12=on ch13=radar ms=0' 'radio_reg, complete'
iwcut=reg; radio_reg; check 'radio_reg alpha2=n/a ch12=on ch13=radar ms=0' 'radio_reg, reg get cut and failed'
iwcut=phy; radio_reg; check 'radio_reg alpha2=KR ch12=n/a ch13=n/a ms=0' 'radio_reg, phy cut and failed'
unset -f iw now log
echo "PASS ap.sh scan_summary and reg_summary on stock iw text"
# No whole-system sync in ap.sh: the try mark is flushed alone (dd conv=fsync;
# BusyBox 1.19.2 dd fsyncs once it has written, so the mark carries one byte).
if grep -nE '(^|[;&|{(]|then|do|else)[[:space:]]*sync([[:space:];)]|$)' "$here/ap.sh"; then
    echo "FAIL ap.sh calls sync"; exit 1
fi
grep -q 'conv=fsync' "$here/ap.sh" || { echo "FAIL ap.sh does not flush the try mark"; exit 1; }
echo "PASS ap.sh flushes only its own mark"
