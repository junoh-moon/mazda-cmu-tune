#!/bin/sh
# VM evidence snapshot for the on/off boots (guest side, read-only). Usage: evidence.sh <tag>
# Never prints the daemon's credentials: a file is printed only if it does not contain the WPA key.
B=/data_persist/mx5-aa-dr
S=/data_persist/waa
key=
[ -r "$S/credentials" ] && key=$(sed -n 2p "$S/credentials")
safe_cat() {  # $1 file, $2 optional tail lines
    [ -e "$1" ] || { echo "(absent) $1"; return; }
    if [ -n "$key" ] && grep -q -F "$key" "$1"; then echo "(REDACTED: contains the key) $1"; return; fi
    echo "--- $1 ($(wc -c < "$1") B)"
    if [ -n "$2" ]; then tail -n "$2" "$1"; else cat "$1"; fi
}
echo "== tag $1 uptime $(cut -d' ' -f1 /proc/uptime) date $(date -u +%F_%T) boot_id $(cat /proc/sys/kernel/random/boot_id)"
echo "== meminfo"
grep -E '^(MemTotal|MemFree|Buffers|Cached|Shmem|Mapped|Slab|AnonPages|Unevictable):' /proc/meminfo
echo "FREE_BUF_CACHED_KB $(awk '/^(MemFree|Buffers|Cached):/{s+=$2} END{print s}' /proc/meminfo)"
echo "== tmpfs usage"; df -k /tmp /dev/shm 2>/dev/null
echo "== stat"; head -3 /proc/stat; grep -E '^(ctxt|processes) ' /proc/stat; awk '$1=="intr"{print "intr", $2}' /proc/stat; cat /proc/loadavg
echo "== smctl"; timeout -t 15 /jci/sm/smctl -g 2>&1
echo "== procs (pid rss_kB pss_kB utime stime threads starttime name cmd)"
for d in /proc/[0-9]*; do
    p=${d#/proc/}
    [ -r $d/smaps ] || continue
    n=$(awk '/^Name:/{print $2}' $d/status 2>/dev/null)
    r=$(awk '/^VmRSS:/{print $2}' $d/status 2>/dev/null)
    [ -n "$r" ] || continue
    pss=$(awk '/^Pss:/{s+=$2} END{print s+0}' $d/smaps 2>/dev/null)
    th=$(awk '/^Threads:/{print $2}' $d/status 2>/dev/null)
    st=$(cut -d')' -f2 $d/stat | awk '{print $12, $13, $20}')
    c=$(tr '\000' ' ' < $d/cmdline | cut -c1-110)
    echo "P $p $r $pss $st $th $n $c"
done
echo "== kernel threads with CPU (pid utime stime name)"
for d in /proc/[0-9]*; do
    [ -s $d/cmdline ] && continue
    st=$(cut -d')' -f2 $d/stat 2>/dev/null | awk '{print $12, $13}')
    case "$st" in "0 0"|"") continue;; esac
    echo "K ${d#/proc/} $st $(cat $d/comm 2>/dev/null)"
    echo "C ${d#/proc/} $(cut -d")" -f2 $d/stat 2>/dev/null | awk '{print $14, $15, $2}') $(cat $d/comm 2>/dev/null)"  # reaped children CPU (cutime cstime ppid)
done
grep -E '^ *[0-9]+:' /proc/interrupts | awk '{s=0; for(i=2;i<=3;i++) s+=$i; if (s>1000) print "IRQ", $0}' | cut -c1-100
echo "== selected configuration"
cat /tmp/waa-vm/selected.path 2>/dev/null; md5sum /tmp/waa-vm/selected.conf /usr/bin/autostart /jci/sm/sm.conf 2>/dev/null
for d in /proc/[0-9]*; do
    [ "$(readlink $d/exe 2>/dev/null)" = /jci/sm/sm ] || continue
    printf 'SM pid=%s comm=%s exe=%s argv=' "${d#/proc/}" "$(cat $d/comm)" "$(readlink $d/exe)"; tr '\000' '|' < $d/cmdline; echo
done
echo "== jciAAPA host process"
for d in /proc/[0-9]*; do
    c=$(tr '\000' ' ' < $d/cmdline 2>/dev/null)
    case " $c " in *' jciAAPA '*) ;; *) continue;; esac
    echo "AAPA pid=${d#/proc/} exe=$(readlink $d/exe) argv=$c"
    echo "AAPA environ: $(tr '\000' '\n' < $d/environ | grep '^LD_PRELOAD=')"
    echo "AAPA maps (first mapping order):"
    awk '$6 ~ /libwaa|libmx5dr|libpatch|blmjciaapa|vm_peers/ && !seen[$6]++ {print "  " $6}' $d/maps
done
echo "== bds"
for d in /proc/[0-9]*; do
    [ "$(readlink $d/exe 2>/dev/null)" = /jci/bds/bds ] || continue
    echo "BDS pid=${d#/proc/} comm=$(cat $d/comm) exe=$(readlink $d/exe) argv=$(tr '\000' '|' < $d/cmdline) start=$(cut -d')' -f2 $d/stat | awk '{print $20}')"
    echo "BDS fds: $(ls -l $d/fd 2>/dev/null | awk '{print $NF}' | grep -E 'pt|tty|socket' | sort | uniq -c | tr '\n' ';')"
done
ls -la /dev/pts 2>/dev/null | tail -n +2
echo "== shim"; ls -la /tmp/waa 2>&1; safe_cat /tmp/waa/state; safe_cat /tmp/waa/log 60
echo "== guard"
ls -la $B/guard 2>&1
for f in waa-last waa-prepare waa-startup waa-launch-refusal waa-arm waa-consumed last-decision bt-last last-boot persist-state; do safe_cat $B/guard/$f; done
echo "-- guard status"; $B/guard/mx5dr-guard status 2>&1
echo "== wireless state dir"
ls -la $S 2>&1
for f in launch.log launch.log.1 state bt-fail disable-next-start listen.state; do safe_cat $S/$f; done
safe_cat $S/daemon.log 150
echo "-- daemon resource rows"; [ -f $S/daemon.log ] && ! { [ -n "$key" ] && grep -q -F "$key" $S/daemon.log; } &&
    grep -E 'resources|cpu|rss|mem' $S/daemon.log | tail -n 40
ls -la /tmp/mx5dr-waa-once /var/run/waa-ap 2>&1
echo "== waa processes"
for d in /proc/[0-9]*; do
    case "$(readlink $d/exe 2>/dev/null)" in *waa-daemon*|*hostapd*|*udhcpd*) ;; *) continue;; esac
    echo "W pid=${d#/proc/} exe=$(readlink $d/exe) argv=$(tr '\000' ' ' < $d/cmdline) rss=$(awk '/^VmRSS:/{print $2}' $d/status) hwm=$(awk '/^VmHWM:/{print $2}' $d/status) cpu=$(cut -d')' -f2 $d/stat | awk '{print $12, $13}')"
done
pgrep -fl 'udhcpd|hostapd' 2>/dev/null
echo "== SM ping/reset lines"
cat /tmp/waa-vm/syslog.log* /tmp/waa-vm/autostart.log 2>/dev/null |
    grep -E 'not been answered|answer timeout has expired|reset_board="yes" exited|stop pinging watchdog|Expect a reboot' | tail -n 20
echo "PING_FAILURE_LINES $(cat /tmp/waa-vm/syslog.log* /tmp/waa-vm/autostart.log 2>/dev/null | grep -c -E 'not been answered|answer timeout has expired|reset_board="yes" exited|stop pinging watchdog|Expect a reboot')"
echo "== smevents"; tail -n 60 /tmp/smevents.txt 2>/dev/null
echo "== autostart.vm.diff"; cat /tmp/waa-vm/autostart.vm.diff 2>/dev/null
echo "== autostart.log (tail)"; tail -n 40 /tmp/waa-vm/autostart.log 2>/dev/null
echo "== collector"; ls -la $B/logs 2>/dev/null | head -30
