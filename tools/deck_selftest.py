#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Presses, drags and releases the mouse on every control of the virtual deck
and at a grid of points across its window, with no app and no real window:
whatever the mouse does must not raise.

    python tools/deck_selftest.py

Prints the commands' count and "ok". Needs pygame-ce and Pillow.
"""
import os
import sys
from unittest.mock import Mock, patch

os.environ["SDL_VIDEODRIVER"] = "dummy"
os.environ.setdefault("PYGAME_HIDE_SUPPORT_PROMPT", "1")
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "app"))

import pygame  # noqa: E402

import art  # noqa: E402
import virtual_djs  # noqa: E402


class FakeLink:
    connected = True
    addr = ("test", 0)
    status = ""
    down_at = 0.0

    def __init__(self):
        self.sent = []

    def send(self, line):
        self.sent.append(line)

    def take(self):
        return [("up",), ("lamps", bytes(range(128))), ("down",)]


class FakePlayer:
    name = "test device"

    def reset(self):
        pass


def sweep_art(layout):
    """The face and every sprite at many sizes of window, in the style set: a shape that is less than a pixel at a small size
    must not raise (a window the size of the user's did, once)."""
    for scale in (0.2, 0.25, 0.3, 0.35, 0.4, 0.45, 0.5, 0.55, 0.6, 0.7, 0.8, 0.9, 1.0, 1.2, 1.5):
        art.face(scale)
        for i in range(len(layout.KEYS)):
            for level, rgb, down in ((0, None, False), (2, None, True), (0, (250, 120, 40), False)):
                art.key_sprite(i, scale, level, rgb, down)
        for i in range(len(layout.KNOBS)):
            art.knob_sprite(i, scale, 3, False)
            art.knob_sprite(i, scale, 3, True)
        art.slider_cap(scale)


def main():
    pygame.init()
    link = FakeLink()
    for unit in ("djs1000", "sp16"):
        virtual_djs.set_unit(unit)
        layout = virtual_djs.L
        for style in ("flat", "real"):
            art.set_style(style)
            sweep_art(layout)
            deck_checks(link, layout)
    bench_setup_check(link)
    print(len(link.sent), "commands sent; ok")


def bench_setup_check(link):
    deck = virtual_djs.Deck(link, (1627, 1060), (FakePlayer(), None), None, [0])
    deck.draw()
    assert not deck.bench_rect.width
    deck.bench_setup = [['backend'], 'start bench']
    deck.draw()
    point = deck.bench_rect.center
    assert deck.find(point) == ('bench',)
    with patch.object(pygame.display, 'message_box', return_value=1) as confirm:
        deck.press(point)
        confirm.assert_called_once()
        assert not deck.bench_starting
    url = 'http://127.0.0.1:8750/'
    with (patch.object(pygame.display, 'message_box', return_value=0),
          patch.object(virtual_djs.threading, 'Thread') as worker,
          patch.object(virtual_djs.subprocess, 'run', return_value=Mock(returncode=0, stdout=url.encode())) as run,
          patch.object(virtual_djs, 'BenchWatch') as watch,
          patch.object(virtual_djs.webbrowser, 'open') as browser):
        deck.press(point)
        deck.press(point)
        worker.assert_called_once()
        worker.call_args.kwargs['target']()
        deck.finish_bench_setup()
        run.assert_called_once()
        assert run.call_args.kwargs['input'].endswith(b' --install')
        watch.assert_called_once_with(url)
        browser.assert_called_once_with(url)
        assert deck.bench_url == url and not deck.bench_starting

        deck.bench.up = False
        worker.reset_mock()
        run.reset_mock(side_effect=True)
        run.side_effect = RuntimeError('unexpected launch failure')
        with patch.object(virtual_djs.sys, 'stderr', Mock()):
            deck.press(point)
            worker.call_args.kwargs['target']()
            deck.finish_bench_setup()
        assert run.call_args.kwargs['input'].endswith(b' --cached')
        assert not deck.bench_starting


def deck_checks(link, layout):
    for size in ((1627, 1060), (700, 900), (420, 500)):
        deck = virtual_djs.Deck(link, size, (FakePlayer(), None), None, [0])
        deck.pump()
        deck.draw()
        sent = len(link.sent)
        deck.wheel(deck.lcd_rect.center, -1)            # the wheel over the screen turns the selector, to browse
        assert link.sent[sent:] == ["enc 0 -1"], link.sent[sent:]
        if deck.panel_rect.width:                        # PANEL in the status line hides the side panel and narrows the window, then shows it
            assert deck.find(deck.panel_rect.center) == ("panel",), deck.find(deck.panel_rect.center)
            shown, wide = deck.show_dock, deck.win.get_width()
            for _ in range(2):
                deck.press(deck.panel_rect.center)
                deck.release(deck.panel_rect.center)
                deck.draw()
                assert deck.show_dock != shown
                if not deck.show_dock:
                    assert deck.dock is None
                    assert deck.win.get_width() <= wide, (layout.MODEL, size, wide, deck.win.get_width())
                    left = deck.ox                                  # the black margins either side of the unit: the same
                    right = deck.win.get_width() - deck.ox - deck.face_w
                    assert abs(left - right) <= 1, (layout.MODEL, size, left, right)
                shown, wide = deck.show_dock, deck.win.get_width()
        k, ox = deck.scale, deck.ox                      # the unit begins ox from the window's edge
        if layout.MODEL == "TORAIZ SP-16":
            assert ox + deck.face.get_width() <= deck.win.get_width()
            for i, key in enumerate(layout.KEYS):
                if key.kind != "led":
                    x0, y0, x1, y1 = key.bounds()
                    pos = (round((x0 + x1) / 2 * k + ox), round((y0 + y1) / 2 * k))
                    assert deck.find(pos) == ("key", i), key.name
        points = [((key.bounds()[0] + key.bounds()[2]) / 2 * k + ox, (key.bounds()[1] + key.bounds()[3]) / 2 * k)
                  for key in layout.KEYS]
        points += [(knob.circle[0] * k + ox, knob.circle[1] * k) for knob in layout.KNOBS]
        if layout.SLIDER:
            points.append((layout.SLIDER[0] * k + ox, (layout.SLIDER[1] + 40) * k))
        points += [deck.listen_rect.center, deck.lcd_rect.center,
                   ((layout.STRIP_TOUCH[0] + layout.STRIP_TOUCH[2]) / 2 * k + ox,
                    (layout.STRIP_TOUCH[1] + 100) * k)]
        if deck.dock:
            points.append(deck.dock.center)
        points += [(x, y) for x in range(0, size[0], 53) for y in range(0, size[1], 47)]
        for x, y in points:
            pos = (int(x), int(y))
            deck.motion(pos)
            deck.press(pos)
            deck.motion((pos[0] + 9, pos[1] - 23))
            deck.wheel(pos, 1)
            deck.release((pos[0] + 9, pos[1] - 23))
            if deck.find(pos) == ("strip",):
                deck.pin(pos)
                deck.draw()
                deck.pin(pos)
            deck.motion((pos[0] - 5, pos[1] + 400))
            deck.draw()
        for key in list(deck.keymap) + [pygame.K_TAB]:
            for mod in (0, pygame.KMOD_RSHIFT):
                e = pygame.event.Event(pygame.KEYDOWN, key=key, mod=mod)
                deck.key(e, True)
                deck.key(pygame.event.Event(pygame.KEYUP, key=key, mod=mod), False)
        deck.switch_output()
        deck.draw()
        for step in (deck.toggle_lamps, deck.toggle_dock, deck.toggle_dock, deck.toggle_lamps):
            step()
            deck.draw()
        deck.have_screen = False
        deck.draw()
        deck.up_at = None
        deck.draw()


if __name__ == "__main__":
    main()
