#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
#
# Run the selected sampler app under qemu-arm user mode, in the rootfs
# scripts/setup.sh assembled in the selected unit's data folder, with the djsdev shim
# standing in for the board's devices. The app draws on a display of its own
# (Xvfb) that nobody sees: the virtual deck shows its screen. With
# DJS_WINDOW=1, or without Xvfb, its window opens on DISPLAY (:0, WSLg's, by
# default: the app opens ":0.0" whatever DISPLAY says).
#
# With DJSDEV_APP=ID it runs the stick's app ID instead, which must be built
# for Linux 6.12, on the unit as that kernel shows it (scripts/linux612.sh).
#
#   scripts/run.sh [seconds] [extra qemu-arm args, e.g. "-g 1234" for gdb]
#
# seconds: how long to run. 0 for no limit.
# The shim is rebuilt from shim/djsdev.c on every run. The app's output goes
# to stdout/stderr. The panel command pipe is $DJS_HOME/root/tmp/djspanel.
set -u
REPO="$(dirname "$(dirname "$(readlink -f "${BASH_SOURCE[0]}")")")"
. "$REPO/scripts/unit.sh"
. "$REPO/scripts/linux612.sh"
ROOT=$DJS/root
secs=${1:-60}
shift || true
# An emulator of a slot (see start.py) has a tag in the environment of every process of its guest, and finds
# and ends only those. The main emulator has the same variable, empty, so that its stop finds its own.
TAG="${DJSDEV_TAG:-}"
export DJSDEV_TAG="$TAG"
. "$REPO/scripts/guest-pids.sh"
# One emulator a slot, whichever unit (both share its tag and ports): a lock held while this script runs, and by the
# guest, which inherits it. start.py takes it first and hands it on as descriptor 7 (DJSEMU_SLOT_LOCK), so it is never
# free between the two. Run alone, this script takes it. A launch that cannot take it ends with 75.
if [ -z "${DJSEMU_SLOT_LOCK:-}" ] || ! { true >&7; } 2> /dev/null; then
    exec 7> "/tmp/.djsemu-slot-${TAG:-main}.lock"
fi
if ! flock -n 7; then
    echo "slot ${TAG:-main} is in use by another emulator" >&2
    exit 75
fi

if [ -n "$(pids_of "(/root/pdj/|[.]/)EP(085|113)_Main_R|/opt/djsemu/init.sh")" ]; then
    echo "the emulator is already running: stop it first (python start.py stop)" >&2
    exit 1
fi
test -x "$ROOT$APP" || { echo "no rootfs in $ROOT: run scripts/setup.sh first" >&2; exit 1; }
mkdir -p "$ROOT/opt/djsemu" "$ROOT/mnt/debug" "$ROOT/var/log" "$ROOT/root/data" "$ROOT/tmp" "$DJS/run"
# What /root/pdj/apl_start does before it starts the app, as far as it applies
# here: fresh browse/ and project/ working folders, and the mount points.
rm -rf "$ROOT/root/pdj/browse" "$ROOT/root/pdj/project"
mkdir -p "$ROOT/root/pdj/browse" "$ROOT/root/pdj/project" "$ROOT/mnt/usb" "$ROOT/mnt/emmc"
# The firmware expects per-pad calibration in the unit's data partition.
# Supply neutral values for virtual pads when no calibration exists.
# $DJS_DATA stands in for that partition (default: root/data in the rootfs).
DATA="${DJS_DATA:-$ROOT/root/data}"
mkdir -p "$DATA"
CAL="$DATA/PadCalibration.xml"
[ "$SP16" = 0 ] || CAL="$DATA/padcalibration.xml"
if [ ! -s "$CAL" ]; then
    {
        printf '<?xml version="1.0" encoding="UTF-8"?>\n\n<PadCalibrationData'
        if [ "$SP16" = 1 ]; then
            for n in $(seq 1 16); do printf ' CALIB_VALUE_PAD%s="242"' "$n"; done
        else
            for k in Final Provisional1 Provisional2 Provisional3; do
                for n in $(seq -w 1 16); do printf ' Pad%s_%s="336"' "$n" "$k"; done
            done
        fi
        printf '/>\n'
    } > "$CAL"
fi
# The USB drive: a folder on the host ($DJS_USB, default $DJS_HOME/usb), which
# the shim reports as a drive mounted on /media/usb1/sda1.
USB="${DJS_USB:-$DJS/usb}"
mkdir -p "$USB" "$ROOT/media/usb1/sda1"
# The unit's internal storage (the eMMC, a FAT volume mounted on /mnt/emmc: the factory samples and projects, and the
# user's): a folder on the host, $DJS_EMMC, if there is one. Without it /mnt/emmc is an empty folder.
EMMC="${DJS_EMMC:-}"
[ -z "$EMMC" ] && [ -d "$DJS/emmc/PIONEER DJ SAMPLER" ] && EMMC="$DJS/emmc"      # or $DJS_HOME/emmc, when it holds one
[ -n "$EMMC" ] && mkdir -p "$EMMC"
# The unit's /tmp is in RAM: empty at each start, with the USB message queues
# the shim keeps there (see queue_put() in shim/djsdev.c).
find "$ROOT/tmp" -mindepth 1 -delete
arm-linux-gnueabihf-gcc -O2 -fPIC -shared -nostdlib -DDJSDEV_SP16="$SP16" -mfloat-abi=softfp -marm \
    -o "$ROOT/opt/djsemu/libdjsdev.so" "$REPO/shim/djsdev.c" \
    "$ROOT/lib/libdl.so.2" "$ROOT/lib/libc.so.6" "$ROOT/lib/libpthread.so.0" || exit 1
if [ -n "${DJSDEV_APP:-}" ]; then
    # And for an app that brings a hard-float C library, which this must not name one for.
    arm-linux-gnueabihf-gcc -O2 -fPIC -shared -nostdlib -DDJSDEV_SP16="$SP16" -mfloat-abi=hard -marm -Wl,-z,lazy \
        -o "$ROOT/opt/djsemu/libdjsdev-hf.so" "$REPO/shim/djsdev.c" || exit 1
fi

# The guest environment goes through qemu's -E, not a guest `env`, so that a
# gdb attached with -g debugs the app itself rather than env.
cd "$DJS"

# The app draws through X. With Xvfb installed it is given a display of its
# own that nobody sees (the virtual deck shows its screen). DJS_WINDOW=1, or
# no Xvfb, puts its window on $DISPLAY instead.
XVFB_PID=
XDISPLAY=
if [ -z "${DJS_WINDOW:-}" ] && [ -z "${DJSDEV_APP:-}" ] && command -v Xvfb > /dev/null; then
    # A display is looked for among the sockets in use, not among the files
    # of /tmp/.X11-unix: under WSLg that folder is read-only, and Xvfb is
    # reached by its abstract socket alone. Emulators that start together take turns (a lock), or two would
    # choose the same one.
    exec 8> /tmp/.djsemu-xvfb.lock
    flock 8
    listening() { grep -q "@/tmp/.X11-unix/X$1\$" /proc/net/unix || [ -e "/tmp/.X11-unix/X$1" ]; }
    n=77
    while listening "$n"; do n=$((n + 1)); done
    Xvfb ":$n" -screen 0 1024x768x24 -nolisten tcp > "$DJS/run/xvfb.log" 2>&1 &
    XVFB_PID=$!
    for _ in $(seq 1 50); do listening "$n" && break; sleep 0.1; done
    if listening "$n" && kill -0 "$XVFB_PID" 2> /dev/null; then
        # The app opens ":0.0" whatever DISPLAY says: the shim takes that
        # connection to this display.
        XDISPLAY="-E DJSDEV_XDISPLAY=$n"
    else
        kill "$XVFB_PID" 2> /dev/null
        echo "Xvfb did not start (see $DJS/run/xvfb.log): using the display ${DISPLAY:-:0}" >&2
        XVFB_PID=
    fi
    flock -u 8
fi
WATCH_PID=
trap 'for p in $XVFB_PID $WATCH_PID; do kill "$p" 2> /dev/null; done' EXIT

# A stick's autoexec.bin. The unit opens it with its key through a loop
# device and mounts what it holds on /mnt/iso (decrypt_autoexec.sh). That
# needs root, so it is opened here, once, and init.sh runs its autoexec.sh as
# the unit would. It must hold an ISO 9660 file system, and a changed
# autoexec.bin is seen at the next start.
AUTO="$DJS/run/autoexec"
rm -rf "$AUTO" "$DJS/run/autoexec.iso"
mkdir -p "$AUTO" "$ROOT/mnt/iso"
if [ -f "$USB/autoexec.bin" ] && [ -z "${DJSDEV_APP:-}" ]; then
    if python3 "$REPO/tools/decrypt_upd.py" --raw "$USB/autoexec.bin" "$DJS/run/autoexec.iso" > /dev/null &&
        7z x -y -o"$AUTO" "$DJS/run/autoexec.iso" > /dev/null; then
        # As Linux shows a plain ISO 9660 disc: lower-case names, no ".1",
        # every file executable.
        for f in "$AUTO"/*; do
            n=$(basename "$f" | tr 'A-Z' 'a-z')
            n=${n%;1}
            [ "$f" = "$AUTO/$n" ] || mv "$f" "$AUTO/$n"
        done
        chmod -R u+rwx "$AUTO"
        echo "[djsemu] autoexec.bin on the USB drive: $(ls "$AUTO" | tr '\n' ' ')"
    else
        echo "[djsemu] autoexec.bin on the USB drive could not be opened (key? not ISO 9660?): ignored" >&2
        rm -rf "$AUTO"; mkdir -p "$AUTO"
    fi
    rm -f "$DJS/run/autoexec.iso"
fi

# What runs inside: init.sh, which stands in for the unit's start-up (the
# stick's autoexec, then the app), with a pidof and a killall that find the
# unit's programs under qemu. With extra qemu arguments (gdb), the app alone.
mkdir -p "$ROOT/opt/djsemu/bin"
install -m 755 "$REPO/scripts/guest/init.sh" "$ROOT/opt/djsemu/init.sh"
install -m 755 "$REPO/scripts/guest/linux612.sh" "$ROOT/opt/djsemu/linux612.sh"
install -m 755 "$REPO/scripts/guest/pidof" "$ROOT/opt/djsemu/bin/pidof"
install -m 755 "$REPO/scripts/guest/pidof" "$ROOT/opt/djsemu/bin/killall"
kill $(pids_of /opt/djsemu/init.sh) 2> /dev/null    # one left by a stopped emulator
if [ -n "${DJSDEV_APP:-}" ]; then
    # init.sh ends with the app, and the emulator with it.
    set -- /bin/sh /opt/djsemu/init.sh
    QARGS=
elif [ $# -eq 0 ]; then
    set -- /bin/sh /opt/djsemu/init.sh
    QARGS=
    # The emulator ends when the app has: none seen for 25 seconds, once
    # one has been (an autoexec may stop the app to start it again, which
    # on a cold or busy machine takes more than the five seconds it took
    # once: the emulator was then ended in the middle of the restart). A
    # boot menu from the stick (/tmp/bootmenu) counts as the app: it stops
    # the app and shows itself, for as long as the user takes.
    (
        seen=0
        gone=0
        while [ "$gone" -lt 25 ]; do
            sleep 1
            if [ -n "$(pids_of "$APP_PATTERN|/tmp/bootmenu/.*")" ]; then
                seen=1
                gone=0
            elif [ "$seen" = 1 ]; then
                gone=$((gone + 1))
            fi
        done
        kill $(pids_of /opt/djsemu/init.sh) 2> /dev/null
    ) &
    WATCH_PID=$!
else
    QARGS="$*"
    set -- "$APP"
fi

QENV="${TAG:+-E DJSDEV_TAG=$TAG }-E DISPLAY=${DISPLAY:-:0} -E HOME=/root -E PATH=/opt/djsemu/bin:/usr/bin:/bin:/usr/sbin:/sbin"
QENV="$QENV -E LD_LIBRARY_PATH=/usr/lib:/lib -E LD_PRELOAD=/opt/djsemu/libdjsdev.so -E DJSDEV_UNIT=${DJSDEV_UNIT:-djs1000} $XDISPLAY"
[ -z "${DJSDEV_APP:-}" ] || linux612_environment
[ -n "${DJSDEV_USB:-}" ] && QENV="$QENV -E DJSDEV_USB=$DJSDEV_USB"
[ -n "${DJSDEV_DIRECT:-}" ] && QENV="$QENV -E DJSDEV_DIRECT=$DJSDEV_DIRECT"
[ -n "${DJSDEV_IN_DELAY:-}" ] && QENV="$QENV -E DJSDEV_IN_DELAY=$DJSDEV_IN_DELAY"
for name in DJSDEV_INTERFACE DJSDEV_ADDRESS DJSDEV_NETMASK DJSDEV_BROADCAST DJSDEV_IFINDEX DJSDEV_TAP; do
    value=${!name:-}
    [ -z "$value" ] || QENV="$QENV -E $name=$value"
done
# The unit's console (its serial port), where a process started by a stick's
# autoexec may send its output: a file here, $DJS_HOME/run/console.log.
: > "$DJS/run/console.log"
# What the guest sees of the host: from, to, from, to... in the order they are put in place. /proc is a new one.
if [ -n "${DJSDEV_APP:-}" ]; then
    linux612_board
else
    BINDS=(/dev /dev "$DJS/run/console.log" /dev/console /proc /proc /sys /sys /tmp/.X11-unix /tmp/.X11-unix
        "$USB" /media/usb1/sda1 "$DATA" /root/data "$AUTO" /mnt/iso ${EMMC:+"$EMMC" /mnt/emmc})
fi
if [ -z "${DJS_PROOT:-}" ] && unshare -rmpf true 2> /dev/null; then
    # Without proot: a chroot in a user namespace of our own (no root needed), unless DJS_PROOT is set or user
    # namespaces are not allowed. proot stops the guest at every system call and the app makes very many: the app is
    # ready in 17 s here, against 45 s. The same places are bound. The
    # processes of the guest under qemu are the kernel's (binfmt_misc), and carry the tag in their environment.
    # The guest has a PID namespace of its own: its /proc shows only its processes, so what it stops by name (a boot
    # menu stopping the official app) is never another slot's. Its first process, bash, reaps the orphans, and the
    # whole guest ends with it.
    export ROOT QENV QARGS DJSDEV_TAG="${TAG:-}"
    mkdir -p "$ROOT/tmp/.X11-unix" "$ROOT/dev" "$ROOT/proc" "$ROOT/sys" "$ROOT/media/usb1/sda1" "$ROOT/root/data" "$ROOT/mnt/iso"
    install -m 755 "$(command -v qemu-arm-static)" "$ROOT/usr/bin/qemu-arm-static"
    timeout "$secs" unshare -rmpf --kill-child bash -c '
        while [ "$1" != -- ]; do
            if [ "$1" = /proc ]; then mount -t proc proc "$ROOT/proc"; else mount --rbind "$1" "$ROOT$2"; fi || exit 1
            shift 2
        done
        shift
        chroot "$ROOT" /bin/sh -c '"'"'cd /root/pdj && exec /usr/bin/qemu-arm-static $QENV $QARGS "$@"'"'"' sh "$@"
        exit $?
    ' sh "${BINDS[@]}" -- "$@"
else
    PROOT_BINDS=()
    for ((i = 0; i < ${#BINDS[@]}; i += 2)); do PROOT_BINDS+=(-b "${BINDS[i]}:${BINDS[i + 1]}"); done
    timeout "$secs" proot -q "qemu-arm-static $QENV $QARGS" -r "$ROOT" "${PROOT_BINDS[@]}" -w /root/pdj "$@"
fi
