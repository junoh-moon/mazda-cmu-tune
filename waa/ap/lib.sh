# POSIX sh, sourced by ap.sh. The caller holds the session lock when writing.
export LC_ALL=C
# Stock ash has a built-in search path but exports none: helpers started by
# "busybox timeout" (iw, iptables, hostapd_cli) need /usr/sbin (adv1 fable-b F4).
PATH=${PATH:+$PATH:}/sbin:/usr/sbin:/bin:/usr/bin
export PATH
umask 077
# The first address in the fixed /24 belongs to the AP. Keep the original
# address in the session journal so a later down can restore the right rules.
set_network() {
    case $1 in *[!0-9.]*|.*|*..*|*.) return 1;; esac
    ap_ip=$1
    prefix=${ap_ip%.*}
    subnet=$prefix.0/24
    old_ifs=$IFS
    IFS=.
    set -- $ap_ip
    IFS=$old_ifs
    [ "$#" = 4 ] && [ "$4" = 1 ] || return 1
    for octet do
        case $octet in 0|[1-9]|[1-9][0-9]|[1-9][0-9][0-9]) ;; *) return 1;; esac
        [ "$octet" -le 255 ] || return 1
    done
}
set_network "${WAA_AP_IP:-192.168.53.1}" || return 1

error() { printf 'waa-ap: %s\n' "$*" >&2; return 1; }

has_line() { awk -v line="$1" '$0==line {seen=1} END {exit !seen}' "${2:--}"; }

validate() {
    case $ssid in ''|*[![:print:]]*) error 'SSID must be printable ASCII'; return 1;; esac
    [ "${#ssid}" -le 32 ] || { error 'SSID exceeds 32 bytes'; return 1; }
    case $key in *[![:print:]]*) error 'passphrase must be printable ASCII'; return 1;; esac
    [ "${#key}" -ge 8 ] && [ "${#key}" -le 63 ] || { error 'passphrase requires 8 to 63 bytes'; return 1; }
    case $channel in 1|6|11) ;; *) error 'expected channel 1, 6 or 11'; return 1;; esac
    case $port in ''|0*|*[!0-9]*|36000|??????*) error 'invalid or stock-reserved receiver port'; return 1;; esac
    [ "$port" -ge 1024 ] && [ "$port" -le 65535 ] || { error 'receiver port outside 1024..65535'; return 1; }
}

# Lower the delay of the car's TCP ACKs to a dozing phone: it wakes for every
# beacon (DTIM 1, the stock NMS AP profiles of this unit use it with this
# hostapd and driver), and beacons and management frames go at OFDM rates
# instead of 1 Mbit/s (the driver's 2.4 GHz table has all eight). The stock
# hostapd 2.6 parses these three lines (qemu-user, 2026-11-22). Left out:
# beacon_int=50 (no stock profile uses it; it doubles the beacons the
# Bluetooth coexistence protects). The profile keeps U-APSD off.
# The fourth line is for the phone's uplink, its video: hostapd's WMM
# parameter element (always sent, wmm_enabled=1; it carries all four access
# classes, the other three keep hostapd 2.6's defaults) tells the phone a
# 3.008 ms transmit opportunity (94 x 32 us) for best-effort traffic instead
# of 0, one frame per channel access. It is the default of the video class.
# Only what the phone is told changes: the car's own queues are tx_queue_*.
# The stock hostapd reads the line and refuses a bad value (tests/hostapd_parse.py).
txop_be=94
tuned_config() {
    printf '%s\n' dtim_period=1 'supported_rates=60 90 120 180 240 360 480 540' 'basic_rates=60 120 240' \
        "wmm_ac_be_txop_limit=$txop_be"
}

# Plain pins the stock hostapd station-liveness defaults on both profiles.
# Tuned adds tuned_config's lines at the end.
write_configs() {
    case ${1:-} in tuned|plain) ;; *) return 1;; esac
    cat > "$s/hostapd.conf" <<CONFIG || return 1
interface=wlan0
driver=nl80211
ctrl_interface=$s/control
ssid=$ssid
hw_mode=g
channel=$channel
auth_algs=1
ignore_broadcast_ssid=0
ieee80211n=1
wmm_enabled=1
disassoc_low_ack=0
ap_max_inactivity=300
skip_inactivity_poll=0
ht_capab=[SHORT-GI-20]
wpa=2
wpa_key_mgmt=WPA-PSK
rsn_pairwise=CCMP
wpa_pairwise=CCMP
wpa_passphrase=$key
CONFIG
    [ "$1" = plain ] || tuned_config >> "$s/hostapd.conf" || return 1
    cat > "$s/dhcp.conf" <<CONFIG || return 1
interface wlan0
start $prefix.100
end $prefix.105
max_leases 6
option subnet 255.255.255.0
option lease 3600
lease_file $s/leases
pidfile $s/udhcpd.pid
CONFIG
    if daemon_dns; then printf 'option dns %s\n' "$ap_ip" >> "$s/dhcp.conf"; fi
}

# Drop exactly the lines on stdin from the file in force (the passphrase is no
# longer in memory); ssid= and wpa_passphrase= never match.
drop_config() {
    awk 'NR == FNR {drop[$0] = 1; next} !($0 in drop)' - "$s/hostapd.conf" > "$s/hostapd.plain" &&
        mv "$s/hostapd.plain" "$s/hostapd.conf"
}
# The plain file from the tuned one.
plain_config() { tuned_config | drop_config; }
tcp_rule() {
    iptables "$1" INPUT -i wlan0 -s "$subnet" -d "$ap_ip" -p tcp --dport "$port" -m state --state NEW -j ACCEPT
}
dhcp_rule() { iptables "$1" INPUT -p udp -i wlan0 --sport 68 --dport 67 -j ACCEPT; }

dns_udp_rule() { iptables "$1" INPUT -i wlan0 -s "$subnet" -d "$ap_ip" -p udp --dport 53 -j ACCEPT; }
dns_tcp_rule() { iptables "$1" INPUT -i wlan0 -s "$subnet" -d "$ap_ip" -p tcp --dport 53 -j ACCEPT; }
dot_rule() { iptables "$1" INPUT -i wlan0 -s "$subnet" -d "$ap_ip" -p tcp --dport 853 -j REJECT --reject-with tcp-reset; }

# The coordinator owns the responder across native and stock DHCP. Standalone
# ap.sh has no DNS listener. Old journals can still own any of these rules.
daemon_dns() { [ -n "${WAA_DHCP:-}" ] && [ -n "${WAA_GUARD:-}" ]; }

add_rule() {
    "${1}_rule" -C 2>/dev/null && return 0
    [ "$?" = 1 ] || { error "could not check $1 rule"; return 1; }
    : > "$s/$1.owned" && "${1}_rule" -A || { error "could not add $1 rule"; return 1; }
}

add_rules() {
    add_rule dhcp && add_rule tcp || return 1
    if daemon_dns; then
        for rule in dns_udp dns_tcp dot; do
            # Diagnostic setup must never veto wireless projection.
            add_rule "$rule" || printf 'waa-ap: dns_firewall unavailable=%s\n' "$rule" >&2
        done
    fi
}

remove_rules() {
    for rule in dot dns_tcp dns_udp tcp dhcp; do
        [ -f "$s/$rule.owned" ] || continue
        if "${rule}_rule" -C 2>/dev/null; then
            "${rule}_rule" -D || { error "could not remove $rule rule"; return 1; }
        elif [ "$?" != 1 ]; then
            error "could not check $rule during cleanup"; return 1
        fi
        if "${rule}_rule" -C 2>/dev/null; then
            error "$rule rule still present"; return 1
        elif [ "$?" != 1 ]; then error "cannot verify removal of $rule rule"; return 1
        fi
        rm "$s/$rule.owned" || return 1
    done
}
