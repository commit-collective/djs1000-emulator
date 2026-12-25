#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Starts the sampler emulator, then the virtual deck. Closing the deck
stops the emulator.

    python start.py [options] [deck options]      (start.cmd / start.sh do the same)
    python start.py stop                          stop a running emulator
    python start.py status                        say whether one is running

  --unit NAME           djs1000 (default) or sp16
  --app ID              run the stick's app ID (apps/ID/app.ini), built for
                        Linux 6.12, in place of the official app
  --keep                leave the emulator running when the deck is closed
  --no-deck             start the emulator only (and leave it running)
  --window              show the app's own window too (it is hidden when Xvfb is
                        installed: the deck shows its screen)
  --distro NAME         the WSL distribution to run it in (default: $DJS_WSL_DISTRO,
                        else WSL's default one)
  --port N              the deck link's port (default 7310)
  --no-bench            do not start or attach to Deckbench (with a DJ adapter,
                        the one that watches it is left out too)
  --bench-url URL       use an existing bench without starting or stopping it
  --install-bench       install and start Deckbench in the backend if needed
  --network-picker      choose a backend network adapter before starting
  --network NAME@IPv4   select an adapter/address, or default for local testing

Anything else goes to the deck (app/virtual_djs.py), whose options are listed
below (--help here prints them too).

On Windows the emulator runs in WSL (scripts/run.sh, set up once with
scripts/setup.sh) and the deck here. On Linux both run here. An emulator that
is already running is used as it is, and then left running. Its output goes
to run/emulator.log inside the selected unit's data folder.
"""
import os
import json
import re
import shlex
import socket
import subprocess
import sys
import time
from app.bench import request as bench_request, slot_ports
from app.network_picker import query as network_query
from tools.storage import backend_shell, windows_home_override

REPO = os.path.dirname(os.path.abspath(__file__))
FEED = "127.0.0.1:7330"                 # where the emulator sends its copy of the link, for a Deckbench that watches it
AUDIO_PORT = 7320                       # where deckbench serves its decks' sound (the deck's --input-tcp takes it)
WINDOWS = os.name == "nt"
# Several emulators can run at once, each in a slot (DJS_SLOT=N in the environment of whatever starts them, as the
# tests' runner does). Each slot has its own data folder and deck link port (DJS_PORT, 7310 + N).
# DJSDEV_TAG=sN lets it find and stop its own processes. Without a slot the launcher uses port 7310.


with open(os.path.join(REPO, "scripts", "guest-pids.sh"), encoding="utf-8") as _pid_file:
    PIDS = _pid_file.read()
with open(os.path.join(REPO, "scripts", "unit.sh"), encoding="utf-8") as _unit_file:
    UNIT_PATHS = _unit_file.read()


def bench_address(rows, environment):
    """An address of this computer on the chosen DJ adapter's network other than the emulator's, for its bench: a row
    of network_backend's list, the same adapter's first, or None. A bench on the emulator's own address would take
    what players send to that address (master hand-off, sync, status): a socket bound to the address gets it before
    the emulator's, bound to any."""
    import ipaddress
    try:
        network = ipaddress.IPv4Interface('%s/%s' % (environment['DJSDEV_ADDRESS'], environment['DJSDEV_NETMASK'])).network
    except (KeyError, ValueError):
        return None
    others = [row for row in rows if row.get('address') != environment['DJSDEV_ADDRESS']
              and row.get('broadcast') and ipaddress.IPv4Address(row['address']) in network]
    others.sort(key=lambda row: row.get('interface') != environment.get('DJSDEV_INTERFACE'))
    return others[0] if others else None


class Emulator:
    def __init__(self, distro, port, window=False, env="", unit="djs1000", app=None):
        self.distro = distro
        self.port = port
        self.window = window
        self.manage_bench = True
        self.bench_setup = None
        self.network = {}                # the chosen DJ adapter (DJSDEV_* values), empty for local testing
        self.bench_row = None            # another address of that network, for a bench that watches it (see bench_address)
        self.env = env                   # more environment for run.sh: "NAME=value ..."
        slot = os.environ.get("DJS_SLOT", "")
        self.audio_port, feed_port = slot_ports(slot)
        self.feed = "127.0.0.1:%d" % feed_port
        self.tag = "s" + slot if slot != "" else ""
        if os.environ.get("DJS_PORT"):
            self.port = int(os.environ["DJS_PORT"])
        # What runs the guest (proot, or a chroot, see scripts/run.sh) shows the program in its command line. A slot's
        # processes are told from the others' by DJSDEV_TAG in their environment (every process of the guest has it).
        override = windows_home_override() if WINDOWS and not self.tag else ''
        self.prelude = f'export DJSDEV_UNIT={shlex.quote(unit)}\n' + override + UNIT_PATHS + '\n'
        if self.tag:
            self.prelude += (f'DJS="$(preferred_home "$DEFAULT_HOME-{self.tag}" "$LEGACY_HOME-{self.tag}")"\n'
                             f'export DJSDEV_TAG={self.tag}\n')
        self.prelude += 'export DJS_HOME="$DJS"\n'
        self.prelude += PIDS
        self.running_cmd = '[ -n "$(pids_of "$APP_PATTERN")" ]'
        # A session is up once the app runs, or a boot menu from the stick (or what it started) runs in its place.
        self.session_cmd = '[ -n "$(pids_of "$APP_PATTERN|/tmp/bootmenu/.*")" ]'
        # The app, or the start-up before it (a stick's autoexec runs first).
        self.starting_cmd = '[ -n "$(pids_of "$APP_PATTERN|/opt/djsemu/init.sh")" ]'
        if app:
            # The stick's app for Linux 6.12: init.sh runs it, and ends with it (scripts/guest/linux612.sh).
            self.env += " DJSDEV_APP=" + shlex.quote(app)
            self.session_cmd = self.starting_cmd
        if os.environ.get("DJS_PROOT"):
            self.env += " DJS_PROOT=1"       # proot in place of a chroot, see scripts/run.sh
        if os.environ.get("DJS_FAST_BOOT"):
            self.env += " DJSDEV_DIRECT=1"   # see scripts/guest/init.sh
        if os.environ.get("DJS_INPUT_DELAY"):
            self.env += " DJSDEV_IN_DELAY=%d" % int(os.environ["DJS_INPUT_DELAY"])   # a steady LINE IN, in frames
        if os.environ.get("DJS_EMMC"):
            self.env += ' DJS_EMMC=' + shlex.quote(os.environ["DJS_EMMC"])   # the unit's internal storage: a folder in WSL, see scripts/run.sh
        other_app = "EP113_Main_R" if unit == "sp16" else "EP085_Main_R"
        other_unit = "djs1000" if unit == "sp16" else "sp16"
        self.other_running_cmd = (f'[ -n "$(pids_of "(/root/pdj/|[.]/){other_app}")" ]'
                                  f' || [ "$(guest_init_unit)" = {other_unit} ]')
        self._repo = None

    def shell_command(self):
        return backend_shell(WINDOWS, self.distro)

    def sh(self, script):
        """Runs a bash script where the emulator lives. (exit code, output)."""
        try:
            p = subprocess.run(self.shell_command(), input=(self.prelude + script).encode(), stdout=subprocess.PIPE,
                               stderr=subprocess.STDOUT)
        except FileNotFoundError:
            sys.exit("wsl.exe not found: the emulator needs WSL2 (see README.md)" if WINDOWS
                     else "bash not found")
        return p.returncode, p.stdout.decode("utf-8", "replace").replace("\x00", "").strip()

    def repo(self):
        """This repository's path as the emulator's side sees it."""
        if self._repo is None:
            if WINDOWS:
                code, out = self.sh("wslpath -a %s" % shlex.quote(REPO.replace("\\", "/")))
                if code or not out.startswith("/"):
                    sys.exit("WSL did not answer (%s). Is a distribution installed?" % (out or code))
                self._repo = out.splitlines()[-1]
            else:
                self._repo = REPO
        return self._repo

    def usb(self):
        """The USB folder as this side can open it (on Windows, a path into
        WSL), or None."""
        code, out = self.sh("""
%s
D="${DJS_USB:-$DJS_HOME/usb}"
[ -d "$D" ] || exit 1
%s
""" % ("export " + self.env if self.env else "", 'wslpath -w "$D"' if WINDOWS else 'echo "$D"'))
        return out.splitlines()[-1] if not code and out else None

    def modlist(self):
        """The list of mods of the patch on the USB drive (modlist.txt, in the folder the emulator opened the patch
        in) as this side can open it, or None if the patch has none."""
        code, out = self.sh("""
%s
F="$DJS_HOME/run/autoexec/modlist.txt"
[ -f "$F" ] || exit 1
%s
""" % ("export " + self.env if self.env else "", 'wslpath -w "$F"' if WINDOWS else 'echo "$F"'))
        return out.splitlines()[-1] if not code and out else None

    def bench_script(self):
        """Start Deckbench using the active backend and DJ network settings."""
        override = os.environ.get("DECKBENCH")
        here = override or os.path.join(os.path.dirname(REPO), "deckbench")
        source = ''
        if override or os.path.isfile(os.path.join(here, "deckbench", "cli.py")):
            if WINDOWS:
                code, out = self.sh("wslpath -a %s" % shlex.quote(here.replace("\\", "/")))
                if code or not out.startswith("/"):
                    raise ValueError("Could not locate the Deckbench checkout in the backend")
                here = out.splitlines()[-1]
            source = ' --repo ' + shlex.quote(os.path.abspath(here) if not WINDOWS else here)
        observe = ''
        if self.network.get('DJSDEV_INTERFACE'):         # a real link: a bench that only watches it, no simulated decks
            row = self.bench_row
            if row:                                 # a second address: a bench of its own there
                observe = ' --observe ' + ' '.join(shlex.quote(str(row[key])) for key in ('address', 'netmask', 'broadcast'))
            else:                                   # else through the emulator's copy of the link (DJSDEV_TAP)
                observe = ' --feed ' + self.feed
        return 'python3 %s ensure --run "$DJS_HOME/run" --data "$DJS_STORAGE/deckbench" --audio-port %d%s%s' % (
            shlex.quote(self.repo() + '/tools/bench_process.py'), self.audio_port, source, observe)

    def deckbench(self, install=False):
        """Return the browser URL, or record the reason the bench could not start."""
        try:
            script = self.bench_script()
            self.bench_setup = [self.shell_command(), self.prelude + script]
            code, out = self.sh(script + (' --install' if install else ''))
        except ValueError as error:
            self.bench_why = str(error)
            return None
        lines = out.splitlines()
        if code or not lines or not lines[-1].startswith("http"):
            self.bench_why = out or "deckbench did not start (see deckbench.log in the emulator's run folder)."
            return None
        for line in lines[:-1]:
            print(line, file=sys.stderr)
        return lines[-1]

    def network_command(self):
        code, home = self.sh('printf "%s\\n" "$DJS_HOME"')
        if code or not home.startswith('/'):
            raise ValueError('Could not locate the backend home for network settings')
        command = ['python3', self.repo() + '/tools/network_backend.py', '--home', home.splitlines()[-1]]
        return (['wsl.exe'] + (['-d', self.distro] if self.distro else []) + ['--'] + command) if WINDOWS else command

    def configure_network(self, command):
        environment = network_query(command, 'environment')        # every name, empty when none is chosen
        self.network = dict(environment)
        self.bench_row = None
        if environment.get('DJSDEV_INTERFACE'):
            try:
                self.bench_row = bench_address(network_query(command, 'list').get('interfaces', []), environment)
            except (OSError, ValueError, subprocess.SubprocessError):
                self.bench_row = None                                # no bench then, the emulator still starts
        self.env += ''.join(' %s=%s' % (key, shlex.quote(value)) for key, value in environment.items())
        return bool(environment.get('DJSDEV_INTERFACE'))

    def network_matches(self, command):
        code, pid = self.sh('pids_of "$APP_PATTERN" | head -1')
        return not code and pid.isdecimal() and network_query(command, 'matches', pid)

    def clock_fought(self):
        """Whether two services keep WSL's clock: WSL itself (to Windows' clock) and the distribution's
        systemd-timesyncd (to an internet server). When Windows' clock and the server's are apart they pull it to and
        fro, running it some 7 % slow or fast for seconds and stepping it by up to a second: the app's time, and a DJS
        synced to a player, swing with it. Only in WSL: on Linux the service is the only one."""
        if not WINDOWS:
            return False
        code, out = self.sh("systemctl is-active systemd-timesyncd 2> /dev/null")
        return out.strip().splitlines()[-1:] == ["active"]

    def feeds(self):
        """Whether the running emulator sends its copy of the link (it was started with DJSDEV_TAP)."""
        code, pid = self.sh('pids_of "$APP_PATTERN" | head -1')
        if code or not pid.isdecimal():
            return False
        return self.sh("tr '\\0' '\\n' < /proc/%s/environ | grep -q '^DJSDEV_TAP='" % pid)[0] == 0

    def running(self):
        return self.sh(self.running_cmd)[0] == 0

    def other_running(self):
        return self.sh(self.other_running_cmd)[0] == 0

    def starting(self):
        return self.sh(self.starting_cmd)[0] == 0

    # The copy of a slot's home (see ensure_home), for a shell that holds the slot's lock: 0 when the slot is complete,
    # 1 (with what failed) when not.
    SEED = """
# A copy that stopped part way leaves .slot-copying behind, and is done again (the app alone does not make a slot).
[ -x "$DJS_HOME/root/root/pdj/$APP_NAME" ] && [ ! -e "$DJS_HOME/.slot-copying" ] && exit 0
if [ ! -x "$BASE_HOME/root/root/pdj/$APP_NAME" ]; then
    # A copy left part way cannot be finished without the unit's home. Without either, run.sh says what is missing.
    [ -e "$DJS_HOME/.slot-copying" ] || exit 0
    echo "$DJS_HOME was not copied completely and $BASE_HOME has no installation to finish it from (run scripts/setup.sh)"
    exit 1
fi
mkdir -p "$DJS_HOME"
: > "$DJS_HOME/.slot-copying"
if [ -e "$BASE_HOME/aes256.key" ]; then
    cp -a "$BASE_HOME/aes256.key" "$DJS_HOME/" 2> /dev/null
    cmp -s "$BASE_HOME/aes256.key" "$DJS_HOME/aes256.key" || {
        echo "could not copy the key to $DJS_HOME: the next start copies again"; exit 1; }
fi
if command -v rsync > /dev/null; then rsync -a "$BASE_HOME/root/" "$DJS_HOME/root/" 2> /dev/null
else cp -a "$BASE_HOME/root" "$DJS_HOME/" 2> /dev/null; fi
# Placeholders the guest must not read (mode 000, such as etc/ld.so.preload) cannot be copied: the same, empty.
(cd "$BASE_HOME/root" && find . ! -perm -u=r 2> /dev/null) | while IFS= read -r p; do
    if [ -d "$BASE_HOME/root/$p" ]; then mkdir -p "$DJS_HOME/root/$p"; else : > "$DJS_HOME/root/$p"; fi
    chmod 000 "$DJS_HOME/root/$p"
done
# Done once the slot holds every name the unit's home has, each readable file at its size (the copy's exit codes
# count the placeholders as errors, and a file cut short keeps its name).
listing() { cd "$1" && find . -type f -perm -u=r -printf '%p f %s\\n' -o -printf '%p %y\\n' 2> /dev/null | sort | cksum; }
if [ "$(listing "$BASE_HOME/root")" = "$(listing "$DJS_HOME/root")" ]; then
    rm -f "$DJS_HOME/.slot-copying"
else
    echo "the copy of $BASE_HOME/root to $DJS_HOME is not complete (is the disk full?): the next start copies again"
    exit 1
fi
"""

    def ensure_home(self):
        """The slot's home, made from the selected unit home the first time (the unit's root file system and the key: 250 MB).
        Under the slot's lock: busy, another launch has the slot, and start() copies again under the lock it takes."""
        if self.tag:
            code, out = self.sh('exec 7> "/tmp/.djsemu-slot-${DJSDEV_TAG:-main}.lock"\nflock -n 7 || exit 0\n(' +
                                self.SEED + ')')
            if code:
                sys.exit(out.strip())

    def stale(self):
        """Whether the running emulator started before the shim's source (or
        a script that builds it) last changed: it still has the old shim."""
        return self.sh("""
PID=$(pids_of "$APP_PATTERN" | head -1)
[ -n "$PID" ] && { [ %s/shim/djsdev.c -nt "/proc/$PID" ] || [ %s/shim/network.h -nt "/proc/$PID" ] || [ %s/shim/linux612.h -nt "/proc/$PID" ] || [ %s/scripts/run.sh -nt "/proc/$PID" ]; }
""" % ((shlex.quote(self.repo()),) * 4))[0] == 0

    def start(self):
        seed = "(" + self.SEED + ") || exit 76" if self.tag else ""
        code, out = self.sh("""
RUN="$DJS_HOME/run"
# The slot's lock, taken here and handed to the runner (scripts/run.sh), which holds it with its guest: a slot in use
# is told before its log is touched, and whatever runs in the slot from now on is this launch's.
exec 7> "/tmp/.djsemu-slot-${DJSDEV_TAG:-main}.lock"
flock -n 7 || { echo "slot ${DJSDEV_TAG:-main} is in use by another emulator"; exit 75; }
# A slot is checked (and copied if need be) under the same lock, which it keeps until its runner has it.
%s
mkdir -p "$RUN"
DJSEMU_SLOT_LOCK=7 DJSDEV_PORT=%d DJS_WINDOW=%s %s setsid nohup bash %s/scripts/run.sh 0 > "$RUN/emulator.log" 2>&1 < /dev/null &
runner=$!
for i in $(seq 1 360); do
    kill -0 "$runner" 2>/dev/null || break
    %s && exit 0
    sleep 0.5
done
if ! kill -0 "$runner" 2>/dev/null; then
    wait "$runner"; [ $? = 75 ] && { tail -n 1 "$RUN/emulator.log"; exit 75; }
fi
kill -0 "$runner" 2>/dev/null && echo "no app or boot menu after 3 minutes"
kill -TERM -- "-$runner" 2>/dev/null || true
tail -n 15 "$RUN/emulator.log"; exit 1
""" % (seed, self.port, "1" if self.window else "", self.env, shlex.quote(self.repo()), self.session_cmd))
        if code == 76:                  # the slot could not be copied: nothing was started
            sys.exit(out.strip())
        if code == 75:                  # another launch has the slot: its processes are not this one's to stop
            sys.exit("the emulator did not start: " + out.strip())
        if code:
            self.stop()
            sys.exit("the emulator did not start:\n" + out)

    def stop(self):
        # A slot ends its own processes only (they carry its tag). The bench is the network tests', started by the
        # one that needs it.
        # A slot ends what carries its tag (everything of its guest, and what runs it). Without a slot, the app and
        # the guest's processes as before (the bench too).
        if self.manage_bench:
            self.sh('python3 %s stop --run "$DJS_HOME/run"' %
                    shlex.quote(self.repo() + '/tools/bench_process.py'))
        self.sh("""
if [ -n "${DJSDEV_TAG:-}" ]; then
    for i in 1 2 3; do
        for f in $(grep -laP "DJSDEV_TAG=$DJSDEV_TAG\\x00" /proc/[0-9]*/environ 2> /dev/null); do
            p=${f#/proc/}; p=${p%%/environ}
            [ "$p" = "$$" ] || kill -9 "$p" 2> /dev/null
        done
        sleep 0.3
    done
else
    kill $(pids_of "$APP_PATTERN") $(pids_of /opt/djsemu/init.sh) 2> /dev/null
    for i in 1 2 3 4 5 6 7 8 9 10; do %s || break; sleep 0.3; done
    kill -9 $(pids_of "$APP_PATTERN") $(pids_of /opt/djsemu/init.sh) 2> /dev/null
    # What is left of the guest, such as a stick's script started on its own: every process with the empty tag.
    for f in $(grep -laP "(?:^|\\x00)DJSDEV_TAG=\\x00" /proc/[0-9]*/environ 2> /dev/null); do
        p=${f#/proc/}; p=${p%%/environ}
        [ "$p" = "$$" ] || kill -9 "$p" 2> /dev/null
    done
fi
true
""" % self.running_cmd)

    def alive(self, seconds=6):
        """Whether the app is really running: its sound arrives on the deck
        link all the time, even when silent. A process can be there and the
        app be stuck (its own window was closed, say)."""
        try:
            sock = socket.create_connection(("127.0.0.1", self.port), timeout=2)
        except OSError:
            return False
        end = time.time() + seconds
        buf = b""
        try:
            while time.time() < end:
                sock.settimeout(max(0.1, end - time.time()))
                part = sock.recv(65536)
                if not part:
                    return False
                buf += part
                # Walk the messages until the sound: 'S' rows of the screen, 'L' lamps, and 'M' MIDI, 'T' status and
                # 'P' project text, whose length is in bytes 2-3.
                while len(buf) >= 8:
                    kind, rows, width = buf[0], buf[4] | buf[5] << 8, buf[6] | buf[7] << 8
                    length = buf[2] | buf[3] << 8
                    if kind == ord("A"):
                        return True
                    if kind == ord("S"):
                        need = 8 + rows * width * 4
                    elif kind == ord("L"):
                        need = 8 + 128
                    elif kind in (ord("M"), ord("T"), ord("P")):
                        need = 8 + length
                    else:
                        return False
                    if len(buf) < need:
                        break
                    buf = buf[need:]
        except OSError:
            pass
        finally:
            sock.close()
        return False

    def log_tail(self):
        return self.sh('tail -n 15 "$DJS_HOME/run/emulator.log"')[1]

    def wait(self, seconds=120):
        """Waits for the deck link to answer."""
        end = time.time() + seconds
        while time.time() < end:
            try:
                socket.create_connection(("127.0.0.1", self.port), timeout=1).close()
                return True
            except OSError:
                time.sleep(1)
                if self.sh(self.starting_cmd)[0]:
                    break
        return False


def take(args, name, default=None):
    """Removes every `name VALUE` and `name=VALUE` from args and returns the last VALUE, as a command line reads."""
    value, i = default, 0
    while i < len(args):
        if args[i] == name:
            if i + 1 >= len(args):
                sys.exit(f"{name} needs a value")
            value = args[i + 1]
            del args[i:i + 2]
        elif args[i].startswith(name + "="):
            value = args.pop(i)[len(name) + 1:]
        else:
            i += 1
    return value


def flag(args, name):
    if name in args:
        args.remove(name)
        return True
    return False


def deck_help():
    """The deck's own help, after this one: what it takes is what start.py passes on."""
    deck = os.path.join(REPO, "app", "virtual_djs.py")
    run = subprocess.run([sys.executable, deck, "--help"], stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                         env=dict(os.environ, PYGAME_HIDE_SUPPORT_PROMPT="1"))
    print("Deck options (python app/virtual_djs.py --help, the same):\n")
    if run.returncode:
        print("  (the deck needs pygame-ce and Pillow to say: %s -m pip install -r requirements.txt)" % os.path.basename(sys.executable))
    else:
        print(run.stdout.rstrip())


def main():
    args = sys.argv[1:]
    if "-h" in args or "--help" in args:
        print(__doc__)
        deck_help()
        return 0
    app = take(args, "--app")
    if app is not None and not re.fullmatch("[a-z0-9_-]{1,32}", app):
        sys.exit("--app takes the name of a folder in the stick's apps folder (a-z, 0-9, _ and -)")
    unit = take(args, "--unit", os.environ.get("DJSDEV_UNIT", "djs1000"))
    if unit not in ("djs1000", "sp16"):
        sys.exit("--unit must be djs1000 or sp16")
    try:
        emu = Emulator(take(args, "--distro", os.environ.get("DJS_WSL_DISTRO")),
                       int(take(args, "--port", "7310")), flag(args, "--window"), unit=unit, app=app)
    except ValueError as error:
        sys.exit(str(error))
    keep, no_deck = flag(args, "--keep"), flag(args, "--no-deck")
    network_picker = flag(args, '--network-picker')
    network_choice = take(args, '--network')
    no_bench = flag(args, "--no-bench")
    bench_url = take(args, "--bench-url")
    if no_bench and bench_url is not None:
        sys.exit('--no-bench and --bench-url cannot be combined')
    legacy_bench = take(args, '--bench')
    if legacy_bench is not None:
        if no_bench or bench_url is not None:
            sys.exit('--bench cannot be combined with --no-bench or --bench-url')
        bench_url = legacy_bench
    install_bench = flag(args, '--install-bench')
    if install_bench and (no_bench or bench_url is not None):
        sys.exit('--install-bench cannot be combined with --no-bench or --bench-url')
    if bench_url:
        try:
            bench_request(bench_url, 'api/state')
        except ValueError as error:
            sys.exit(str(error))
    if "--list-audio" not in args and emu.other_running():
        sys.exit("The other unit is running in this slot. Select that unit to stop it first.")
    if args[:1] == ["stop"]:
        was = emu.starting()
        emu.stop()
        print("Emulator stopped." if was else "No emulator was running.")
        return 0
    if args[:1] == ["status"]:
        guest_app = emu.sh("guest_app")[1]
        if guest_app:
            print("The emulator is running %s from the stick, on Linux 6.12." % guest_app)
        elif not emu.running():
            if emu.sh(emu.session_cmd)[0] == 0:
                print("The emulator is running a boot menu from the stick, or an app it started.")
            elif emu.starting():
                print("The emulator is waiting for the official application.")
            else:
                print("The emulator is not running.")
        elif emu.alive():
            print("The emulator is running.")
        else:
            print("The emulator is running but not answering (start.py will restart it).")
        return 0
    if "--list-audio" in args:
        return subprocess.call([sys.executable, os.path.join(REPO, "app", "virtual_djs.py")] + args)
    if app and emu.starting():
        sys.exit("An emulator is already running. Run start.py stop first, then start the app.")
    emu.manage_bench = not no_bench and bench_url is None
    if not no_deck or network_picker:
        os.environ.setdefault("PYGAME_HIDE_SUPPORT_PROMPT", "1")
        try:
            import PIL  # noqa: F401
            import pygame  # noqa: F401
        except ImportError as e:
            sys.exit(f"the deck needs pygame-ce and Pillow ({e}):\n"
                     f"  {os.path.basename(sys.executable)} -m pip install -r requirements.txt")

    def say(text, end="\n"):
        print(text, end=end, flush=True)

    try:
        network_command = emu.network_command()
        if network_choice is not None:
            if network_choice == 'default':
                network_query(network_command, 'select')
            else:
                name, separator, address = network_choice.rpartition('@')
                if not separator:
                    sys.exit('--network needs NAME@IPv4 or default')
                network_query(network_command, 'select', name, address)
        if network_picker:
            from app.network_picker import choose
            if not choose(network_command):
                return 0
        physical_network = emu.configure_network(network_command)
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        sys.exit(str(error))
    if emu.clock_fought():
        say("WSL's clock is kept by WSL and by systemd-timesyncd at once, which pull it to and fro: the app's time "
            "swings, and so does a DJS synced to a player. Leave it to WSL, once, in WSL: "
            "sudo systemctl disable --now systemd-timesyncd (docs/running.md).")
    if physical_network and emu.manage_bench:
        if emu.bench_row:
            say('DJ adapter chosen: the emulator joins your players. Its Deckbench only watches that network, from %s '
                '(a second address of the adapter), with no simulated decks. --no-bench leaves it out.'
                % emu.bench_row['address'])
        else:
            # On the emulator's own address a bench would take the players' messages meant for the DJS: it watches
            # through the emulator's copy of the link instead, and binds nothing of it
            emu.env += ' DJSDEV_TAP=' + emu.feed
            say("DJ adapter chosen: the emulator joins your players. Its Deckbench watches the link through the "
                "emulator, which passes it a copy of what it hears and sends: it shows the DJS and your players, and "
                'takes nothing meant for the DJS. It presses no buttons on them: give the adapter a second address for '
                'that (docs/running.md). --no-bench leaves it out.')
    official_running = emu.running()
    ours = not official_running and not emu.starting()
    if official_running and not emu.network_matches(network_command):
        sys.exit('Network selection changed. Save your project, run start.py stop, then start again.')
    if official_running and not emu.alive():
        say("An emulator is running but not answering. Restarting it.")
        emu.stop()
        ours = True
    elif official_running and emu.stale():
        say("The running emulator is older than its shim (shim/djsdev.c changed). Restarting it.")
        emu.stop()
        ours = True
    if official_running and not ours and 'DJSDEV_TAP=' in emu.env and not emu.feeds():
        say("The running emulator was started without its copy of the link, so Deckbench will show no device. Save "
            "your project, run start.py stop, then start again.")
    if ours:
        say("Starting the emulator...", end=" ")
        began = time.time()
        emu.start()
        if not emu.wait():
            print("failed")
            tail = emu.log_tail()
            emu.stop()
            sys.exit("The emulator did not answer on port %d. The end of its log:\n%s"
                     % (emu.port, tail))
        print("ready (%.0fs)." % (time.time() - began))
    else:
        say("Using the emulator that is already running.")
    if no_deck:
        say("Emulator left running. Stop it with start.py --unit %s stop." % unit)
        if install_bench:
            bench = emu.deckbench(install=True)
            say("Deckbench: " + (bench or emu.bench_why))
            return 0 if bench else 1
        return 0
    say("Deck open. " + ("" if app else "The app takes about half a minute to start. ") + "Close the deck to quit.")
    try:
        usb, modlist = emu.usb(), emu.modlist()
        bench = '' if no_bench else bench_url if bench_url is not None else emu.deckbench(install=install_bench)
        if bench:
            say("Pro DJ Link decks (deckbench): %s" % bench)
        else:
            say("No Deckbench, as asked: only real players on the network are seen." if no_bench or bench_url == '' else
                "No Deckbench: %s" % emu.bench_why)
        bench_setup = ['--bench-setup', json.dumps(emu.bench_setup)] if emu.bench_setup else []
        code = subprocess.call([sys.executable, os.path.join(REPO, "app", "virtual_djs.py"),
                                "--unit", unit, "--port", str(emu.port), "--bench", bench or '',
                                '--network-command', json.dumps(network_command)] + (["--usb", usb] if usb else [])
                                + (["--modlist", modlist] if modlist else []) + bench_setup + args)
    except KeyboardInterrupt:
        code = 130
    if ours and not keep:
        emu.stop()
        say("Deck closed. Emulator stopped.")
    else:
        say("Emulator left running. Stop it with start.py --unit %s stop." % unit)
    return code


if __name__ == "__main__":
    sys.exit(main())
