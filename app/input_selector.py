# SPDX-License-Identifier: GPL-2.0-or-later
"""An input selector on the DIN MIDI output: a box that switches what the
unit records between decks when it gets a control change. --input-selector
channel=16,cc=102 takes control change 102 on channel 16, value v, as
"deck v + 1". The virtual deck then has Deckbench play that deck to the
app's input, as the box would.

Toolkit-free. feed() takes the bytes an app sent to the DIN output, in
pieces as they come, and returns the decks chosen in them.
"""


class InputSelector:
    def __init__(self, channel, cc):
        if not 1 <= channel <= 16 or not 0 <= cc <= 127:
            raise ValueError("channel is 1 to 16 and cc 0 to 127")
        self.channel = channel
        self.cc = cc
        self._status = 0            # running status: the last channel message's status byte
        self._data = []

    @classmethod
    def parse(cls, spec):
        """From "channel=16,cc=102" (in any order, spaces allowed)."""
        values = {}
        for part in spec.split(","):
            key, sep, value = part.partition("=")
            key = key.strip().lower()
            if not sep or key not in ("channel", "cc"):
                raise ValueError(f"not channel=N or cc=N: {part.strip()!r}")
            try:
                values[key] = int(value.strip())
            except ValueError:
                raise ValueError(f"not a number: {part.strip()!r}") from None
        if set(values) != {"channel", "cc"}:
            raise ValueError("both channel= and cc= are needed, such as channel=16,cc=102")
        return cls(values["channel"], values["cc"])

    def reset(self):
        """A new stream: what came before does not carry on into it."""
        self._status, self._data = 0, []

    def feed(self, data):
        decks = []
        for byte in data:
            if byte >= 0xF8:                    # real-time bytes (the clock) come between any others
                continue
            if byte >= 0xF0:                    # system common and SysEx end running status
                self._status, self._data = 0, []
                continue
            if byte & 0x80:
                self._status, self._data = byte, []
                continue
            if not self._status:
                continue
            self._data.append(byte)
            size = 1 if self._status & 0xF0 in (0xC0, 0xD0) else 2
            if len(self._data) < size:
                continue
            if self._status == 0xB0 | (self.channel - 1) and self._data[0] == self.cc:
                decks.append(self._data[1] + 1)
            self._data = []
        return decks
