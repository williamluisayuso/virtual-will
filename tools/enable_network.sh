#!/bin/sh
# Runs as the first process of a temporary VM started by install_linux.py.
# Turns on networking in the Linux system on /dev/vda and changes nothing else.
export PATH=/usr/sbin:/usr/bin:/sbin:/bin
/bin/busybox mkdir -p /proc /sys /dev /mnt
/bin/busybox mount -t devtmpfs dev /dev
/bin/busybox mount -t proc proc /proc
/bin/busybox mount -t sysfs sys /sys
/bin/busybox --install -s
exec </dev/console >/dev/console 2>&1
trap 'sync; poweroff -f; sleep 60' EXIT
fail() { echo "VW-INSTALL-FAILED: $1"; exit 1; }
. /vw/network.sh

modprobe -a virtio_blk ext4 || fail "loading drivers"
for i in 1 2 3 4 5 6 7 8 9 10; do [ -b /dev/vda ] && break; sleep 1; done
mount -t ext4 /dev/vda /mnt || fail "mounting the disk"
[ -e /mnt/etc/alpine-release ] || fail "this disk does not hold Alpine Linux"
setup_network /mnt || fail "writing the network settings"
sync
umount /mnt || fail "unmounting the disk"
echo "VW-INSTALL-OK"
