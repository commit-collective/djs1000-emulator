#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""The input selector on the DIN MIDI output, without firmware or a running emulator: what it takes from the bytes an app
sends, and the request it makes Deckbench."""
from http.server import BaseHTTPRequestHandler, HTTPServer
from pathlib import Path
import sys
import threading
import unittest
import urllib.request

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "app"))
from input_selector import InputSelector  # noqa: E402
from bench import request as bench_request  # noqa: E402


class Parse(unittest.TestCase):
    def test_spec(self):
        s = InputSelector.parse(" cc=102, channel=16 ")
        self.assertEqual((s.channel, s.cc), (16, 102))

    def test_bad_specs(self):
        for spec in ("channel=16", "channel=0,cc=1", "channel=16,cc=128", "chan=1,cc=2", "channel=x,cc=1", ""):
            with self.assertRaises(ValueError, msg=spec):
                InputSelector.parse(spec)


class Feed(unittest.TestCase):
    def setUp(self):
        self.s = InputSelector(16, 102)

    def test_value_is_the_deck_less_one(self):
        self.assertEqual(self.s.feed(bytes([0xBF, 102, 0, 0xBF, 102, 3])), [1, 4])

    def test_running_status_clock_and_pieces(self):
        self.assertEqual(self.s.feed(bytes([0xBF, 102])), [])
        self.assertEqual(self.s.feed(bytes([0xF8, 1, 102, 2])), [2, 3])

    def test_decks_above_sixteen(self):
        self.assertEqual(self.s.feed(bytes([0xBF, 102, 16])), [17])

    def test_a_new_stream_finishes_nothing(self):
        self.s.feed(bytes([0xBF, 102]))
        self.s.reset()
        self.assertEqual(self.s.feed(bytes([4])), [])

    def test_other_messages_are_left(self):
        data = bytes([0xB0, 102, 1, 0xBF, 7, 100, 0x9F, 102, 100, 0xCF, 102, 0xF0, 102, 1, 0xF7])
        self.assertEqual(self.s.feed(data), [])


class Bench(unittest.TestCase):
    def test_a_turn_reaches_the_bench(self):
        posted = []

        class Handler(BaseHTTPRequestHandler):
            def do_POST(self):
                posted.append(self.path)
                self.send_response(200)
                self.end_headers()

            def log_message(self, *args):
                pass

        server = HTTPServer(("127.0.0.1", 0), Handler)
        threading.Thread(target=server.serve_forever, daemon=True).start()
        self.addCleanup(server.shutdown)
        url = "http://127.0.0.1:%d/" % server.server_port
        for deck in InputSelector.parse("channel=16,cc=102").feed(bytes([0xBF, 102, 1])):
            urllib.request.urlopen(bench_request(url, f"api/audio/source/{deck}", method="POST"), timeout=3).read()
        self.assertEqual(posted, ["/api/audio/source/2"])


if __name__ == "__main__":
    unittest.main()
