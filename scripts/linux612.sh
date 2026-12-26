# SPDX-License-Identifier: GPL-2.0-or-later
#
# The unit as Linux 6.12 shows it, for an app built for that kernel
# (docs/emulation.md, "Apps for Linux 6.12"): its /dev, its /sys, what
# /proc/asound lists and where the stick is. Sourced by run.sh, after unit.sh.
# What the devices answer is in shim/linux612.h.

# Makes the files, and sets BINDS (from, to, from, to...) for run.sh.
linux612_board() {
    local dev="$DJS/run/linux612/dev" sys="$DJS/run/linux612/sys" asound="$ROOT/opt/djsemu/asound"
    local spba="devices/platform/soc/2000000.bus/2000000.spba-bus" name entry card loader pad

    rm -rf "$DJS/run/linux612" "$asound"
    mkdir -p "$dev/pts" "$dev/shm" "$dev/snd" "$sys/class/net" "$sys/class/spidev" "$DJS/run/linux612/run"
    mkdir -p "$ROOT/mnt/sp16" "$ROOT/run"
    BINDS=("$dev" /dev /proc /proc "$sys" /sys "$USB" /mnt/sp16 "$DJS/run/linux612/run" /run)

    # The host's own nodes, and for the board's one that is there and holds
    # nothing: the shim answers for it.
    for name in null zero full random urandom tty ptmx; do
        : > "$dev/$name"
        BINDS+=("/dev/$name" "/dev/$name")
    done
    BINDS+=(/dev/pts /dev/pts /dev/shm /dev/shm "$DJS/run/console.log" /dev/console)
    : > "$dev/console"
    ln -s /proc/self/fd "$dev/fd"
    ln -s fd/0 "$dev/stdin"
    ln -s fd/1 "$dev/stdout"
    ln -s fd/2 "$dev/stderr"
    for name in fb0 snd/controlC31 snd/midiC31D0 spidev0.1 spidev2.0 gpiochip{0..6}; do
        : > "$dev/$name"
        BINDS+=(/dev/null "/dev/$name")
    done

    # The host's network interfaces, with the board's SPI devices and backlight.
    for entry in /sys/devices/*/; do
        name=$(basename "$entry")
        [ "$name" != platform ] || continue
        mkdir -p "$sys/devices/$name"
        BINDS+=("/sys/devices/$name" "/sys/devices/$name")
    done
    BINDS+=(/sys/class/net /sys/class/net)
    linux612_spidev "$sys" "$spba/2008000.spi/spi_master/spi0/spi0.1" spidev0.1 subucom
    linux612_spidev "$sys" "$spba/2010000.spi/spi_master/spi2/spi2.0" spidev2.0 strip
    mkdir -p "$sys/class/backlight/pwm-backlight"
    echo 5 > "$sys/class/backlight/pwm-backlight/max_brightness"
    echo 5 > "$sys/class/backlight/pwm-backlight/brightness"

    # An app may put its own C library's loader in /lib, which is in RAM on the unit: /lib is a copy, made at each start.
    # The unit's shell keeps its own loader whatever the app does there, as the static one of Linux 6.12 would.
    cp -a "$ROOT/lib" "$DJS/run/linux612/lib"
    loader=$(readlink "$ROOT/lib/ld-linux.so.3")
    pad=$(printf '\\x00%.0s' $(seq ${#loader} 13))     # to the length of the name it replaces, ld-linux.so.3
    LC_ALL=C sed "s#/lib/ld-linux\.so\.3\x00#/lib/$loader$pad#" "$ROOT/bin/busybox" > "$DJS/run/linux612/busybox"
    chmod 755 "$DJS/run/linux612/busybox"
    BINDS+=("$DJS/run/linux612/lib" /lib "$DJS/run/linux612/busybox" /bin/busybox)

    echo "$LINUX612" > "$DJS/run/linux612/osrelease"
    BINDS+=("$DJS/run/linux612/osrelease" /proc/sys/kernel/osrelease)

    mkdir -p "$asound"
    entry=0
    for card in ak4452audio $([ "$SP16" = 0 ] || echo ak4458audio); do
        linux612_card "$asound" "$entry" "$card"
        entry=$((entry + 1))
    done
    linux612_card "$asound" 31 SerialMIDI0
}

# linux612_spidev SYS DEVICE NAME NODE: an SPI device, its device tree node's
# name (which ends with a NUL, as the kernel shows it) and its spidev.
linux612_spidev() {
    mkdir -p "$1/$2/of_node" "$1/$2/spidev/$3"
    printf '%s\0' "$4" > "$1/$2/of_node/name"
    ln -s "/sys/$2" "$1/$2/spidev/$3/device"
    ln -s "/sys/$2/spidev/$3" "$1/class/spidev/$3"
}

# linux612_card ASOUND NUMBER ID
linux612_card() {
    mkdir -p "$1/card$2"
    echo "$3" > "$1/card$2/id"
    ln -s "card$2" "$1/$3"
    printf '%2d [%-15s]: %s - %s\n                      %s\n' "$2" "$3" "$3" "$3" "$3" >> "$1/cards"
}

LINUX612=6.12.120

# Both builds of the shim: the unit's own programs (its shell) take the first
# one, an app with a hard-float C library of its own the second. Each loader
# leaves out the one it cannot use.
linux612_environment() {
    unset DISPLAY LD_LIBRARY_PATH
    QENV="${TAG:+-E DJSDEV_TAG=$TAG }-E PATH=/opt/djsemu/bin:/usr/bin:/bin:/usr/sbin:/sbin"
    QENV="$QENV -E LD_PRELOAD=/opt/djsemu/libdjsdev.so:/opt/djsemu/libdjsdev-hf.so -E DJSDEV_UNIT=${DJSDEV_UNIT:-djs1000}"
    QENV="$QENV -E BOOTMENU_KERNEL=6.12 -E QEMU_UNAME=$LINUX612 -E DJSDEV_APP=$DJSDEV_APP"
}
