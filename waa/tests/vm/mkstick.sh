#!/bin/sh
# VM-only stand-in for the owner's USB stick: an ext2 filesystem on loop0 whose block-device node is
# named /dev/sda1, mounted at /tmp/mnt/sda1 (so /proc/mounts shows "/dev/sda1 /tmp/mnt/sda1 ...", the
# form trial/reboot_cmu.sh require), holding the bundle from /waa/usb owned by root. The car's stick
# is vfat; nothing in the bundle depends on the filesystem type. Idempotent.
grep -q ' /tmp/mnt/sda1 ' /proc/mounts && { echo stick=present; exit 0; }
dd if=/dev/zero of=/tmp/waa-vm/stick.img bs=1M count=24 2>/dev/null || exit 1
losetup /dev/loop0 /tmp/waa-vm/stick.img || exit 1
mke2fs -q /dev/loop0 >/dev/null 2>&1 || mke2fs /dev/loop0 || exit 1
rm -f /dev/sda1; mknod /dev/sda1 b 7 0 || exit 1
mkdir -p /tmp/mnt/sda1
mount -t ext2 /dev/sda1 /tmp/mnt/sda1 || exit 1
cp -R /waa/usb/. /tmp/mnt/sda1/ && chown -R 0:0 /tmp/mnt/sda1 && sync || exit 1
grep ' /tmp/mnt/sda1 ' /proc/mounts
echo stick=ready files=$(ls /tmp/mnt/sda1 | wc -l)
