#!/bin/sh
# V3 (runs INSIDE the VM, one shell session, output to $1): waa/ap/ap.sh non-radio parts against the real
# stock iptables 1.4.12.2 / BusyBox 1.19.2 / kernel netfilter / D-Bus / BLM NMS of the image.
# Steps: stock firewall as at boot (jci-fw.sh start, the start_network.sh UCP path) -> save ruleset ->
# ap.sh's own rule add/remove (lib.sh add_rules/remove_rules, as `up`/`down` call them) x3 -> compare ->
# `ap.sh up` without wlan0 (must refuse, leave no rules/addresses/daemons) -> same with eth0 renamed
# wlan0 (present but not a radio) -> `ap.sh down`, `ap.sh status` -> compare again.
out=$1
exec > "$out" 2>&1
ap=/waa/ap
echo "== env"; date -u; iptables --version; busybox | head -1; uname -a
echo "== services"; timeout -t 15 /jci/sm/smctl -g 2>&1 | grep -E 'NMS|nms|start_wifi|start_network|stage_wifi'
echo "== markers"; ls -la /var/run/start_wifi_ready /var/run/start_network_ready /tmp/blmnms_bootjdg 2>&1
echo "== firewall source"
iptables -S | head -3
if ! iptables -S | grep -q -- '-P INPUT DROP'; then
    echo "stock firewall not active yet; running /jci/scripts/jci-fw.sh start (start_network.sh UCP path)"
    /jci/scripts/jci-fw.sh start
fi
iptables-save | grep -v '^#' > /tmp/v3.stock
echo "== stock rules ($(wc -l < /tmp/v3.stock) lines, md5 $(md5sum < /tmp/v3.stock | cut -c1-32))"
cat /tmp/v3.stock
echo "== rule add/remove via lib.sh x3"
s=/tmp/v3-run; mkdir -p "$s"; chmod 700 "$s"
port=5288
. $ap/lib.sh
for i in 1 2 3; do
    add_rules; echo "add rc=$?"
    iptables-save | grep -v '^#' > /tmp/v3.up$i
    diff /tmp/v3.stock /tmp/v3.up$i | sed 's/^/  up-diff /'
    remove_rules; echo "remove rc=$?"
    iptables-save | grep -v '^#' > /tmp/v3.down$i
    if cmp -s /tmp/v3.stock /tmp/v3.down$i; then echo "cycle $i: ruleset byte-identical after remove"; else
        echo "cycle $i: RULESET DIFFERS"; diff /tmp/v3.stock /tmp/v3.down$i; fi
    ls "$s"
done
echo "== stock DHCP rule already present -> must be borrowed, not owned/removed"
iptables -C INPUT -p udp -i wlan0 --sport 68 --dport 67 -j ACCEPT; echo "stock dhcp rule present rc=$?"
echo "== ap.sh up without wlan0"
ls /sys/class/net
printf 'WAA-VM-TEST\npassphrase-123\n' > /tmp/v3.cred; chmod 600 /tmp/v3.cred
mkdir -p /tmp/v3-var
WAA_VAR_RUN=/tmp/v3-var timeout -t 120 sh $ap/ap.sh up 6 5288 < /tmp/v3.cred; echo "up rc=$?"
WAA_VAR_RUN=/tmp/v3-var sh $ap/ap.sh status; echo "status rc=$?"
WAA_VAR_RUN=/tmp/v3-var sh $ap/ap.sh down; echo "down rc=$?"
iptables-save | grep -v '^#' > /tmp/v3.after-absent
cmp -s /tmp/v3.stock /tmp/v3.after-absent && echo "after absent-wlan0 up/down: ruleset byte-identical" || diff /tmp/v3.stock /tmp/v3.after-absent
pidof hostapd udhcpd || echo "no hostapd/udhcpd running"
echo "== real /var/run, real markers: ap.sh up (default paths)"
timeout -t 120 sh $ap/ap.sh up 6 5288 < /tmp/v3.cred; echo "up rc=$?"
sh $ap/ap.sh status; echo "status rc=$?"
sh $ap/ap.sh down; echo "down rc=$?"
iptables-save | grep -v '^#' > /tmp/v3.after-real
cmp -s /tmp/v3.stock /tmp/v3.after-real && echo "after default-path up/down: ruleset byte-identical" || diff /tmp/v3.stock /tmp/v3.after-real
if [ ! -f /var/run/start_wifi_ready ] || [ ! -f /var/run/start_network_ready ]; then
    echo "== start_wifi/start_network never completed here (no wl12xx); markers touched by the TEST to reach the next checks"
    touch /var/run/start_wifi_ready /var/run/start_network_ready
    timeout -t 120 sh $ap/ap.sh up 6 5288 < /tmp/v3.cred; echo "up rc=$?"
    sh $ap/ap.sh down; echo "down rc=$?"
    iptables-save | grep -v '^#' > /tmp/v3.after-markers
    cmp -s /tmp/v3.stock /tmp/v3.after-markers && echo "after marker up/down: ruleset byte-identical" || diff /tmp/v3.stock /tmp/v3.after-markers
    ls /var/run/waa-ap 2>&1; ip -4 addr show dev wlan0 2>&1 | head -2
fi
echo "== BLM NMS queries used by ap.sh (real service if running)"
DBUS_SYSTEM_BUS_ADDRESS=unix:path=/tmp/dbus_service_socket dbus-send --system --print-reply --reply-timeout=3000 \
    --dest=org.freedesktop.DBus /org/freedesktop/DBus org.freedesktop.DBus.GetNameOwner string:com.jci.blm_nms; echo "owner rc=$?"
DBUS_SYSTEM_BUS_ADDRESS=unix:path=/tmp/dbus_service_socket dbus-send --system --print-reply --reply-timeout=3000 \
    --dest=com.jci.blm_nms /com/jci/blm_nms com.jci.blm_nms.WIFI_GetMode int32:100; echo "getmode rc=$?"
echo "== kernel config (wireless/hwsim)"
zcat /proc/config.gz 2>/dev/null | grep -E 'HWSIM|MAC80211|CFG80211|CONFIG_NETFILTER_XT_MATCH_(STATE|HASHLIMIT)|CONFIG_MODVERSIONS|CONFIG_TUN=|CONFIG_DUMMY|CONFIG_VETH'
echo "== socket buffer sysctls"
for f in net/core/rmem_max net/core/wmem_max net/core/rmem_default net/ipv4/tcp_rmem net/ipv4/tcp_wmem net/ipv4/tcp_mem; do
    echo "$f = $(cat /proc/sys/$f)"; done
echo "== R2a memory of the new user-space pieces (real kernel, this VM)"
rss() { for p in "$@"; do awk -v p=$p '/^(Name|VmRSS|VmHWM|Threads):/ {printf "%s ", $0} END {print "pid=" p}' /proc/$p/status 2>/dev/null;
    awk '/^Pss:/ {s+=$2} /^Private_(Clean|Dirty):/ {q+=$2} END {print "  Pss_kB=" s " Private_kB=" q}' /proc/$p/smaps 2>/dev/null; done; }
mkdir -p /tmp/v3-dhcp; printf 'interface eth0\nstart 10.0.2.100\nend 10.0.2.105\nmax_leases 6\noption subnet 255.255.255.0\noption lease 3600\nlease_file /tmp/v3-dhcp/leases\npidfile /tmp/v3-dhcp/pid\n' > /tmp/v3-dhcp/conf
: > /tmp/v3-dhcp/leases; udhcpd -f /tmp/v3-dhcp/conf > /tmp/v3-dhcp/log 2>&1 & up=$!; sleep 3; echo "udhcpd (stock BusyBox, on eth0):"; rss $up; kill $up
if [ -x /waa/bin/waa-daemon ]; then
    mkdir -p /tmp/v3-d; WAA_STATE=/tmp/v3-d WAA_DIR=/tmp/waa WAA_AP=/waa/ap/ap.sh WAA_AP_RUN=/tmp/v3-d/aprun /waa/bin/waa-daemon > /tmp/v3-d/out 2>&1 & dp=$!; sleep 15
    echo "waa-daemon (no BCA/BDS peers in this VM, idle loop):"; rss $dp; kill $dp 2>/dev/null; sleep 1; tail -5 /tmp/v3-d/out; tail -8 /tmp/v3-d/daemon.log
fi
printf 'interface=eth0\ndriver=nl80211\nssid=x\nhw_mode=g\nchannel=6\n' > /tmp/v3-h.conf
hostapd /tmp/v3-h.conf > /tmp/v3-h.log 2>&1 & hp=$!; sleep 2; echo "hostapd on a non-radio interface (expected to fail):"; rss $hp; tail -3 /tmp/v3-h.log; kill $hp 2>/dev/null
echo "== V3 END"
