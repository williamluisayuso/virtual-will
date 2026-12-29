#!/bin/sh
# Runs as the first process of a temporary VM started by install_linux.py.
# Installs Alpine from the packages in /vw onto the empty disk /dev/vda.
export PATH=/usr/sbin:/usr/bin:/sbin:/bin
/bin/busybox mkdir -p /proc /sys /dev /mnt /tools /modloop
/bin/busybox mount -t devtmpfs dev /dev
/bin/busybox mount -t proc proc /proc
/bin/busybox mount -t sysfs sys /sys
/bin/busybox --install -s
exec </dev/console >/dev/console 2>&1

# Whatever happens, switch off: a first process that exits would panic the kernel.
trap 'sync; poweroff -f; sleep 60' EXIT
fail() { echo "VW-INSTALL-FAILED: $1"; exit 1; }
add() { # add <root> <packages>
    root=$1; shift
    apk add --root "$root" --initdb --no-network --no-progress --keys-dir /etc/apk/keys \
        --repositories-file /dev/null --repository /vw/apks "$@" || fail "installing $*"
}

. /vw/network.sh

modprobe -a virtio_blk ext4 loop squashfs || fail "loading drivers"
for i in 1 2 3 4 5 6 7 8 9 10; do [ -b /dev/vda ] && break; sleep 1; done
[ -b /dev/vda ] || fail "no disk"
# install_linux.py always supplies a new disk. Never format one with data on it.
[ "$(head -c 1048576 /dev/vda | tr -d '\0' | wc -c)" = 0 ] || fail "the disk is not empty"

echo "Formatting the disk"
add /tools e2fsprogs
mkdir -p /tools/dev
mount --bind /dev /tools/dev || fail "preparing the formatter"
chroot /tools /sbin/mkfs.ext4 -q -L vw-root /dev/vda || fail "formatting"
mount -t ext4 /dev/vda /mnt || fail "mounting the disk"

echo "Installing Alpine Linux"
add /mnt alpine-base e2fsprogs openssl
# The kernel stays on the host; the disk only needs the matching modules.
mount -t squashfs -o loop,ro /vw/modloop /modloop || fail "mounting the kernel modules"
mkdir -p /mnt/lib/modules
cp -a /modloop/modules/. /mnt/lib/modules/ || fail "copying the kernel modules"
[ -d "/mnt/lib/modules/$(uname -r)" ] || fail "kernel modules do not match the kernel"

echo "Configuring"
cat > /mnt/etc/fstab <<'F'
/dev/vda  /     ext4   rw,relatime           0 1
tmpfs     /tmp  tmpfs  nosuid,nodev          0 0
F
echo virtual-will > /mnt/etc/hostname
printf '127.0.0.1\tlocalhost virtual-will\n::1\tlocalhost\n' > /mnt/etc/hosts
branch=v$(cut -d. -f1,2 /mnt/etc/alpine-release)
for r in main community; do echo "https://dl-cdn.alpinelinux.org/alpine/$branch/$r"; done \
    > /mnt/etc/apk/repositories
# One login prompt on the serial console and none on screens that do not exist.
sed -i -e 's/^tty[1-6]:/#&/' -e '/^#*ttyS0:/d' /mnt/etc/inittab
echo 'ttyS0::respawn:/sbin/getty -L 115200 ttyS0 vt100' >> /mnt/etc/inittab
grep -qx ttyS0 /mnt/etc/securetty 2>/dev/null || echo ttyS0 >> /mnt/etc/securetty
# As on the live system: root has no password until the user sets one.
sed -i 's/^root:[^:]*:/root::/' /mnt/etc/shadow
enable() { # enable <runlevel> <services>
    level=$1; shift
    mkdir -p "/mnt/etc/runlevels/$level"
    for s in "$@"; do
        [ -e "/mnt/etc/init.d/$s" ] || fail "service $s is missing"
        ln -sf "/etc/init.d/$s" "/mnt/etc/runlevels/$level/$s"
    done
}
enable sysinit devfs dmesg mdev hwdrivers
enable boot modules hwclock sysctl hostname bootmisc syslog
enable shutdown mount-ro killprocs savecache
grep -qw vw_no_network /proc/cmdline || setup_network /mnt || fail "writing the network settings"

sync
umount /mnt || fail "unmounting the disk"
chroot /tools /sbin/e2fsck -fn /dev/vda || fail "checking the disk"
echo "VW-INSTALL-OK"
