#!/bin/sh
# waa VM diagnostic PID 1 (test harness, never a CMU boot script).
# Prepares the stock rootfs the way the existing vm/guest_init.sh does, brings up the emulated FEC
# ethernet (stands in for wlan0), starts the ORIGINAL Service Manager with /waa/sm.conf, opens a
# root shell on TCP 2323 for the host driver, and prints SM/memory snapshots on the console.
# Kernel args: waa_end=<s> (power off after s seconds of SM time), waa_spin=1 (keep one vCPU busy,
#   works around the known QEMU GPT stall; see README), waa_ip=<addr>.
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
end=1800; spin=0; ip=10.0.2.15; nosm=0; when=
for arg in $(cat /proc/cmdline); do
    case "$arg" in waa_end=*) end=${arg#*=};; waa_spin=*) spin=${arg#*=};; waa_ip=*) ip=${arg#*=};;
        waa_nosm=*) nosm=${arg#*=};; waa_date=*) when=${arg#*=};; esac
done
# waa_date=YYYY-MM-DD_hh:mm:ss (UTC): certificate validity checks need a current clock.
[ -n "$when" ] && date -u -s "$(echo "$when" | tr _ ' ')" > /dev/null
echo "WAA_VM_BEGIN uptime=$(cut -d' ' -f1 /proc/uptime) end=$end spin=$spin"
md5sum /waa/sm.conf | sed 's/^/WAA_CONF_MD5 /'
for module in kernel/jci/com_jci.ko kernel/jci/com_jci_cpp_nvram.ko kernel/drivers/misc/cmu_io.ko \
    kernel/jci/com.jci.cpp.drivers.Log.ko kernel/jci/com.jci.cpp.drivers.GpioChip.ko \
    kernel/drivers/spi/spidev.ko kernel/drivers/input/evdev.ko kernel/drivers/input/misc/uinput.ko \
    kernel/kernel/configs.ko kernel/drivers/net/fec.ko; do
    timeout -t 5 insmod "/lib/modules/3.0.35/$module" >/dev/null 2>&1
    echo "WAA_MODULE rc=$? $module"
done
if ifconfig eth0 "$ip" netmask 255.255.255.0 up 2>/dev/null; then
    echo "WAA_NET eth0 $ip up"
    # Host driver channel: a root shell per TCP connection (isolated container network only).
    tcpsvd -E 0.0.0.0 2323 sh -c 'exec 2>&1; exec sh' > /dev/null 2>&1 &
else
    echo 'WAA_NET eth0 absent'
fi
# Host driver channel 2 (works without the emulated ENET RX, see README): a root shell on UART1
# (ttymxc0, unused by the stock services; ttymxc2/3 are theirs). ttymxc3 (bds, stubbed here) carries the phone bridge; ttymxc4 belongs to jciTds.
# PID 1 restarts it if anything kills it: SM's reset path kills every process.
shell_up() {
    [ -n "$shpid" ] && [ -d "/proc/$shpid" ] && return
    stty -F /dev/ttymxc0 raw -echo 115200
    ( while :; do sh < /dev/ttymxc0 > /dev/ttymxc0 2>&1; sleep 1; done ) &
    shpid=$!
}
shpid=
shell_up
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
[ -x /waa/pre_sm.sh ] && /waa/pre_sm.sh
if [ "$spin" = 1 ]; then
    nice -n 19 sh -c 'while :; do :; done' &
    echo "WAA_SPIN pid=$!"
fi
cp /waa/sm.conf /tmp/waa-vm/sm.conf
if [ "$nosm" = 1 ]; then
    echo "WAA_NO_SM uptime=$(cut -d' ' -f1 /proc/uptime)"
else
    echo "WAA_SM_START uptime=$(cut -d' ' -f1 /proc/uptime) date=$(date -u +%F_%T)"
    taskset 0x02 /jci/sm/sm -f /tmp/waa-vm/sm.conf -e /tmp/smevents.txt > /tmp/waa-vm/sm.log 2>&1 &
    echo $! > /tmp/waa-vm/sm.pid
fi

upi() { cut -d' ' -f1 /proc/uptime | cut -d. -f1; }
t0=$(upi)
t=10
while [ "$t" -le "$end" ] && [ ! -e /tmp/waa-vm/stop ]; do
    while [ $(( $(upi) - t0 )) -lt "$t" ] && [ ! -e /tmp/waa-vm/stop ]; do sleep 1; shell_up; done
    echo "WAA_SNAP t=$t uptime=$(cut -d' ' -f1 /proc/uptime) load=$(cut -d' ' -f1-3 /proc/loadavg)"
    awk '/^(MemFree|Cached|Buffers|Shmem):/ {printf "WAA_MEM %s %s\n", $1, $2}' /proc/meminfo
    timeout -t 8 /jci/sm/smctl -g 2>&1 | sed 's/^/WAA_SMCTL /'
    t=$((t + 60))
done
echo "WAA_VM_END uptime=$(cut -d' ' -f1 /proc/uptime)"
sync
poweroff -f
