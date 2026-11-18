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
(set_network 127.0.0.1 && write_configs &&
    has_line 'start 127.0.0.100' "$s/dhcp.conf" && has_line 'end 127.0.0.105' "$s/dhcp.conf")
write_configs
has_line "ssid=$ssid" "$s/hostapd.conf"
has_line "wpa_passphrase=$key" "$s/hostapd.conf"
for line in wpa=2 rsn_pairwise=CCMP wpa_pairwise=CCMP wpa_key_mgmt=WPA-PSK channel=6; do has_line "$line" "$s/hostapd.conf"; done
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
echo 'PASS configuration, validation, firewall ownership and idempotence'
