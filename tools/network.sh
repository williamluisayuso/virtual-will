# Sourced by install.sh and enable_network.sh: makes the system mounted at $1
# connect at startup. Existing settings for eth0 are left alone.
setup_network() {
    root=$1
    if grep -qs '^[^#]*iface  *eth0' "$root/etc/network/interfaces"; then
        echo "Network settings already exist; keeping them"
    else
        mkdir -p "$root/etc/network"
        printf 'auto lo\niface lo inet loopback\n\nauto eth0\niface eth0 inet dhcp\n' \
            > "$root/etc/network/interfaces" || return 1
    fi
    printf 'auto lo\niface lo inet loopback\n' > "$root/etc/network/interfaces.offline" || return 1
    if ! grep -qs 'interfaces.offline' "$root/etc/conf.d/networking"; then
        cat >> "$root/etc/conf.d/networking" <<'F' || return 1

# Virtual Will: without a network card (boot-linux offline), only start loopback.
[ -e /sys/class/net/eth0 ] || cfgfile=/etc/network/interfaces.offline
F
    fi
    for m in virtio_net af_packet; do
        grep -qsx "$m" "$root/etc/modules" || echo "$m" >> "$root/etc/modules" || return 1
    done
    [ -e "$root/etc/init.d/networking" ] || return 1
    mkdir -p "$root/etc/runlevels/boot"
    ln -sf /etc/init.d/networking "$root/etc/runlevels/boot/networking"
}
