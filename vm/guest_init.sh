#!/bin/sh
# cmu-tune diagnostic PID 1 for the isolated firmware VM (not a CMU boot script).
# Starts the original Service Manager with the config named by kernel argument cmutune=<name>
# (/cmutune/sm-<name>.conf) the way the stock autostart does, then prints SM service states and
# memory every 10 s. OEM binaries are unchanged; missing physical devices stay failures.
export PATH=/sbin:/usr/sbin:/bin:/usr/bin:/jci/bin
export LD_LIBRARY_PATH=/lib:/usr/lib:/jci/lib
mount -t proc proc /proc
mount -t sysfs sysfs /sys
mount -t devtmpfs devtmpfs /dev
mkdir -p /dev/pts /dev/shm /dev/mqueue
mount -t devpts devpts /dev/pts
mount -t tmpfs tmpfs /dev/shm
mount -t mqueue mqueue /dev/mqueue
mount -t tmpfs tmpfs /tmp
mkdir -p /tmp/mnt/data /tmp/mnt/data_persist /tmp/var/run/dbus /tmp/cmutune
chmod 1777 /tmp /dev/shm
ifconfig lo 127.0.0.1 up
syslogd -O /tmp/cmutune/syslog.log
conf=stock
end=120
for arg in $(cat /proc/cmdline); do
    case "$arg" in cmutune=*) conf=${arg#*=};; cmutune_end=*) end=${arg#*=};; esac
done
echo "CMUTUNE_VM_BEGIN conf=$conf uptime=$(cut -d' ' -f1 /proc/uptime)"
md5sum "/cmutune/sm-$conf.conf" | sed 's/^/CMUTUNE_CONF_MD5 /'
for module in kernel/jci/com_jci.ko kernel/jci/com_jci_cpp_nvram.ko kernel/drivers/misc/cmu_io.ko \
    kernel/jci/com.jci.cpp.drivers.Log.ko kernel/jci/com.jci.cpp.drivers.GpioChip.ko \
    kernel/drivers/spi/spidev.ko kernel/drivers/input/evdev.ko kernel/drivers/input/misc/uinput.ko; do
    timeout -t 5 insmod "/lib/modules/3.0.35/$module" >/dev/null 2>&1
    echo "CMUTUNE_MODULE rc=$? $module"
done
dbus start >/tmp/cmutune/dbus.log 2>&1
. /etc/profile
[ -f /tmp/dbus.env ] && . /tmp/dbus.env
if [ -f "/cmutune/sm-$conf.conf.externals" ]; then
    # Dependency-only fixture (stubify.py): fake the external PID-file services.
    while read -r pidfile; do
        [ -n "$pidfile" ] || continue
        [ -s "$pidfile" ] && continue
        mkdir -p "$(dirname "$pidfile")"
        sleep 1000000 &
        echo $! > "$pidfile"
        echo "CMUTUNE_FAKE_EXTERNAL $pidfile $!"
    done < "/cmutune/sm-$conf.conf.externals"
else
    /jci/vim/vim_app > /tmp/cmutune/vim.log 2>&1 &
fi
cp "/cmutune/sm-$conf.conf" /tmp/cmutune/sm.conf
echo "CMUTUNE_SM_START uptime=$(cut -d' ' -f1 /proc/uptime)"
taskset 0x02 /jci/sm/sm -f /tmp/cmutune/sm.conf -e /tmp/smevents.txt > /tmp/cmutune/sm.log 2>&1 &

upi() { cut -d' ' -f1 /proc/uptime | cut -d. -f1; }
t0=$(upi)
t=10
while [ "$t" -le "$end" ]; do
    while [ $(( $(upi) - t0 )) -lt "$t" ]; do sleep 1; done
    echo "CMUTUNE_SNAP t=$t uptime=$(cut -d' ' -f1 /proc/uptime) load=$(cut -d' ' -f1-3 /proc/loadavg)"
    awk '/^(MemFree|Cached|Buffers):/ {printf "CMUTUNE_MEM %s %s\n", $1, $2}' /proc/meminfo
    timeout -t 8 /jci/sm/smctl -g 2>&1 | sed 's/^/CMUTUNE_SMCTL /'
    t=$((t + 10))
done
echo 'CMUTUNE_RSS_BEGIN'
for d in /proc/[0-9]*; do
    awk -v p="${d#/proc/}" '/^Name:/ {n=$2} /^VmRSS:/ {r=$2} END {if (r != "") print "CMUTUNE_RSS", r, p, n}' "$d/status" 2>/dev/null
done
for d in /proc/[0-9]*; do
    a=$(tr '\000' ' ' < "$d/cmdline" 2>/dev/null | cut -c1-120)
    [ -n "$a" ] && echo "CMUTUNE_CMD ${d#/proc/} $a"
done
echo 'CMUTUNE_SMEVENTS_BEGIN'
cat /tmp/smevents.txt 2>/dev/null | head -c 200000
echo 'CMUTUNE_SMLOG_BEGIN'
tail -c 60000 /tmp/cmutune/sm.log 2>/dev/null
echo 'CMUTUNE_SYSLOG_BEGIN'
grep -iE 'SM|depend|timeout|reset_board|watchdog' /tmp/cmutune/syslog.log 2>/dev/null | tail -c 120000
echo "CMUTUNE_VM_END uptime=$(cut -d' ' -f1 /proc/uptime)"
sync
poweroff -f
