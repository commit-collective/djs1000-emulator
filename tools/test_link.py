#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The deck's link (app/link.py) against a stand-in for the shim: what is sent arrives in order, a connection that dies
without a word is replaced, and nothing that sends ever waits for it.

    python tools/test_link.py
"""
import os
import socket
import struct
import sys
import threading
import time
import unittest

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "app"))
from link import Link  # noqa: E402


class QuickLink(Link):
    ASK_EVERY = 0.1
    SILENCE = 0.6


class Shim:
    """Takes connections and keeps what each one sent. While `answers`, a status line is answered with a 'T'. While
    `stuck`, nothing is read or sent, and the connection stays open."""

    def __init__(self, answers=True):
        self.answers = answers
        self.stuck = threading.Event()
        self.got = []
        self._server = socket.create_server(("127.0.0.1", 0))
        self.port = self._server.getsockname()[1]
        threading.Thread(target=self._accept, daemon=True).start()

    def _accept(self):
        while True:
            try:
                sock, _ = self._server.accept()
            except OSError:
                return
            self.got.append(bytearray())
            threading.Thread(target=self._serve, args=(sock, self.got[-1], len(self.got) == 1), daemon=True).start()

    def _serve(self, sock, got, first):
        with sock:
            while True:
                while first and self.stuck.is_set():
                    time.sleep(0.02)
                try:
                    data = sock.recv(65536)
                    if not data:
                        return
                    got += data
                    if self.answers:
                        sock.sendall(struct.pack("<BBHHH", ord("T"), 0, 0, 0, 0) * data.count(b"status 1\n"))
                except OSError:
                    return

    def close(self):
        self.stuck.clear()
        self._server.close()


def until(true, seconds=5.0):
    end = time.monotonic() + seconds
    while not true():
        if time.monotonic() > end:
            return False
        time.sleep(0.01)
    return True


class LinkTest(unittest.TestCase):
    def start(self, **how):
        shim = Shim(**how)
        link = QuickLink(port=shim.port)
        self.addCleanup(shim.close)
        self.addCleanup(link.close)
        self.assertTrue(until(lambda: link.connected))
        return shim, link

    def test_lines_and_sound_arrive_in_order(self):
        shim, link = self.start()
        link.send("enc 1 1")
        link.send_input(b"abcdefgh")
        link.send("enc 1 -1")
        self.assertTrue(until(lambda: b"enc 1 -1\n" in shim.got[0]))
        sent = bytes(shim.got[0]).replace(b"status 1\n", b"")
        self.assertEqual(sent, b"midi 1\nenc 1 1\nin 2\nabcdefghenc 1 -1\n")

    def test_midi_for_the_app(self):
        shim, link = self.start()
        link.send_midi(b"\xfa\xf8")
        self.assertTrue(until(lambda: b"midiin fa f8\n" in shim.got[0]))

    def test_what_was_sent_before_close_arrives(self):
        shim, link = self.start()
        for i in range(200):
            link.send(f"enc 1 {i}")
        link.close()
        self.assertTrue(until(lambda: b"enc 1 199\n" in shim.got[0]))

    def test_a_quiet_shim_that_answers_is_kept(self):
        shim, link = self.start()
        time.sleep(QuickLink.SILENCE * 3)
        self.assertEqual(len(shim.got), 1)

    def test_an_older_shim_that_never_answers_is_kept(self):
        shim, link = self.start(answers=False)
        time.sleep(QuickLink.SILENCE * 3)
        self.assertEqual(len(shim.got), 1)
        self.assertTrue(link.connected)

    def test_a_dead_connection_is_replaced(self):
        shim, link = self.start()
        self.assertTrue(until(lambda: link._answers))
        shim.stuck.set()
        self.assertTrue(until(lambda: len(shim.got) == 2 and link.connected))
        self.assertEqual([item[0] for item in link.take()], ["up", "down", "up"])
        link.send("enc 2 1")
        self.assertTrue(until(lambda: b"enc 2 1\n" in shim.got[1]))

    def test_sending_never_waits_for_a_dead_connection(self):
        shim, link = self.start()
        self.assertTrue(until(lambda: link._answers))
        shim.stuck.set()
        longest, end = 0.0, time.monotonic() + 3.0
        while len(shim.got) < 2 and time.monotonic() < end:
            before = time.monotonic()
            link.send_input(bytes(65536))
            link.send("enc 1 1")
            longest = max(longest, time.monotonic() - before)
            time.sleep(0.001)
        self.assertEqual(len(shim.got), 2)
        self.assertLess(longest, 0.2)


if __name__ == "__main__":
    unittest.main()
