#!/bin/sh
# Runs as the first process of a temporary VM started by install_linux.py --enable-sound.
# Adds sound to the desktop on /dev/vda and changes nothing else.
export PATH=/usr/sbin:/usr/bin:/sbin:/bin
/bin/busybox mkdir -p /proc /sys /dev /mnt /tmp
/bin/busybox mount -t devtmpfs dev /dev
/bin/busybox mount -t proc proc /proc
/bin/busybox mount -t sysfs sys /sys
/bin/busybox --install -s
exec </dev/console >/dev/console 2>&1
trap 'sync; poweroff -f; sleep 60' EXIT
fail() { echo "VW-INSTALL-FAILED: $1"; exit 1; }
. /vw/sound.sh

modprobe -a virtio_blk ext4 virtio_net af_packet || fail "loading drivers"
for i in 1 2 3 4 5 6 7 8 9 10; do [ -b /dev/vda ] && break; sleep 1; done
mount -t ext4 /dev/vda /mnt || fail "mounting the disk"
[ -e /mnt/usr/bin/xfce4-panel ] || fail "this disk does not hold the desktop"
for d in dev proc sys; do mount --bind "/$d" "/mnt/$d"; done
echo "VW: Connecting to the internet"
ip link set lo up; ip link set eth0 up
chroot /mnt udhcpc -i eth0 -n -q -t 5 >/dev/null 2>&1 || fail "connecting"
chroot /mnt apk update -q || fail "reaching Alpine's servers; is this PC online?"
echo "VW: Downloading and installing sound"
setup_sound /mnt || fail "installing sound"
rm -rf /mnt/var/cache/apk/*
sync
for d in dev proc sys; do umount "/mnt/$d"; done
umount /mnt || fail "unmounting the disk"
echo "VW-INSTALL-OK"
