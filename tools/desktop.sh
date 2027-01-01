#!/bin/sh
# Runs as the first process of a temporary VM started by install_linux.py --desktop,
# after install.sh. Adds a graphical desktop to the Linux system on /dev/vda.
# Packages come from Alpine's servers; apk checks their signatures.
export PATH=/usr/sbin:/usr/bin:/sbin:/bin
/bin/busybox mkdir -p /proc /sys /dev /mnt /tmp
/bin/busybox mount -t devtmpfs dev /dev
/bin/busybox mount -t proc proc /proc
/bin/busybox mount -t sysfs sys /sys
/bin/busybox --install -s
exec </dev/console >/dev/console 2>&1
trap 'sync; poweroff -f; sleep 60' EXIT
fail() { echo "VW-INSTALL-FAILED: $1"; exit 1; }
option() { sed -n "s/.*vw_$1=\([A-Za-z0-9_+/-]*\).*/\1/p" /proc/cmdline; }
. /vw/sound.sh
in_linux() { chroot /mnt "$@"; }

modprobe -a virtio_blk ext4 virtio_net af_packet || fail "loading drivers"
for i in 1 2 3 4 5 6 7 8 9 10; do [ -b /dev/vda ] && break; sleep 1; done
mount -t ext4 /dev/vda /mnt || fail "mounting the disk"
for d in dev proc sys; do mount --bind "/$d" "/mnt/$d"; done

echo "VW: Connecting to the internet"
ip link set lo up; ip link set eth0 up
in_linux udhcpc -i eth0 -n -q -t 5 >/dev/null 2>&1 || fail "connecting"
in_linux apk update -q || fail "reaching Alpine's servers; is this PC online?"

echo "VW: Downloading and installing the desktop (this takes a few minutes)"
in_linux apk add -q --no-progress \
    xorg-server xf86-input-libinput eudev udev-init-scripts-openrc \
    xfce4 xfce4-terminal mousepad thunar-volman adwaita-icon-theme font-dejavu font-noto \
    dbus elogind polkit-elogind lightdm-gtk-greeter \
    firefox-esr doas tzdata || fail "installing the desktop"
setup_sound /mnt || fail "installing sound"

echo "VW: Configuring"
# eudev finds devices for the desktop; it replaces mdev.
rm -f /mnt/etc/runlevels/sysinit/mdev /mnt/etc/runlevels/sysinit/hwdrivers
enable() { # enable <runlevel> <services>
    level=$1; shift
    mkdir -p "/mnt/etc/runlevels/$level"
    for s in "$@"; do
        [ -e "/mnt/etc/init.d/$s" ] || fail "service $s is missing"
        ln -sf "/etc/init.d/$s" "/mnt/etc/runlevels/$level/$s"
    done
}
enable sysinit udev udev-trigger udev-settle
enable default udev-postmount dbus elogind polkit lightdm acpid

# An everyday user, logged in automatically. "doas <command>" runs as root.
in_linux adduser -D -g "User" user || fail "adding a user"
for g in wheel video input audio; do in_linux addgroup user "$g"; done
sed -i 's/^user:[^:]*:/user::/' /mnt/etc/shadow
mkdir -p /mnt/etc/doas.d /mnt/etc/lightdm/lightdm.conf.d /mnt/etc/X11/xorg.conf.d
echo 'permit nopass :wheel' > /mnt/etc/doas.d/wheel.conf
chmod 600 /mnt/etc/doas.d/wheel.conf
cat > /mnt/etc/lightdm/lightdm.conf.d/50-virtual-will.conf <<'F'
[Seat:*]
autologin-user=user
autologin-session=xfce
F

keyboard=$(option keyboard); zone=$(option timezone)
cat > /mnt/etc/X11/xorg.conf.d/10-virtual-will.conf <<F
Section "Device"
    Identifier "Screen"
    Driver "modesetting"
    Option "AccelMethod" "none"
EndSection
Section "InputClass"
    Identifier "Keyboard"
    MatchIsKeyboard "on"
    Option "XkbLayout" "${keyboard:-us}"
EndSection
Section "ServerFlags"
    Option "BlankTime" "0"
    Option "StandbyTime" "0"
    Option "SuspendTime" "0"
    Option "OffTime" "0"
EndSection
F
case $zone in *..*|/*) zone= ;; esac
[ -n "$zone" ] && [ -f "/mnt/usr/share/zoneinfo/$zone" ] && {
    # A link, because the desktop's clock takes the zone from its name.
    ln -sf "/usr/share/zoneinfo/$zone" /mnt/etc/localtime
    echo "$zone" > /mnt/etc/timezone
}

# Xfce looks for "firefox", but Alpine calls it firefox-esr. Also show its own icon in
# the bar at the bottom, instead of a nameless globe.
mkdir -p /mnt/usr/local/bin
ln -sf /usr/bin/firefox-esr /mnt/usr/local/bin/firefox
[ -f /mnt/usr/share/applications/org.mozilla.firefox-esr.desktop ] || fail "Firefox is missing"
sed -i 's/xfce4-web-browser\.desktop/org.mozilla.firefox-esr.desktop/' /mnt/etc/xdg/xfce4/panel/default.xml
grep -q firefox-esr /mnt/etc/xdg/xfce4/panel/default.xml || fail "adding Firefox to the bar"

# There is no graphics card, so shadows and transparency would only cost time.
settings=/mnt/etc/xdg/xfce4/xfconf/xfce-perchannel-xml
mkdir -p "$settings"
cat > "$settings/xfwm4.xml" <<'F'
<?xml version="1.0" encoding="UTF-8"?>
<channel name="xfwm4" version="1.0">
  <property name="general" type="empty">
    <property name="use_compositing" type="bool" value="false"/>
  </property>
</channel>
F
cat > "$settings/keyboards.xml" <<'F'
<?xml version="1.0" encoding="UTF-8"?>
<channel name="keyboards" version="1.0">
  <property name="Default" type="empty">
    <property name="Numlock" type="bool" value="true"/>
  </property>
</channel>
F
rm -rf /mnt/var/cache/apk/*
sync
for d in dev proc sys; do umount "/mnt/$d"; done
umount /mnt || fail "unmounting the disk"
echo "VW-INSTALL-OK"
