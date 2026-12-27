# SPDX-License-Identifier: GPL-2.0-or-later
"""The link to the running app: the djsdev shim's TCP port (shim/djsdev.c,
"The virtual deck's link").

Out: the shim's command lines (bit, enc, pad, touch ...). In, each with an
8-byte header: 'S' rows of the screen that changed, 'L' the 128-byte frame
the app sends its panel, which holds the lamps, 'A' an output's sound, 'P' the
project file opened last, 'T' a status line, 'M' what the app sends to the
DIN MIDI output.
Toolkit-free. The window polls take() for what has arrived, and the sound
goes straight to the `audio` callable as (output, data), output 0 the master
and 1 the headphones, from this module's thread. send_input() sends the
input's sound the other way.

Nothing that calls it waits for the network: each connection has a thread that
sends. The connection can also die without a word (WSL's relay to Windows does
not always pass on that the shim closed it), so the shim is asked for its status
line every second, and one that has answered and then says nothing for a while
is connected to again.
"""

import collections
import socket
import struct
import sys
import threading
import time


class _Sender:
    """What waits to go out on one connection, and the thread that sends it."""

    INPUT_MOST = 44100 * 4 // 2          # bytes of input sound waiting: half a second, then the new is dropped

    def __init__(self, sock, ask_every):
        self._sock = sock
        self._ask_every = ask_every
        self._ready = threading.Condition()
        self._waiting = collections.deque()      # (bytes, whether it is input sound)
        self._input = 0                          # bytes of input sound in it
        self._sending = False
        self._open = True
        threading.Thread(target=self._run, daemon=True).start()

    def put(self, data, is_input=False):
        with self._ready:
            if not self._open or (is_input and self._input + len(data) > self.INPUT_MOST):
                return
            self._waiting.append((data, is_input))
            if is_input:
                self._input += len(data)
            self._ready.notify_all()

    def drain(self, seconds):
        """Waits until all of it is sent, for so long at most."""
        with self._ready:
            self._ready.wait_for(lambda: not self._open or not (self._waiting or self._sending), seconds)

    def stop(self):
        with self._ready:
            self._open = False
            self._ready.notify_all()

    def _run(self):
        ask_at = time.monotonic()
        while True:
            with self._ready:
                self._sending = False
                self._ready.notify_all()
                self._ready.wait_for(lambda: self._waiting or not self._open, max(0.0, ask_at - time.monotonic()))
                if not self._open:
                    return
                data = b""
                if self._waiting:
                    data, is_input = self._waiting.popleft()
                    if is_input:
                        self._input -= len(data)
                self._sending = True
            now = time.monotonic()
            if now >= ask_at:
                data += b"status 1\n"            # answered with a 'T' each time
                ask_at = now + self._ask_every
            try:
                self._sock.sendall(data)
            except OSError:
                self.stop()
                try:
                    self._sock.shutdown(socket.SHUT_RDWR)     # wakes the reader, which connects again
                except OSError:
                    pass
                return


class Link:
    ASK_EVERY = 1.0                      # seconds between two questions to the shim
    SILENCE = 5.0                        # seconds without a word, or with a send that does not go, before connecting again

    def __init__(self, host="127.0.0.1", port=7310, audio=None, midi=None):
        self.addr = (host, port)
        self.audio_pos = [0, 0]
        self.audio = audio
        self.connected = False
        self._sock = None
        self._out = None                 # the connection's _Sender
        self._answers = False            # this connection's shim has answered with a status line
        self._lock = threading.Lock()
        self._in = []
        self.project = ""                 # the path of the project file the app opened last, as the app sees it
        self.status = ""                  # what the emulator says is on its way (a boot menu starting), kept across reconnections
        self.down_at = 0.0                # time.monotonic() when the link last went down
        self.midi = midi                  # a callable(bytes), told what the app sends to the DIN MIDI output, and None at each
                                          # new connection (from this module's thread)
        self.log = None                   # a callable(line), told of every command line that is sent (REC keeps them as steps)
        self._stop = False
        threading.Thread(target=self._run, daemon=True).start()


    def send(self, line, log=True):
        """One command line. Dropped while the app is not there. log=False: not one of the steps REC keeps (the sound's pace)."""
        out = self._out
        if out is None:
            return
        out.put(line.encode() + b"\n")
        if self.log and log:
            self.log(line)

    def send_midi(self, data):
        """Bytes that arrive at the DIN MIDI input, up to 40."""
        self.send("midiin " + bytes(data).hex(" "), log=False)

    def send_input(self, data):
        """Sound for the app's input: stereo 16-bit frames at 44.1 kHz."""
        out = self._out
        if out is None or len(data) < 4:
            return
        data = data[:len(data) - len(data) % 4]
        out.put(b"in %d\n" % (len(data) // 4) + data, is_input=True)

    def take(self):
        """What has arrived since the last call: ("screen", y, rows, width,
        bgrx bytes), ("lamps", frame bytes), ("up",) and ("down",)."""
        with self._lock:
            got, self._in = self._in, []
        return got

    def close(self):
        self._stop = True
        out, sock = self._out, self._sock
        if out is not None:
            out.drain(1.0)
        if sock is not None:
            try:
                sock.close()
            except OSError:
                pass

    def _tell_midi(self, data):
        """The MIDI callable, which may not stop this thread (the screen and the sound come through it too)."""
        if self.midi:
            try:
                self.midi(data)
            except Exception as e:              # noqa: BLE001
                print(f"link: the MIDI handler failed: {e!r}", file=sys.stderr)

    def _put(self, item):
        with self._lock:
            self._in.append(item)

    def _read(self, sock, n):
        buf = bytearray()
        while len(buf) < n:
            try:
                part = sock.recv(min(n - len(buf), 1 << 20))
            except socket.timeout:
                if self._answers:
                    raise
                continue                     # an older shim, or one not serving yet: its silence means nothing
            if not part:
                raise ConnectionError("closed")
            buf += part
        return bytes(buf)

    def _run(self):
        while not self._stop:
            try:
                sock = socket.create_connection(self.addr, timeout=2)
            except OSError:
                time.sleep(1)
                continue
            sock.settimeout(self.SILENCE)
            sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
            self._answers = False
            out = _Sender(sock, self.ASK_EVERY)
            out.put(b"midi 1\n")             # this client reads 'M', and 'T' (an older shim ignores the lines)
            self._tell_midi(None)
            self._out, self._sock, self.connected = out, sock, True
            self._put(("up",))
            try:
                while True:
                    kind, which, y, rows, width = struct.unpack("<BBHHH", self._read(sock, 8))
                    if kind == ord("S"):
                        self._put(("screen", y, rows, width, self._read(sock, rows * width * 4)))
                    elif kind == ord("L"):
                        self._put(("lamps", self._read(sock, 128)))
                    elif kind == ord("P"):
                        self.project = self._read(sock, y).decode("utf-8", "replace")
                    elif kind == ord("T"):
                        self.status = self._read(sock, y).decode("utf-8", "replace")
                        self._answers = True
                    elif kind == ord("M"):
                        self._tell_midi(self._read(sock, y))
                    elif kind == ord("A"):
                        data = self._read(sock, y * 8)
                        # Where the frames are in the output: frames written to
                        # it since the start (low 32 bits), the same moment on
                        # both outputs for the same position.
                        self.audio_pos[which & 1] = rows | width << 16
                        if self.audio:
                            self.audio(which, data)
                    else:
                        raise ConnectionError("unknown message")
            except (OSError, ConnectionError, struct.error):
                pass
            self.down_at = time.monotonic()
            self._out, self._sock, self.connected = None, None, False
            out.stop()
            self._put(("down",))
            try:
                sock.close()
            except OSError:
                pass
            time.sleep(0.5)
