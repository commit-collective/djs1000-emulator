#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Checks what the emulator gives an app built for Linux 6.12 (start.py --app), with an app made for it.

    DJS_SLOT=N DJS_PORT=P python tools/test_linux612.py [--unit djs1000|sp16]

It needs a slot of its own, builds tools/linux612/board.c in the backend (arm-linux-gnueabihf-gcc and its C library,
which the app brings along as a real one does) and puts it in the slot's stick, in apps/linux612-check.
"""
import os
import re
import shlex
import socket
import subprocess
import sys
import threading
import time

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, REPO)
from start import Emulator, take  # noqa: E402

APP = "linux612-check"
BUILD = """
set -e
APP="$DJS_HOME/usb/apps/%(app)s"
rm -rf "$APP" "$DJS_HOME/usb/data/%(app)s" "$DJS_HOME/usb/%(app)s-data"
mkdir -p "$APP/lib" "$APP/lib-soft"
arm-linux-gnueabihf-gcc -O2 -D_FORTIFY_SOURCE=2 -D_FILE_OFFSET_BITS=64 -D_TIME_BITS=64 -Wall -o "$APP/board" %(source)s
cp -L /usr/arm-linux-gnueabihf/lib/ld-linux-armhf.so.3 /usr/arm-linux-gnueabihf/lib/libc.so.6 "$APP/lib/"
arm-linux-gnueabi-gcc -O2 -U_FILE_OFFSET_BITS -U_TIME_BITS -Wall -o "$APP/pcm" %(pcm)s -Wl,--allow-shlib-undefined "$DJS_HOME/root/usr/lib/libasound.so.2"
cp -L /usr/arm-linux-gnueabi/lib/ld-linux.so.3 /usr/arm-linux-gnueabi/lib/lib{c,m,dl,rt,pthread}.so.* "$APP/lib-soft/"
cat > "$APP/start.sh" <<'EOF'
#!/bin/sh
./lib-soft/ld-linux.so.3 --library-path ./lib-soft:/usr/lib ./pcm
exec ./lib/ld-linux-armhf.so.3 --library-path ./lib ./board "$@"
EOF
printf 'name=Check\\r\\nkernel=%(kernel)s\\r\\nexe=start.sh\\r\\nargs=one *\\r\\nenv=CHECK_DIR=${APP_DIR}\\r\\n%(data)s' > "$APP/app.ini"
"""


def read_link(link, got):
    """Reads the deck link until it closes, and notes the app's lamps and its white screen in `got`."""
    buf = b""
    while True:
        try:
            part = link.recv(65536)
        except OSError:
            return
        if not part:
            return
        buf += part
        while len(buf) >= 8:
            kind = chr(buf[0])
            rows, width = buf[4] | buf[5] << 8, buf[6] | buf[7] << 8
            need = 8 + (rows * width * 4 if kind in "SA" else 128 if kind == "L" else buf[2] | buf[3] << 8)
            if len(buf) < need:
                break
            if kind == "L":
                got["lamps"] |= buf[16] == 0xA5
            elif kind == "S" and rows > 1:
                got["screen"] |= buf[8 + (width + 1) * 4:][:3] == b"\xff" * 3    # the app's picture starts at (1, 1)
            buf = buf[need:]


def main():
    args = sys.argv[1:]
    unit = take(args, "--unit", "djs1000")
    if not os.environ.get("DJS_SLOT"):
        sys.exit("set DJS_SLOT to a free slot (and DJS_PORT)")
    emu = Emulator(os.environ.get("DJS_WSL_DISTRO"), 7310, unit=unit, app=APP)
    emu.manage_bench = False
    failed = []

    def check(what, ok):
        print(("ok      " if ok else "FAILED  ") + what, flush=True)
        if not ok:
            failed.append(what)

    def build(kernel):
        # One unit's app names its data folder, the other's leaves it to the default.
        home = APP + "-data" if unit == "sp16" else "data/" + APP
        data = "env=CHECK_HOME=/mnt/sp16/%s\\r\\n" % home + ("data=%s\\r\\n" % home if unit == "sp16" else "")
        sources = emu.repo() + "/tools/linux612/"
        code, out = emu.sh(BUILD % {"app": APP, "kernel": kernel, "data": data,
                                    "source": shlex.quote(sources + "board.c"), "pcm": shlex.quote(sources + "pcm.c")})
        if code:
            sys.exit("the check's app was not built:\n" + out)

    def log():
        return emu.sh('cat "$DJS_HOME/run/emulator.log"')[1]

    def until(text, seconds=20):
        end = time.time() + seconds
        while time.time() < end:
            found = log()
            if re.search(text, found, re.M):
                return found
            time.sleep(0.3)
        return None

    def launch(*more):
        return subprocess.run([sys.executable, os.path.join(REPO, "start.py"), "--unit", unit, "--no-deck",
                               "--no-bench"] + list(more), stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)

    if emu.starting():
        sys.exit("this slot is in use")
    emu.ensure_home()
    build("stock")
    run = launch("--app", APP)
    check("an app for the unit's own kernel is refused", run.returncode and "no kernel=6.12" in run.stdout)
    build("6.12")
    try:
        run = launch("--app", APP)
        if run.returncode:
            sys.exit(run.stdout + log())
        check("the app starts", until("^ready") is not None)
        for line in re.findall("^(?:ok|FAILED) .*", log(), re.M):
            check(line.split(" ", 1)[1], line.startswith("ok"))
        check("status names it", APP in launch("status").stdout)
        check("a second start is refused", launch("--app", APP).returncode != 0)
        link = socket.create_connection(("127.0.0.1", emu.port), timeout=5)
        link.settimeout(None)
        got = {"lamps": False, "screen": False}
        threading.Thread(target=read_link, args=(link, got), daemon=True).start()    # a deck that does not read is dropped
        end = time.time() + 10
        while time.time() < end and not all(got.values()):
            time.sleep(0.1)
        check("the deck gets the lamps", got["lamps"])
        check("the deck gets the screen", got["screen"])
        for at in range(128):
            link.sendall(b"strip %d\n" % at)
            time.sleep(0.05)
        link.sendall(b"strip -1\n")
        found = until(r"^strip 127 [\s\S]*^strip -1 ", 10) or log()
        seen = [(int(a), int(b)) for a, b in re.findall(r"^strip (-?\d+) (\d+)$", found, re.M)]
        wrong = [at for at in range(128) if at not in [p for p, _ in seen]]
        check("the strip, over its whole length" + (" (missed %s)" % wrong if wrong else ""), not wrong)
        check("a finger covers one to three electrodes", all(1 <= n <= 3 for p, n in seen if p >= 0))
        check("a finger lifted", bool(seen) and seen[-1][0] == -1)
        link.sendall(b"bit 2 2 1\n")
        check("the stop button ends the app", until("^stopped") is not None)
        link.close()
        end = time.time() + 10
        while emu.starting() and time.time() < end:
            time.sleep(0.3)
        check("the emulator ends with it", not emu.starting())
        check("the unit's own loader is untouched",
              "none" not in emu.sh('readlink "$DJS_HOME/root/lib/ld-linux.so.3"')[1])
    finally:
        emu.stop()
    print("%d failed" % len(failed) if failed else "all passed")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
