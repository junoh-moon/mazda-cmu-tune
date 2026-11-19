#!/bin/sh
# waa VM PID 1 for the on/off boots (test harness, never a CMU boot script). See README "On/off boots".
# Differences from guest_init.sh:
#  - persistent storage across VM boots: /waa/persist/{rootfs.tgz,dp.tgz,deleted.list,newdirs.list}
#    (written by the previous boot's shutdown, see vm_shutdown) are restored before anything runs:
#    the rootfs changes (e.g. the installer's /usr/bin/autostart) and the full /data_persist + /data;
#  - SM is started by the INSTALLED /usr/bin/autostart (whatever the installer left there, stock or with
#    the owned block), run with three VM-only edits listed in /tmp/waa-vm/autostart.vm.diff:
#    start_normal_mode.sh and the JCI logger are skipped, and one line before the normal SM launch
#    reduces the selected configuration (in place, same path) to the VM's service graph (vm_reduce.sh);
#  - a reboot/poweroff request (busybox reboot/poweroff signal PID 1: TERM/USR2/USR1) or the end of the
#    run KILLs every process, syncs, and dumps the persistent state to the console as base64
#    (WAA_PERSIST_BEGIN <sha256> <bytes> ... WAA_PERSIST_END); the host carries it into the next boot.
# Kernel args: waa_end=<s> (shutdown after s seconds of uptime), waa_date=YYYY-MM-DD_hh:mm:ss.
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
mkdir -p /tmp/mnt/data /tmp/mnt/data_persist /tmp/var/run/dbus /tmp/var/log /tmp/waa-vm /tmp/mnt/resources
chmod 1777 /tmp /dev/shm
ifconfig lo 127.0.0.1 up
syslogd -O /tmp/waa-vm/syslog.log -s 16384 -b 2
end=1800; when=
for arg in $(cat /proc/cmdline); do
    case "$arg" in waa_end=*) end=${arg#*=};; waa_date=*) when=${arg#*=};; esac
done
[ -n "$when" ] && date -u -s "$(echo "$when" | tr _ ' ')" > /dev/null
echo "WAA_VM_BEGIN uptime=$(cut -d' ' -f1 /proc/uptime) end=$end"
for module in kernel/jci/com_jci.ko kernel/jci/com_jci_cpp_nvram.ko kernel/drivers/misc/cmu_io.ko \
    kernel/jci/com.jci.cpp.drivers.Log.ko kernel/jci/com.jci.cpp.drivers.GpioChip.ko \
    kernel/drivers/spi/spidev.ko kernel/drivers/input/evdev.ko kernel/drivers/input/misc/uinput.ko \
    kernel/kernel/configs.ko kernel/drivers/net/fec.ko \
    kernel/drivers/block/loop.ko kernel/fs/mbcache.ko kernel/fs/ext2/ext2.ko; do
    timeout -t 5 insmod "/lib/modules/3.0.35/$module" >/dev/null 2>&1
    echo "WAA_MODULE rc=$? $module"
done
ifconfig eth0 10.0.2.15 netmask 255.255.255.0 up 2>/dev/null && echo 'WAA_NET eth0 up'
shell_up() {
    [ -n "$shpid" ] && [ -d "/proc/$shpid" ] && return
    [ -e /tmp/waa-vm/down ] && return
    stty -F /dev/ttymxc0 raw -echo 115200
    ( while :; do sh < /dev/ttymxc0 > /dev/ttymxc0 2>&1; sleep 1; done ) &
    shpid=$!
}
shpid=
shell_up

# --- persistent storage: restore the previous boot's state ------------------------------------------
find / -xdev | sort > /tmp/waa-vm/pristine.list
touch /tmp/waa-vm/t0
sleep 1
p=/waa/persist
if [ -f "$p/dp.tgz" ]; then
    while IFS= read -r path; do [ -n "$path" ] && rm -rf "$path"; done < "$p/deleted.list"
    while read -r mode uid gid path; do
        [ -n "$path" ] || continue
        mkdir -p "$path" && chown "$uid:$gid" "$path" && chmod "$mode" "$path"
    done < "$p/newdirs.list"
    # rootfs changes get a fresh mtime (so this boot's dump carries them again); /data_persist keeps its own.
    tar -xzmf "$p/rootfs.tgz" -C / && tar -xzf "$p/dp.tgz" -C /tmp/mnt
    echo "WAA_PERSIST_RESTORED rc=$? rootfs=$(tar -tzf "$p/rootfs.tgz" | wc -l) deleted=$(wc -l < "$p/deleted.list")"
else
    echo 'WAA_PERSIST_NONE (factory state)'
fi
md5sum /usr/bin/autostart /jci/sm/sm.conf | sed 's/^/WAA_MD5 /'

vm_dump() {
    dmesg -n 1
    cd /tmp/waa-vm || return
    find / -xdev | sort > final.list
    comm -23 pristine.list final.list > deleted.list
    : > newdirs.list
    comm -13 pristine.list final.list | while IFS= read -r path; do
        [ -d "$path" ] && [ ! -L "$path" ] && echo "$(stat -c '%a %u %g' "$path") $path" >> newdirs.list
    done
    find / -xdev -newer /tmp/waa-vm/t0 ! -type d | sort > changed.list
    tar -czf rootfs.tgz -T changed.list 2>/dev/null || tar -czf rootfs.tgz -T /dev/null
    (cd /tmp/mnt && tar -czf /tmp/waa-vm/dp.tgz data_persist data)
    : # md5: stock BusyBox 1.19 has md5sum only
    tar -cf persist.tar rootfs.tgz dp.tgz deleted.list newdirs.list changed.list
    echo "WAA_PERSIST_BEGIN $(md5sum persist.tar | cut -c1-32) $(wc -c < persist.tar)"
    base64 persist.tar
    echo 'WAA_PERSIST_END'
}
vm_shutdown() {
    touch /tmp/waa-vm/down
    echo "WAA_SHUTDOWN $1 uptime=$(cut -d' ' -f1 /proc/uptime)"
    # Every process is KILLed at once (a power-cut stand-in), not TERMed: on SIGTERM the stock SM runs
    # its report path and writes ps/top/dmesg/meminfo reports into /data, which the product guard then
    # counts as a reset of that boot (onoff-20261119 runs w3-after..w6-diag: two such boots tripped it).
    # Whether a real CMU reboot makes SM write those reports is not known; the car's init is not run here.
    kill -KILL -1 2>/dev/null
    sleep 1
    sync
    vm_dump
    sync
    case "$1" in reboot) reboot -f;; *) poweroff -f;; esac
}
trap 'vm_shutdown reboot' TERM
trap 'vm_shutdown poweroff' USR2 USR1

dbus start > /tmp/waa-vm/dbus.log 2>&1
. /etc/profile
[ -f /tmp/dbus.env ] && . /tmp/dbus.env
while read -r pidfile; do
    [ -n "$pidfile" ] || continue
    [ -s "$pidfile" ] && continue
    mkdir -p "$(dirname "$pidfile")"
    sleep 1000000 &
    echo $! > "$pidfile"
    echo "WAA_FAKE_EXTERNAL $pidfile $!"
done < /waa/sm.conf.externals
/jci/vim/vim_app > /tmp/waa-vm/vim.log 2>&1 &

# --- the installed autostart, with the VM edits ----------------------------------------------------
diag=0
if [ -f /waa/diag/launcher ] && [ -f /data_persist/mx5-aa-dr/tools/start_waa.sh ]; then
    diag=1
    mkdir -p /tmp/waa-vm/tools-vm && cp /data_persist/mx5-aa-dr/tools/* /tmp/waa-vm/tools-vm/ &&
    sed 's/^            sm)$/            sm|"[SM]MainThread") # VM-DIAGNOSTIC: stock SM main-thread name/' \
        /data_persist/mx5-aa-dr/tools/start_waa.sh > /tmp/waa-vm/tools-vm/start_waa.sh
    diff /data_persist/mx5-aa-dr/tools/start_waa.sh /tmp/waa-vm/tools-vm/start_waa.sh > /tmp/waa-vm/launcher.diag.diff
    echo "WAA_DIAG_LAUNCHER lines=$(grep -c VM-DIAGNOSTIC /tmp/waa-vm/tools-vm/start_waa.sh)"
fi
awk -v diag=$diag '
    diag == 1 && index($0, "/data_persist/mx5-aa-dr/tools/start_waa.sh --worker") {
        sub("/data_persist/mx5-aa-dr/tools/start_waa.sh", "/tmp/waa-vm/tools-vm/start_waa.sh"); n4++ }
    $0 ~ /^[ \t]*\. \/jci\/scripts\/start_normal_mode\.sh[ \t]*$/ {print ": # VM: start_normal_mode.sh skipped"; n1++; next}
    $0 ~ /^[ \t]*nice -n 19 \/jci\/jci -b=libjci\.so -c=com\.jci\.cpp\.common\.logging\.Logger/ {print ": # VM: logger skipped"; n2++; next}
    $0 ~ /^[ \t]*taskset 0x02 \/jci\/sm\/sm -f \$SMCFG_NORMALMODE -e \/tmp\/smevents\.txt &[ \t]*$/ {
        print "SMCFG_NORMALMODE=$(/bin/sh /waa/vm_reduce.sh \"$SMCFG_NORMALMODE\") || exit 97 # VM"; n3++ }
    {print}
    END {exit !(n2 >= 1 && n1 == 1 && n3 == 1 && (diag == 0 || n4 == 1))}' /usr/bin/autostart > /tmp/waa-vm/autostart.vm
echo "WAA_AUTOSTART_RENDER rc=$?"
diff /usr/bin/autostart /tmp/waa-vm/autostart.vm > /tmp/waa-vm/autostart.vm.diff
# bds is the real binary, but its WL128x never answers in the VM, so it never writes its ready flag and
# SM keeps every Bluetooth/AA dependant (jciBCA, aap_service, jciAAPA, ...) waiting. VM substitution:
# create the flag 5 s after a bds process appears (owner captures: STARTED 28-33 s after SM).
( while :; do
    for d in /proc/[0-9]*; do
        [ "$(cat $d/comm 2>/dev/null)" = bds ] || continue
        sleep 5; : > /tmp/bds_ready_flag
        echo "WAA_BDS_READY_FLAG_FAKED pid=${d#/proc/} uptime=$(cut -d' ' -f1 /proc/uptime)" > /dev/console
        exit 0
    done
    sleep 1
done ) &
echo "WAA_AUTOSTART_START uptime=$(cut -d' ' -f1 /proc/uptime) date=$(date -u +%F_%T)"
/bin/sh /tmp/waa-vm/autostart.vm > /tmp/waa-vm/autostart.log 2>&1
echo "WAA_AUTOSTART_DONE rc=$? uptime=$(cut -d' ' -f1 /proc/uptime)"

upi() { cut -d' ' -f1 /proc/uptime | cut -d. -f1; }
t=$(( $(upi) / 60 * 60 + 60 ))
while [ "$(upi)" -lt "$end" ] && [ ! -e /tmp/waa-vm/stop ]; do
    sleep 1
    shell_up
    if [ "$(upi)" -ge "$t" ]; then
        echo "WAA_SNAP uptime=$(cut -d' ' -f1 /proc/uptime) load=$(cut -d' ' -f1-3 /proc/loadavg)"
        awk '/^(MemFree|Cached|Buffers|Shmem):/ {printf "WAA_MEM %s %s\n", $1, $2}' /proc/meminfo
        t=$((t + 60))
    fi
done
vm_shutdown poweroff
