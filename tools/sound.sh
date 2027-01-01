# Sourced by desktop.sh and enable_sound.sh. Sets up sound in the desktop below $1:
# PulseAudio, which starts by itself with the desktop, and a volume button.
setup_sound() {
    chroot "$1" apk add -q --no-progress pulseaudio pulseaudio-utils pulseaudio-alsa \
        alsa-plugins-pulse xfce4-pulseaudio-plugin pavucontrol || return 1
    for panel in "$1/etc/xdg/xfce4/panel/default.xml" \
                 "$1"/home/*/.config/xfce4/xfconf/xfce-perchannel-xml/xfce4-panel.xml; do
        [ -f "$panel" ] && add_volume_button "$panel"
    done
    return 0
}

# Puts it after the tray. A panel that looks different is left alone; right-click the
# panel to add it there.
add_volume_button() {
    grep -q 'value="pulseaudio"' "$1" && return
    tray=$(sed -n 's/.*name="plugin-\([0-9]*\)".*value="systray".*/\1/p' "$1" | head -n 1)
    last=$(sed -n 's/.*name="plugin-\([0-9]*\)".*/\1/p' "$1" | sort -n | tail -n 1)
    [ -n "$tray" ] && grep -q "<value type=\"int\" value=\"$tray\"/>" "$1" || return
    new=$((last + 1))
    awk -v tray="$tray" -v new="$new" '
        { print }
        /name="plugin-ids"/ { ids = 1 }
        /<\/property>/ { ids = 0 }
        ids && index($0, "<value type=\"int\" value=\"" tray "\"/>") { print "        <value type=\"int\" value=\"" new "\"/>" }
        /<property name="plugins"/ {
            print "    <property name=\"plugin-" new "\" type=\"string\" value=\"pulseaudio\">"
            print "      <property name=\"enable-keyboard-shortcuts\" type=\"bool\" value=\"true\"/>"
            print "    </property>"
        }' "$1" > /tmp/panel.xml && cat /tmp/panel.xml > "$1"   # keeps the owner
}
