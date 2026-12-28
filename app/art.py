# SPDX-License-Identifier: GPL-2.0-or-later
"""Draws the DJS-1000's face: every pixel of the app's chrome is made here.

Nothing is loaded from disk except a system font. Shapes are drawn with
Pillow at SS times the target size and scaled down, which gives the curves
their anti-aliasing.

The face is a static body (face()) with every control in its unlit look, plus
small sprites for whatever changes (key_sprite(), knob_sprite(),
slider_cap()): a key lit at some level or colour, a key held down, a knob at
an angle. The view stacks them on the body and redraws a sprite only when
its state changes.
"""

import math
import os
import random
from functools import lru_cache

from PIL import Image, ImageChops, ImageDraw, ImageFilter, ImageFont, ImageOps

import layout as L
import layout_sp16

SS = 2                                   # supersampling factor
GLOW = 28                                # units of margin a sprite keeps for its glow

BODY_EDGE = (58, 59, 63)
GLOSS = (11, 11, 13)
KEY_FILL = (13, 13, 15)
PRINT = (225, 228, 232)
UNLIT_PAD = (44, 45, 50)
REAL_BIG = 0.92                          # the size of the round transport keys in the real face, as a share of their place
UNLIT_REAL = (172, 175, 181)             # a pad with its lamp off: dull translucent grey (rubber, so matte)
UNLIT_STEP = (190, 193, 199)             # a step key with its lamp off: the same, a little lighter (hard plastic, so it shines)
CHROME = (196, 198, 204)

_FONTS = {
    True: ("arialbd.ttf", "Arial Bold.ttf", "DejaVuSans-Bold.ttf", "LiberationSans-Bold.ttf"),
    False: ("arial.ttf", "Arial.ttf", "DejaVuSans.ttf", "LiberationSans-Regular.ttf"),
}
_FONT_DIRS = (os.path.join(os.environ.get("WINDIR", r"C:\Windows"), "Fonts"),
              "/System/Library/Fonts/Supplemental", "/Library/Fonts",
              "/usr/share/fonts/truetype/dejavu", "/usr/share/fonts/truetype/liberation")


@lru_cache(maxsize=None)
def _font_file(bold):
    for name in _FONTS[bold]:
        for folder in _FONT_DIRS:
            path = os.path.join(folder, name)
            if os.path.exists(path):
                return path
    return None


@lru_cache(maxsize=256)
def font(px, bold=True):
    path = _font_file(bold)
    if path:
        return ImageFont.truetype(path, max(6, int(round(px))))
    return ImageFont.load_default()


def _mix(a, b, t):
    return tuple(int(round(a[i] + (b[i] - a[i]) * t)) for i in range(3))


LAMP_FULL = 74                           # the app's colour lamps run from 0 to 74 on both units, 74 at full
LAMP_CURVE = 0.25                        # how a lamp's value looks: at a quarter of its power it is already near its full brightness
LAMP_WHITE = (46, 72, 53)                # what the stock app sends for white. Equal values look white on the unit too
PALE = 1 - (LAMP_WHITE[0] / LAMP_WHITE[1]) ** 0.5   # how far each of the two whites is from the middle of them


def lamp_color(rgb):
    """A colour lamp's value as it looks: the app sends small numbers for dim
    lamps, which a screen would show as black."""
    m = max(rgb)
    if m == 0:
        return None
    rgb = [c * (LAMP_WHITE[1] / w) ** 0.5 for c, w in zip(rgb, LAMP_WHITE)]     # halfway between the two whites
    top = max(rgb)
    pale = 1 - min(rgb) / top               # 0 for grey, 1 for a pure colour
    k = max(0.0, pale - PALE) / (1 - PALE) / pale if pale > 0 else 0        # both whites come out white
    rgb = [top - (top - c) * k for c in rgb]
    k = min(m / LAMP_FULL, 1.0) ** LAMP_CURVE * 255.0 / max(rgb)
    return tuple(min(255, int(c * k)) for c in rgb)


class _Canvas:
    """A drawing surface in face units: (x0, y0) is its top-left corner."""

    glows = True                            # False: glows are left out, as for a dim lamp

    def __init__(self, x0, y0, w, h, scale, fill=(0, 0, 0, 0)):
        self.k = scale * SS
        self.x0, self.y0 = x0, y0
        self.size = (max(1, int(math.ceil(w * scale))), max(1, int(math.ceil(h * scale))))
        self.img = Image.new("RGBA", (self.size[0] * SS, self.size[1] * SS), fill)
        self.d = ImageDraw.Draw(self.img)

    def p(self, x, y):
        return ((x - self.x0) * self.k, (y - self.y0) * self.k)

    def box(self, b):
        return (*self.p(b[0], b[1]), *self.p(b[2], b[3]))

    def rect(self, b, radius=0, fill=None, outline=None, width=0):
        x0, y0, x1, y1 = self.box(b)
        x1, y1 = max(x1, x0 + 1), max(y1, y0 + 1)
        # Pillow refuses corners that do not fit: keep them inside a small shape.
        radius = int(min(radius * self.k, (x1 - x0 - 3) / 2, (y1 - y0 - 3) / 2))
        line = max(1, int(round(width * self.k))) if outline else 0
        if radius >= 1:
            try:
                self.d.rounded_rectangle((x0, y0, x1, y1), radius=radius, fill=fill,
                                         outline=outline, width=min(line, radius))
                return
            except ValueError:                  # still too small for Pillow's corners
                pass
        self.d.rectangle((x0, y0, x1, y1), fill=fill, outline=outline, width=line)

    def circle(self, cx, cy, r, fill=None, outline=None, width=0):
        self.d.ellipse(self.box((cx - r, cy - r, cx + r, cy + r)), fill=fill, outline=outline,
                       width=max(1, int(round(width * self.k))) if outline else 0)

    def line(self, pts, fill, width):
        self.d.line([self.p(*q) for q in pts], fill=fill, width=max(1, int(round(width * self.k))))

    def poly(self, pts, fill):
        self.d.polygon([self.p(*q) for q in pts], fill=fill)

    def smooth_poly(self, pts, fill, k=4):
        """A polygon drawn k times finer, then scaled down: smoother edges than the canvas gives."""
        xs, ys = [p[0] for p in pts], [p[1] for p in pts]
        x0, y0 = int(min(xs) * self.k) / self.k - 1, int(min(ys) * self.k) / self.k - 1
        w, h = int((max(xs) - x0) * self.k) + 3, int((max(ys) - y0) * self.k) + 3
        layer = Image.new("RGBA", (w * k, h * k), (*fill[:3], 0))
        ImageDraw.Draw(layer).polygon([((x - x0) * self.k * k, (y - y0) * self.k * k) for x, y in pts], fill=(*fill[:3], 255))
        self.img.alpha_composite(layer.resize((w, h), Image.LANCZOS), (int((x0 - self.x0) * self.k), int((y0 - self.y0) * self.k)))

    def text(self, x, y, s, size, fill=PRINT, anchor="mm", bold=True):
        self.d.text(self.p(x, y), s, font=font(size * self.k, bold), fill=fill, anchor=anchor)

    def glow(self, draw, color, radius=5, strength=1.0):
        """Draws a shape with draw(canvas, fill) and lays its blur under what follows."""
        if not self.glows:
            return
        layer = _Canvas(self.x0, self.y0, 1, 1, 1)
        layer.k, layer.size = self.k, self.size
        layer.img = Image.new("RGBA", self.img.size, (*color[:3], 0))   # clear but of its colour, so the blur fades only its alpha
        layer.d = ImageDraw.Draw(layer.img)
        draw(layer, (*color, int(255 * min(1.0, strength))))
        self.img.alpha_composite(layer.img.filter(ImageFilter.GaussianBlur(radius * self.k)))
        self.d = ImageDraw.Draw(self.img)

    def done(self):
        return self.img.resize(self.size, Image.LANCZOS)

    # What the "real" style adds. Each works on the part of the canvas it covers, not on all of it: the face is big.
    def gradient_rect(self, b, radius, a, z, direction="v", chamfer=0):
        """A rectangle filled with a gradient from colour a (top, left, or top-left) to z. direction: v, h or d (diagonal).
        chamfer cuts its bottom corners at 45 degrees, that many face units deep."""
        x0, y0, x1, y1 = (int(round(v)) for v in self.box(b))
        w, h = max(1, x1 - x0), max(1, y1 - y0)
        g = Image.linear_gradient("L")                       # black at the top to white at the bottom
        if direction == "h":
            g = g.transpose(Image.ROTATE_90)
        elif direction == "d":
            g = ImageChops.add(g, g.transpose(Image.ROTATE_90), scale=2)
        fill = ImageOps.colorize(g.resize((w, h), Image.BILINEAR), a, z).convert("RGBA")
        mask = Image.new("L", (w, h), 0)
        r = int(min(radius * self.k, w / 2 - 1, h / 2 - 1))
        if chamfer:
            c = chamfer * self.k
            ImageDraw.Draw(mask).polygon([(r, 0), (w - 1 - r, 0), (w - 1, r), (w - 1, h - 1 - c), (w - 1 - c, h - 1),
                                          (c, h - 1), (0, h - 1 - c), (0, r)], fill=255)
        elif r >= 1:
            ImageDraw.Draw(mask).rounded_rectangle((0, 0, w - 1, h - 1), radius=r, fill=255)
        else:
            mask.paste(255, (0, 0, w, h))
        self.img.paste(fill, (x0, y0), mask)

    def grain(self, b, dark, light, size=1):
        """Fills a rectangle with a sharp grain between two colours, its grains size screen pixels across."""
        x0, y0, x1, y1 = (int(round(v)) for v in self.box(b))
        w, h = max(1, x1 - x0), max(1, y1 - y0)
        gw, gh = max(1, int(w / (SS * size))), max(1, int(h / (SS * size)))
        noise = random.Random(gw * 7919 + gh)       # the same grain on every draw
        g = Image.frombytes("L", (gw, gh), bytes(noise.getrandbits(8) for _ in range(gw * gh)))
        self.img.paste(ImageOps.colorize(g.resize((w, h), Image.NEAREST), dark, light).convert("RGBA"), (x0, y0))

    def overlay(self, draw, bbox, rgba, blur=0):
        """Blends a shape (draw(ImageDraw, offset-adjusted callback)) in colour rgba over what is there, inside bbox (face units)."""
        x0, y0, x1, y1 = (int(round(v)) for v in self.box(bbox))
        pad = int(blur * self.k * 3) + 2
        lx, ly = x0 - pad, y0 - pad                          # the layer's corner, in canvas pixels
        w, h = max(1, x1 - x0) + 2 * pad, max(1, y1 - y0) + 2 * pad
        layer = Image.new("RGBA", (w, h), (*rgba[:3], 0))
        draw(ImageDraw.Draw(layer), lambda x, y: ((x - self.x0) * self.k - lx, (y - self.y0) * self.k - ly), rgba)
        if blur:
            layer = layer.filter(ImageFilter.GaussianBlur(blur * self.k))
        cw, ch = self.img.size                               # only what is inside the canvas
        sx0, sy0, dx0, dy0 = max(0, -lx), max(0, -ly), max(0, lx), max(0, ly)
        sx1, sy1 = min(w, cw - lx), min(h, ch - ly)
        if sx1 > sx0 and sy1 > sy0:
            self.img.alpha_composite(layer.crop((sx0, sy0, sx1, sy1)), (dx0, dy0))

    def shade_poly(self, pts, rgba, blur=0):
        xs, ys = [p[0] for p in pts], [p[1] for p in pts]
        self.overlay(lambda d, m, col: d.polygon([m(*q) for q in pts], fill=col), (min(xs), min(ys), max(xs), max(ys)), rgba, blur)

    def shade_rect(self, b, rgba, radius=0, blur=0):
        def draw(d, m, col):
            x0, y0 = m(b[0], b[1])
            x1, y1 = m(b[2], b[3])
            x0, y0, x1, y1 = int(round(x0)), int(round(y0)), int(round(x1)), int(round(y1))
            x1, y1 = max(x1, x0 + 1), max(y1, y0 + 1)                    # at a small scale it can be less than a pixel
            r = int(min(radius * self.k, (x1 - x0 - 1) / 2.0, (y1 - y0 - 1) / 2.0))
            if r >= 1:
                try:
                    d.rounded_rectangle((x0, y0, x1, y1), radius=r, fill=col)
                    return
                except ValueError:                                       # corners that do not fit: a plain one
                    pass
            d.rectangle((x0, y0, x1, y1), fill=col)
        self.overlay(draw, b, rgba, blur)

    def brushed(self, b, amount, seed=7):
        """Brushed metal over rectangle b: fine streaks along x, each row a little lighter or darker than the last, by up to `amount`
        of 255. Drawn from a fixed seed, so the face is the same each time."""
        import random
        x0, y0, x1, y1 = (int(round(v)) for v in self.box(b))
        w, h = max(1, x1 - x0), max(1, y1 - y0)
        rng = random.Random(seed)
        cols = 24                                            # the streaks change slowly along their length
        grain = Image.new("L", (cols, h))
        grain.putdata([max(0, min(255, int(128 + rng.gauss(0, 42)))) for _ in range(cols * h)])
        grain = grain.resize((w, h), Image.BILINEAR)
        light = grain.point(lambda v: max(0, v - 128) * amount // 64)
        dark = grain.point(lambda v: max(0, 128 - v) * amount // 64)
        layer = Image.new("RGBA", (w, h), (255, 255, 255, 0))
        layer.putalpha(light)
        shade = Image.new("RGBA", (w, h), (0, 0, 0, 0))
        shade.putalpha(dark)
        self.img.alpha_composite(layer, (x0, y0))
        self.img.alpha_composite(shade, (x0, y0))

    def shade_circle(self, cx, cy, r, rgba, blur=0):
        self.overlay(lambda d, m, col: d.ellipse((*m(cx - r, cy - r), *m(cx + r, cy + r)), fill=col),
                     (cx - r, cy - r, cx + r, cy + r), rgba, blur)


def _bevel(c, outer, inner):
    """A black frame sloping down from `outer` to `inner`, mitred at its corners. Lit from the top left, its top and left
    faces are in shade and its bottom and right ones catch the light. Each face darkens a little towards the inside, where
    it goes down."""
    o0, p0, o1, p1 = outer
    i0, j0, i1, j1 = inner
    bands = 8
    for (a, b, d, e), col in ((((o0, p0), (o1, p0), (i1, j0), (i0, j0)), (8, 8, 9)),
                              (((o0, p0), (o0, p1), (i0, j1), (i0, j0)), (6, 6, 7)),
                              (((o1, p0), (o1, p1), (i1, j1), (i1, j0)), (54, 54, 58)),
                              (((o0, p1), (o1, p1), (i1, j1), (i0, j1)), (44, 44, 48))):
        def at(t):                                  # the line across the face at depth t, from the outer edge (0) in
            return ((a[0] + (e[0] - a[0]) * t, a[1] + (e[1] - a[1]) * t), (b[0] + (d[0] - b[0]) * t, b[1] + (d[1] - b[1]) * t))
        for n in range(bands):
            (q0, q1), (r0, r1) = at(n / bands), at((n + 1) / bands)
            k = 1.18 - 0.36 * (n + 0.5) / bands     # from a little lighter at the lip to a little darker at the foot
            c.poly((q0, q1, r1, r0), tuple(min(255, round(v * k + 3 * (1 - (n + 0.5) / bands))) for v in col))


def _level_marks(c):
    """A small dot outside a ringed pot at each end of its travel."""
    for knob in L.KNOBS:
        if knob.ring:
            cx, cy, r = knob.circle
            for deg in (135, 45):
                a = math.radians(deg)
                c.circle(cx + (r + RING + 5) * math.cos(a), cy + (r + RING + 5) * math.sin(a), 1.8, fill=(200, 202, 208))


def _pot_scale(c, knob):
    """The scale printed round a pot: dots, or a band that narrows across the travel, with a short line at each end."""
    cx, cy, r = knob.circle
    r = (r - 1) * (0.85 if knob.grip == "light" else 1)        # the grip's foot, which the scale hugs

    def at(deg, d):
        a = math.radians(deg)
        return cx + d * math.cos(a), cy + d * math.sin(a)

    if knob.scale in ("falling", "rising"):
        def width(deg):                     # 5.5 wide at one end of the travel, 1.2 at the other
            t = (deg - 135) / 270
            return 5.5 - 4.3 * (t if knob.scale == "falling" else 1 - t)
        gap = 5                             # in six parts, as printed
        for part in range(6):
            a0, a1 = 135 + 45 * part + (gap / 2 if part else 0), 135 + 45 * (part + 1) - (gap / 2 if part < 5 else 0)
            degs = [a0 + (a1 - a0) * i / 16 for i in range(17)]
            c.smooth_poly([at(d, r + 3) for d in degs] + [at(d, r + 3 + width(d)) for d in reversed(degs)], PRINT)
    else:
        for tick in range(1, 8):
            c.circle(*at(135 + tick * 270 / 8, r + 6.5), 2.2, fill=(163, 164, 171))
    for deg in (135, 405):
        c.line([at(deg, r + 3), at(deg, r + 10)], PRINT, 2)


def _back_arrow(c, x, y, s, color):
    """The return arrow printed before BACK, its point at the left: a line that turns down at the right."""
    c.line([(x - s * 0.5, y - s * 0.25), (x + s * 0.3, y - s * 0.25)], color, s * 0.13)
    c.overlay(lambda d, m, col: d.arc((*m(x + s * 0.05, y - s * 0.25 - s * 0.01), *m(x + s * 0.55, y + s * 0.3)), 270, 90,
                                      fill=col, width=max(1, round(s * 0.13 * c.k))), (x, y - s, x + s, y + s), (*color, 255))
    c.line([(x + s * 0.3, y + s * 0.3), (x - s * 0.1, y + s * 0.3)], color, s * 0.13)
    c.poly([(x - s * 0.62, y - s * 0.25), (x - s * 0.36, y - s * 0.48), (x - s * 0.36, y - s * 0.02)], color)


def _usb_sign(c, x, y, s, color):
    """The USB trident, its point at the right: a stem with a round end, a branch up to a dot and one down to a square."""
    w = s * 0.11
    c.line([(x - s * 0.5, y), (x + s * 0.36, y)], color, w)
    c.circle(x - s * 0.5, y, s * 0.11, fill=color)
    c.poly([(x + s * 0.56, y), (x + s * 0.32, y - s * 0.14), (x + s * 0.32, y + s * 0.14)], color)
    c.line([(x - s * 0.28, y), (x - s * 0.12, y - s * 0.24), (x + s * 0.08, y - s * 0.24)], color, w)
    c.circle(x + s * 0.12, y - s * 0.24, s * 0.08, fill=color)
    c.line([(x - s * 0.06, y), (x + s * 0.1, y + s * 0.24), (x + s * 0.24, y + s * 0.24)], color, w)
    c.rect((x + s * 0.22, y + s * 0.16, x + s * 0.38, y + s * 0.32), fill=color)


def _standby_sign(c, x, y, s, color):
    """The standby sign after a corner, its tail at the left: a ring open at the top with a stroke through the gap."""
    w = s * 0.11
    foot = y + s * 0.05                  # level with the ring's middle
    c.line([(x - s * 0.95, y - s * 0.5), (x - s * 0.95, foot), (x - s * 0.45, foot)], color, w)
    k, rr = c.k, s * 0.38
    c.overlay(lambda d, m, col: d.arc((*m(x + 0.1 * s - rr, y + 0.05 * s - rr), *m(x + 0.1 * s + rr, y + 0.05 * s + rr)), 305, 235,
                                      fill=col, width=max(1, round(w * k))), (x - s, y - s, x + s, y + s), (*color, 255))
    c.line([(x + s * 0.1, y - s * 0.5), (x + s * 0.1, y - s * 0.02)], color, w)


def _computer_sign(c, x, y, s, color):
    """A laptop: a screen over a wider base."""
    c.rect((x - s * 0.36, y - s * 0.42, x + s * 0.36, y + s * 0.12), outline=color, width=s * 0.09)
    c.line([(x - s * 0.55, y + s * 0.3), (x + s * 0.55, y + s * 0.3)], color, s * 0.11)


ICONS = {"back": (_back_arrow, 0.85), "usb": (_usb_sign, 1.35), "standby": (_standby_sign, 0), "computer": (_computer_sign, 0)}


def _usb_flap(c, b):
    """The dust flap of a USB port, shaded from the top, with a half-round notch for the finger at its foot."""
    x0, y0, x1, y1 = b
    c.gradient_rect(b, 3, (51, 52, 57), (14, 15, 18))
    r = (x1 - x0) * 0.17
    cx = (x0 + x1) / 2
    c.overlay(lambda d, m, col: d.pieslice((*m(cx - r, y1 - r), *m(cx + r, y1 + r)), 180, 360, fill=col),
              (cx - r, y1 - r, cx + r, y1), (6, 6, 7, 255))
    c.overlay(lambda d, m, col: d.arc((*m(cx - r, y1 - r), *m(cx + r, y1 + r)), 180, 360, fill=col, width=max(1, round(c.k))),
              (cx - r, y1 - r, cx + r, y1), (70, 72, 78, 255))


def _wells(c):
    """The black rings sunk in the case round some keys, shaded evenly from their edge."""
    for key in L.KEYS:
        if key.well:
            cx, cy, r = key.circle
            for k in range(6):
                c.circle(cx, cy, key.well - k * (key.well - r - 4) / 5, fill=_mix((30, 30, 33), (3, 3, 4), ((k + 1) / 6) ** 0.7))


def _print(c, t):
    """A word printed on the panel, bare, in an outline or dark on a plate."""
    w = font(t.size, t.bold).getlength(t.text)
    x0 = {"l": t.x, "m": t.x - w / 2, "r": t.x - w}[t.anchor[0]]
    pad = max(5, (t.width - w) / 2)
    box = (x0 - pad, t.y - t.size * 0.7, x0 + w + pad, t.y + t.size * 0.7)
    if t.icon:
        draw, before = ICONS[t.icon]
        draw(c, x0 - t.size * before if t.text else t.x, t.y, t.size, t.color)
    if t.frame == "plate":
        c.rect(box, radius=2, fill=t.color)
    c.text(t.x, t.y, t.text, t.size, fill=(22, 22, 25) if t.frame == "plate" else t.color, anchor=t.anchor, bold=t.bold)
    if t.frame == "box":
        c.rect(box, radius=2, outline=t.color, width=1.4)


def _key_shape(c, key, fill, inset=0):
    if key.circle:
        cx, cy, r = key.circle
        c.circle(cx, cy, r - inset, fill=fill)
    else:
        x0, y0, x1, y1 = key.box
        radius = {"pad": 9, "step": 0, "bar": 0, "dome": (y1 - y0) / 2, "led": 3}.get(key.kind, 4)
        if key.name.startswith("strip_led"):        # the strip's lamps are near square
            radius = 0.8
        c.rect((x0 + inset, y0 + inset, x1 - inset, y1 - inset), radius=radius, fill=fill)


def _symbol(c, key, color, s=1.0):
    """Draw the transport sign at the center of the key."""
    if key.circle:
        cx, cy, _ = key.circle
    else:
        x0, y0, x1, y1 = key.box
        cx, cy = (x0 + x1) / 2, (y0 + y1) / 2
    if key.symbol == "play" and not key.circle:
        c.poly([(cx - 9, cy - 8), (cx - 9, cy + 8), (cx + 11, cy)], color)
    elif key.symbol == "play":
        c.poly([(cx - 20 * s, cy - 11 * s), (cx - 20 * s, cy + 11 * s), (cx - 3 * s, cy)], color)
        c.rect((cx + 4 * s, cy - 10 * s, cx + 9 * s, cy + 10 * s), fill=color)
        c.rect((cx + 14 * s, cy - 10 * s, cx + 19 * s, cy + 10 * s), fill=color)
    elif key.symbol == "stop":
        c.rect((cx - 7 * s, cy - 7 * s, cx + 7 * s, cy + 7 * s), radius=1, fill=color)
    elif key.symbol == "rec":
        c.circle(cx, cy, 8 * s, fill=color)


def _brushed(c, cx, cy, r, dark, light, pressed=False):
    """A disc of brushed metal: two bright lobes across it, as a conic highlight, in wedges."""
    steps = 120
    for i in range(steps):
        a0, a1 = i * 360.0 / steps, (i + 1) * 360.0 / steps
        mid = math.radians((a0 + a1) / 2)
        t = 0.5 + 0.5 * math.sin(2 * mid + 0.9)
        color = _mix(dark, light, (t ** 1.3) * (0.8 if pressed else 1.0))
        c.d.pieslice(c.box((cx - r, cy - r, cx + r, cy + r)), a0, a1 + 0.6, fill=color)


STEP_BLOOM = (0.12, 0.2, None, 9, 0.6)    # a step or bar key's bloom: margins, corner radius, blur and whiteness
WHITE_EDGE = 0.14                        # how much darker a white key is at its edges than in its middle, which cannot be whiter than white
PAD_BLOOM = (0.2, 0.2, None, 18, 0.65)    # a pad's: a wide round glow that washes out to its edge
WHITE_PAD_BLOOM = (0.1, 0.1, None, 14, 1.0)    # a white one's fills all but the corners and the edges
WHITE_STEP_BLOOM = (0.04, 0.1, None, 7, 1.0)


def _bloom(c, box, color, mx, my, radius, blur, white, strength):
    """The soft, near-white light in the middle of a lit key, from the lamp behind it, dim or bright.
    mx, my are its margins as shares of the key, radius its corners (None: round)."""
    x0, y0, x1, y1 = box
    mx, my = (x1 - x0) * mx, (y1 - y0) * my
    r = min(x1 - x0 - 2 * mx, y1 - y0 - 2 * my) / 2 if radius is None else radius
    m = max(color)
    v = m + (255 - m) * m / 510             # a dim lamp's light is greyer than a bright one's
    lum = (0.2126 * color[0] + 0.7152 * color[1] + 0.0722 * color[2]) / max(color)
    white *= 0.6 + 0.4 * lum                # a dark colour (blue, purple) takes less of it, so it blends as a bright one does
    glows, c.glows = c.glows, True          # shown even where a dim lamp casts no light round its key
    c.glow(lambda g, f: g.rect((x0 + mx, y0 + my, x1 - mx, y1 - my), radius=r, fill=f), _mix(color, (v, v, v), white),
           blur, strength)
    c.glows = glows


def _draw_key(c, key, level, rgb, down):
    """One key on a canvas. level is its lamp (0 off, 1 dim, 2 bright), rgb
    its colour lamp's (r, g, b) or None."""
    lit = _mix((0, 0, 0), key.color, (0, 0.5, 1.0)[level]) if level else None
    c.glows = level != 1                    # a dim lamp shows on its key but casts no light round it
    kind = key.kind
    if kind in ("pad", "step"):
        color = lamp_color(rgb) if rgb else None
        unlit = UNLIT_STEP if kind == "step" else UNLIT_REAL
        if color:              # a lamp colours its key: the selected one at full, the others darker
            bright = min(max(rgb) / LAMP_FULL, 1.0)
            hue = tuple(v * 255.0 / max(color) for v in color)
            level = bright ** LAMP_CURVE
            pale = min(hue) / 255               # a dim white one lights its key up from its unlit grey, never darker
            white = _mix(unlit, hue, level)
            color = _mix(tuple(v * level for v in hue), white, pale)
            c.glows = True                      # a dim one casts light round its key too, less of it
        base = _mix(color, (0, 0, 0), WHITE_EDGE * pale) if color else unlit
        glare = pale * level if color else 0     # a white one dazzles: more light round it, its sides lit too
        if color:
            if glare:
                c.glow(lambda g, f: _key_shape(g, key, f), color, 11, glare)
            c.glow(lambda g, f: _key_shape(g, key, f), color, 6, 0.55 * level * (1 - pale) + (0.55 * pale + 0.45) * glare)
        x0, y0, x1, y1 = key.box
        edge = 3 * min(x1 - x0, y1 - y0) / 146      # a pad's edge, the same share of it on either deck
        if kind == "step":      # a step key is flat, sunk in a black ring, its sides a shade darker
            _key_shape(c, key, (4, 4, 5), inset=-3)
            _key_shape(c, key, _mix(base, (0, 0, 0), 0.3 * (1 - 0.8 * glare)))
            _key_shape(c, key, base, inset=2.5)
        else:                                       # a pad stands proud: it casts a shade below
            k = edge / 3
            c.shade_rect((x0 + 2 * k, y0 + 4 * k, x1 + 2 * k, y1 + 7 * k), (0, 0, 0, 120), radius=10, blur=3)
            _key_shape(c, key, _mix(base, (0, 0, 0), 0.35 * (1 - 0.8 * glare)))
            _key_shape(c, key, base, inset=edge)
        if color:
            if kind == "pad":
                _bloom(c, key.box, color, *(WHITE_PAD_BLOOM if pale > 0.5 else PAD_BLOOM), max(pale, 0.6 + 0.3 * level))
            else:                                   # a step key's is the SP-16 bar key's
                _bloom(c, key.box, color, *(WHITE_STEP_BLOOM if pale > 0.5 else STEP_BLOOM), max(pale, 0.35 + 0.5 * level))
        if down:
            _key_shape(c, key, (255, 255, 255, 70), inset=3)
    elif kind == "rect" and key.name in ("project", "sampling", "fx"):
        x0, y0, x1, y1 = key.box
        if lit:
            c.glow(lambda g, f: _key_shape(g, key, f), lit, 6, 0.9)
        _key_shape(c, key, (176, 178, 184))                                  # the bezel
        _key_shape(c, key, (8, 8, 10), inset=2.5)
        _key_shape(c, key, lit or (84, 86, 92), inset=4)                     # the lamp, a line
        _key_shape(c, key, (22, 22, 25) if not down else (62, 64, 70), inset=7)
        c.shade_rect((x0 + 9, y0 + 9, x1 - 9, y0 + (y1 - y0) * 0.45), (255, 255, 255, 12), radius=3)       # the gloss of its face
        c.text((x0 + x1) / 2, (y0 + y1) / 2, key.label, key.font, fill=lit or PRINT)
    elif kind == "rect" and key.name.startswith("nudge"):   # one half of a dark glossy rocker
        x0, y0, x1, y1 = key.box
        r = (y1 - y0) / 2
        left = key.name == "nudge_minus"                                    # its outer end is round, its inner end square
        top, bottom = ((30, 31, 35), (14, 14, 16)) if not down else ((48, 49, 54), (26, 26, 29))
        c.rect((x0, y0, x1, y1), radius=r, fill=(8, 8, 9))
        c.rect((x0 + r if left else x0, y0, x1 if left else x1 - r, y1), fill=(8, 8, 9))
        k = 1.5                                                             # its face darkens a little toward the bottom
        c.gradient_rect((x0 + k, y0 + k, x1 - k, y1 - k), r - k, top, bottom)
        c.gradient_rect((x0 + r if left else x0 + k, y0 + k, x1 - k if left else x1 - r, y1 - k), 0, top, bottom)
        c.text((x0 + x1) / 2, (y0 + y1) / 2, key.label, key.font, fill=key.color)
    elif kind == "rect" and key.name == "mode":      # a black key in a dark rim, shaded from the top
        x0, y0, x1, y1 = key.box
        top, bottom = ((34, 35, 39), (12, 12, 14)) if not down else ((52, 53, 58), (26, 26, 29))
        _key_shape(c, key, (58, 59, 64))
        c.gradient_rect((x0 + 2, y0 + 2, x1 - 2, y1 - 2), 4, top, bottom)
        c.text((x0 + x1) / 2, (y0 + y1) / 2, key.label, key.font, fill=PRINT)
    elif kind == "rect" and key.name == "shift":     # light grey, printed dark, in a black ring and a dark frame
        _key_shape(c, key, (74, 75, 80))
        _key_shape(c, key, (4, 4, 5), inset=2.5)
        x0, y0, x1, y1 = key.box
        c.rect((x0 + 8, y0 + 8, x1 - 8, y1 - 8), fill=(198, 200, 205))     # square corners
        c.text((x0 + x1) / 2, (y0 + y1) / 2, key.label, key.font, fill=(28, 29, 33))
        if down:
            c.rect((x0 + 8, y0 + 8, x1 - 8, y1 - 8), fill=(0, 0, 0, 50))
    elif kind == "rect":
        edge = lit or CHROME
        if lit:
            c.glow(lambda g, f: _key_shape(g, key, f), lit, 5, 0.8)
        _key_shape(c, key, edge)
        _key_shape(c, key, _mix(KEY_FILL, lit, 0.25) if lit else KEY_FILL, inset=3)
        x0, y0, x1, y1 = key.box
        if key.symbol:
            _symbol(c, key, lit or _mix(key.color, (0, 0, 0), 0.38))
        else:
            c.text((x0 + x1) / 2, (y0 + y1) / 2, key.label, key.font, fill=lit or PRINT)
        if down:
            _key_shape(c, key, (255, 255, 255, 60), inset=3)
    elif kind == "bar" and L is layout_sp16:       # the SP-16's are flat blue keys like its step keys
        base = lit or UNLIT_STEP
        if lit:
            c.glow(lambda g, f: _key_shape(g, key, f), lit, 6, 0.55)
        _key_shape(c, key, _mix(base, (0, 0, 0), 0.16))
        _key_shape(c, key, base, inset=1.5)
        if lit:                                    # the soft bloom in the middle, as on the step keys
            _bloom(c, key.box, lit, *STEP_BLOOM, 0.35 + 0.5 * max(lit) / 255)
    elif kind == "bar":                            # the DJS-1000's: black, with a blue edge
        x0, y0, x1, y1 = key.box                   # only the square rim lights: the middle is opaque black
        if lit:                                    # a soft halo, narrow enough that lit it looks no larger
            c.glow(lambda g, f: g.rect((x0, y0, x1, y1), fill=f), lit, 5, 0.55)
        c.rect((x0, y0, x1, y1), fill=lit or (58, 60, 67))
        c.rect((x0 + 4, y0 + 4, x1 - 4, y1 - 4), fill=(6, 6, 8))
    elif kind == "led" and key.label:               # a word that lights
        x0, y0, x1, y1 = key.box
        c.text(x0 if key.anchor[0] == "l" else (x0 + x1) / 2, (y0 + y1) / 2, key.label, key.font,
               fill=lit or (94, 98, 106), anchor=key.anchor)
    elif kind == "led":
        if lit and key.halo:
            c.glow(lambda g, f: _key_shape(g, key, f), lit, 4, 0.9)
        unlit = (54, 55, 59) if key.name.startswith("strip_led") else _mix(key.color, (0, 0, 0), 0.72)   # the strip's are grey when off
        _key_shape(c, key, lit or unlit)
    elif kind == "big":
        cx, cy, r = key.circle
        r *= REAL_BIG                                                         # a little smaller than the place it holds
        c.circle(cx, cy, r, fill=(6, 6, 7))      # a black ring round the metal: only the sign lights, not round the key
        c.circle(cx, cy, r - 1.5, outline=(58, 59, 64), width=1)
        _brushed(c, cx, cy, r - 6, (30, 31, 35), (150, 152, 158), down)      # metal right through: no centre part, dark enough for the lamp
        c.circle(cx, cy, r - 6, outline=(112, 114, 120), width=1)
        size = 0.85 if key.symbol == "play" else 0.8                         # the sign is about a quarter of the width of the metal
        if lit:
            c.glow(lambda g, f: _symbol(g, key, f, size), lit, 4, 1.0)
        _symbol(c, key, lit or (16, 16, 18), size)                           # engraved in it, dark when its lamp is off
    elif kind == "dome" and key.name != "fx_on":     # a black key with a dark rim, shaded from the top, as NUDGE
        if key.circle:
            cx, cy, r = key.circle
            x0, y0, x1, y1 = cx - r, cy - r, cx + r, cy + r
        else:
            x0, y0, x1, y1 = key.box
        rec = key.symbol == "rec"
        if rec and lit:
            c.glow(lambda g, f: _key_shape(g, key, f), lit, 5, 0.9)
        rim = (8, 8, 9) if key.label else (58, 59, 64)                     # SYNC and MASTER have no light rim
        _key_shape(c, key, (lit or _mix(key.color, (0, 0, 0), 0.35)) if rec else rim)   # REC's rim is red, as its centre
        gloss = L.GLOSSY_DOMES and key.circle
        top, bottom = ((30, 31, 35), (12, 12, 14)) if not down else ((48, 49, 54), (26, 26, 29))
        if gloss:
            top, bottom = (top[0] + 16, top[1] + 16, top[2] + 18), (6, 6, 8)
        inset = 5 if rec and not gloss else 2        # the DJS-1000's REC has a wide red rim
        c.gradient_rect((x0 + inset, y0 + inset, x1 - inset, y1 - inset), (y1 - y0) / 2 - inset, top, bottom, "v")
        if gloss:                           # a glossy cap: a soft white sheen across its upper half
            c.overlay(lambda d, m, col: d.ellipse((*m(cx - r * 0.62, cy - r * 0.84), *m(cx + r * 0.62, cy - r * 0.14)),
                                                  fill=col), (cx - r, cy - r, cx + r, cy), (255, 255, 255, 70), blur=1.5)
        if key.ridge:                       # a faint line along its middle
            c.line([(x0 + 12, (y0 + y1) / 2), (x1 - 12, (y0 + y1) / 2)], (62, 63, 68), 1.2)
        if key.label:                       # the word on a plate in the middle, which lights
            w, h = r * 0.82, r * 0.32
            if lit:
                c.glow(lambda g, f: g.rect((cx - w, cy - h, cx + w, cy + h), radius=3, fill=f), lit, 4, 0.8)
            c.rect((cx - w, cy - h, cx + w, cy + h), radius=3, fill=lit or _mix(key.color, (0, 0, 0), 0.66))
            c.text(cx, cy, key.label, key.font, fill=(18, 18, 20))
        elif key.symbol:
            _symbol(c, key, lit or _mix(key.color, (0, 0, 0), 0.35))
        elif key.circle and (key.lamp is not None or key.color != L.WHITE):   # a lamp in the middle
            if lit:
                c.glow(lambda g, f: g.circle(cx, cy, r * 0.3, fill=f), lit, 4, 1.0)
            c.circle(cx, cy, r * 0.28, fill=lit or _mix(key.color, (0, 0, 0), 0.6))
    else:                                   # dome
        dot = key.circle is not None and not key.label and not key.symbol and key.name != "fx_on"
        if lit and dot:
            cx, cy, r = key.circle
            c.glow(lambda g, f: g.circle(cx, cy, r * 0.3, fill=f), lit, 4, 1.0)
        elif lit:
            c.glow(lambda g, f: _key_shape(g, key, f), lit, 5, 0.9)
        rim = (74, 75, 80)
        if key.symbol == "rec" and key.circle:   # REC's rim is red, the same as its centre
            rim = lit or _mix(key.color, (0, 0, 0), 0.35)
        if key.name == "fx_on":                     # a thin dark rim, lit or not
            _key_shape(c, key, _mix(key.color, (0, 0, 0), 0.8))
        else:
            _key_shape(c, key, rim if dot else (lit or rim))
        fill = (20, 20, 22) if not down else (58, 60, 66)
        if key.name == "fx_on":                     # coloured right through, a lamp in the middle when lit
            fill = _mix(fill, key.color, 0.3 if not lit else 1.0)
        _key_shape(c, key, fill, inset=2 if key.name == "fx_on" else 3)
        if key.name == "fx_on" and not lit:        # unlit, still a little paler towards its middle
            cx, cy, r = key.circle
            c.overlay(lambda d, m, col: d.ellipse((*m(cx - r * 0.5, cy - r * 0.5), *m(cx + r * 0.5, cy + r * 0.5)), fill=col),
                      (cx - r, cy - r, cx + r, cy + r), (*_mix(key.color, (255, 255, 255), 0.3), 70), blur=r * 0.25)
        if key.name == "fx_on" and lit:
            cx, cy, r = key.circle
            c.glow(lambda g, f: g.circle(cx, cy, r * 0.45, fill=f), _mix(lit, (255, 255, 255), 0.6), 10, 0.85)
        if key.label:
            cx, cy, _ = key.circle
            c.text(cx, cy, key.label, key.font, fill=lit or PRINT)
        elif key.symbol:
            _symbol(c, key, lit or _mix(key.color, (0, 0, 0), 0.35))
        elif key.circle is None:                        # a pill: a light along its top edge
            x0, y0, x1, y1 = key.box
            c.shade_rect((x0 + 8, y0 + 4, x1 - 8, y0 + 9), (255, 255, 255, 40), radius=2, blur=1)
        elif key.circle and key.circle[2] > 12 and key.name != "fx_on":
            cx, cy, r = key.circle
            c.circle(cx, cy, r * 0.28, fill=lit or (48, 49, 53))


@lru_cache(maxsize=2048)
def _key_sprite(index, scale, level, rgb, down):
    key = L.KEYS[index]
    x0, y0, x1, y1 = key.bounds()
    c = _Canvas(x0 - GLOW, y0 - GLOW, x1 - x0 + 2 * GLOW, y1 - y0 + 2 * GLOW, scale)
    _draw_key(c, key, level, rgb, down)
    return c.done()


def key_sprite(index, scale, level=0, rgb=None, down=False):
    """(image, x, y): key `index` in a state, and where it goes, in pixels."""
    if rgb:                                 # nearby colours share a sprite
        rgb = tuple(c & 0xFC for c in rgb)
        if not any(rgb):
            rgb = None
    key = L.KEYS[index]
    x0, y0, _, _ = key.bounds()
    return (_key_sprite(index, scale, level, rgb, down),
            int((x0 - GLOW) * scale), int((y0 - GLOW) * scale))


GRIP_TEETH = 12                              # the teeth round every geared grip
GRIP_TURN = 2                                # the steps of a turn that move the grip by one tooth


GRIP_FLARE = 1.14                            # how much wider a grip is at its foot than at its top


# A grip's colours: its sides and its teeth, each from shade to light, its cap (its edge, then its top's two shades) and
# whether that top is spun metal or matte plastic lit from the top left. Dark is the usual matte grip, spun the same with a
# brushed cap, bright a spun one that catches more light, light a paler spun one.
GRIP_TONES = {
    "dark": (((12, 12, 14), (64, 65, 70)), ((22, 22, 25), (92, 94, 100)), ((12, 12, 14), (42, 43, 48), (24, 24, 27)), False),
    "spun": (((12, 12, 14), (64, 65, 70)), ((22, 22, 25), (92, 94, 100)), ((10, 10, 12), (20, 20, 23), (70, 71, 76)), True),
    "bright": (((10, 10, 12), (78, 79, 85)), ((18, 18, 21), (130, 132, 140)), ((8, 8, 10), (16, 16, 19), (100, 102, 108)), True),
    "light": (((36, 37, 41), (104, 106, 112)), ((48, 49, 54), (138, 140, 146)), ((34, 35, 39), (58, 59, 64), (136, 138, 144)), True),
}


def _grip(c, cx, cy, g, angle, tone="dark", shade=True):
    """A geared grip, g across its top, its sides flaring a little to its foot, its teeth turned by angle."""
    foot = g * GRIP_FLARE
    sides, teeth, cap, spun = GRIP_TONES[tone]
    if shade:
        c.circle(cx + min(1.5, g * 0.04), cy + min(2.5, g * 0.07), foot + 1, fill=(5, 5, 6))      # the shade it casts
    h = math.tau / GRIP_TEETH

    def tooth(a, rr):                   # one tooth's outline, rr across its tip
        return [(cx + rr * k * math.cos(t), cy + rr * k * math.sin(t)) for k, t in
                ((0.84, a - h / 2), (0.93, a - h / 2), (1, a - h / 4), (1, a + h / 4), (0.93, a + h / 2), (0.84, a + h / 2))]

    for i in range(GRIP_TEETH):         # the sloped sides carry the teeth down to the foot, lit from the top left
        a = angle + i * h
        c.poly(tooth(a, foot), _mix(*sides, (0.5 + 0.5 * math.cos(a + 3 * math.pi / 4)) ** 1.6))
    c.circle(cx, cy, foot * 0.86, fill=sides[0])
    for i in range(GRIP_TEETH):         # each tooth a ridge on the top's edge
        a = angle + i * h
        c.poly(tooth(a, g), _mix(*teeth, (0.5 + 0.5 * math.cos(a + 3 * math.pi / 4)) ** 1.6))
    c.circle(cx, cy, g * 0.86, fill=cap[0])
    if spun:                                                                # brushed round its centre
        _brushed(c, cx, cy, g * 0.8, cap[1], cap[2])
    else:                                                                   # matte, lit from the top left
        c.circle(cx - g * 0.03, cy - g * 0.04, g * 0.8, fill=cap[1])
        c.circle(cx + g * 0.02, cy + g * 0.03, g * 0.74, fill=cap[2])


def _draw_knob(c, knob, angle, down=False):
    cx, cy, r = knob.circle
    if knob.look == "selector":
        c.circle(cx, cy, r + (2 if L is layout_sp16 else 26), fill=(7, 7, 8))
        if L is layout_sp16:            # a geared knob in a narrow ring of black brushed metal, a thin white line round it
            c.circle(cx, cy, r, fill=(214, 216, 222))
            _brushed(c, cx, cy, r - 1.5, (8, 8, 10), (62, 63, 68))
            foot = r * 0.74
        else:                           # a geared knob in a white light strip, in a wide ring of black brushed metal
            _brushed(c, cx, cy, r + 18, (8, 8, 10), (62, 63, 68))
            c.circle(cx, cy, r + 18, outline=(4, 4, 5), width=1.5)
            c.glow(lambda g, f: g.circle(cx, cy, r - 3, fill=f), (230, 236, 255), 5, 0.7)
            c.circle(cx, cy, r - 3, fill=(240, 243, 250))
            foot = r - 12
        c.circle(cx, cy, foot, fill=(4, 4, 5))
        _grip(c, cx, cy, (foot - 1) / GRIP_FLARE, angle, "bright", shade=False)
        if down:
            c.shade_rect((cx - foot * 0.6, cy - foot * 0.6, cx + foot * 0.6, cy + foot * 0.6), (255, 255, 255, 28), radius=foot * 0.6)
        return
    if knob.look == "knob":     # an encoder: a wide flat base, a narrower geared grip, a cap
        c.circle(cx, cy, r, fill=(132, 134, 140))                           # the base's rim catches the light
        c.circle(cx, cy, r - 1.5, fill=(64, 66, 71))
        c.circle(cx, cy, r - 3, fill=(24, 24, 27))
        c.circle(cx, cy, r - 5, fill=(15, 15, 17))                          # the flat top of the base
        _grip(c, cx, cy, r * 0.47, angle)                                   # the grip, its teeth turning with the knob
    else:                                   # a pot is all grip, a light one a little smaller, some in a brushed ring
        if knob.ring:                       # the ring lies round the knob, which keeps its size
            _brushed(c, cx, cy, r + RING, (30, 31, 35), (150, 152, 158))
            c.circle(cx, cy, r + RING, outline=(4, 4, 5), width=1)
            c.circle(cx, cy, r + 0.5, fill=(4, 4, 5))
        g = (r - 1) / GRIP_FLARE * (0.85 if knob.grip == "light" else 1)
        _grip(c, cx, cy, g, angle, knob.grip)
    if knob.look != "pot":                  # an encoder turns without end: no mark
        return
    length, hw, cr = g * 0.97, 2.2, 1.8     # centre to edge, its corners a little rounded
    corners = ((length - cr, hw - cr, 0), (cr, hw - cr, 90), (cr, cr - hw, 180), (length - cr, cr - hw, 270))
    pts = [(u + cr * math.cos(math.radians(a0 + 15 * i)), v + cr * math.sin(math.radians(a0 + 15 * i)))
           for u, v, a0 in corners for i in range(7)]
    ca, sa = math.cos(angle), math.sin(angle)
    c.smooth_poly([(cx + u * ca - v * sa, cy + u * sa + v * ca) for u, v in pts], (235, 238, 245))


RING = 10                                    # the width of the brushed ring some pots sit in


def _knob_margin(knob):
    """How far a knob's drawing reaches from its centre."""
    _, _, r = knob.circle
    return r + 28 if knob.look == "selector" else r + 2 + (RING if knob.ring else 0)


@lru_cache(maxsize=512)
def _knob_sprite(index, scale, step, down):
    knob = L.KNOBS[index]
    cx, cy, r = knob.circle
    m = _knob_margin(knob)
    c = _Canvas(cx - m, cy - m, 2 * m, 2 * m, scale)
    if knob.look in ("knob", "selector"):  # its grip's teeth move on with each step
        angle = step * math.tau / (GRIP_TEETH * GRIP_TURN)
    else:                                   # a pot: 270 degrees from MIN to MAX
        angle = math.radians(135 + 270 * step / L.POT_STEPS)
    _draw_knob(c, knob, angle, down)
    return c.done()


def knob_pose(index, step):
    """The pose a knob is drawn in at `step`: an endless knob's grip repeats, a pot stops at its ends."""
    knob = L.KNOBS[index]
    return step % GRIP_TURN if knob.look in ("knob", "selector") else max(0, min(L.POT_STEPS, step))


def knob_sprite(index, scale, step=0, down=False):
    knob = L.KNOBS[index]
    cx, cy, r = knob.circle
    m = _knob_margin(knob)
    step = knob_pose(index, step)
    return (_knob_sprite(index, scale, step, down),
            int((cx - m) * scale), int((cy - m) * scale))


@lru_cache(maxsize=8)
def slider_cap(scale):
    # a very dark cap, longer than the first, with a rounded grip across its middle
    c = _Canvas(-44, -46, 88, 92, scale)
    c.gradient_rect((-40, -44, 40, 44), 6, (34, 35, 39), (9, 9, 11), "v")
    c.rect((-40, -44, 40, 44), radius=6, outline=(52, 54, 59), width=1.2)
    c.rect((-42, -19, 42, 19), radius=7, fill=(12, 12, 14))                          # the grip, a bar across the cap's middle,
    c.gradient_rect((-41, -18, 41, 0), 6, (26, 27, 31), (96, 98, 104), "v")         # rounding off from its ridge to both sides
    c.gradient_rect((-41, 0, 41, 18), 6, (96, 98, 104), (22, 23, 27), "v")
    c.line([(-42, 0), (42, 0)], (236, 238, 242), 3.2)                                # and the bright line on its ridge, end to end
    return c.done()


def _strip(c, outer):
    """The touch strip in the frame `outer`: a flat, coarse-grained surface. Its black bevel slopes down into it, so its
    bottom and right faces catch the light from the top left and its top and left ones are in shade."""
    _bevel(c, outer, L.STRIP_TOUCH)
    c.grain(L.STRIP_TOUCH, (20, 20, 22), (40, 41, 44))
    c.rect(L.STRIP_TOUCH, outline=(4, 4, 5), width=1)       # a hard line where the bevel meets the surface


def _real_body(c):
    """The case in black gloss plastic with a rim that catches the light, and the screen's housing, bevelled."""
    c.gradient_rect(L.BODY, 14, (42, 42, 45), (24, 24, 27), "v")           # about 33 in the middle, as the unit measures, lit from above
    c.rect(L.BODY, radius=14, outline=(66, 67, 72), width=2)
    bx0, by0, bx1, by1 = L.BODY
    c.line([(bx0 + 16, by0 + 3), (bx1 - 16, by0 + 3)], (104, 105, 110), 2)
    c.gradient_rect(L.TOP_BLOCK, 8, (13, 13, 15), (3, 3, 4), "v")                      # glass: black, as the pads' surround
    c.rect(L.TOP_BLOCK, radius=8, outline=(74, 75, 80), width=3)
    tx0, ty0, tx1, ty1 = L.TOP_BLOCK
    c.rect((tx0 + 5, ty0 + 5, tx1 - 5, ty1 - 5), radius=6, outline=(18, 18, 20), width=2)
    c.line([(tx0 + 12, ty0 + 2), (tx1 - 12, ty0 + 2)], (40, 40, 44), 2)          # its rim sinks to the glass: in shade at the top
    c.line([(tx0 + 12, ty1 - 2), (tx1 - 12, ty1 - 2)], (150, 151, 156), 2)       # and lit at the bottom and right
    c.line([(tx1 - 2, ty0 + 12), (tx1 - 2, ty1 - 12)], (124, 125, 130), 2)
    c.poly(L.KNOB_TRAY, (3, 3, 4))
    c.shade_poly([(tx1 - 150, ty0 + 4), (tx1 - 4, ty0 + 4), (tx1 - 4, ty0 + 200), (tx0 + 150, ty1 - 4), (tx0 + 4, ty1 - 4), (tx0 + 4, ty1 - 200)],
                 (255, 255, 255, 9), blur=5)                                  # and its streak of reflection
    # The unit's sides have a raised rail below the encoders, chamfered at both ends, its inner edge bright and a shade beside it.
    y0, y1 = 730, 1500
    for left in (True, False):
        def X(dx, left=left):
            return bx0 + dx if left else bx1 - dx
        c.shade_poly([(X(1), y0), (X(26), y0 + 26), (X(26), y1 - 26), (X(1), y1)], (255, 255, 255, 22))
        c.line([(X(26), y0 + 26), (X(26), y1 - 26)], (104, 105, 110), 2)
        c.line([(X(1), y0), (X(26), y0 + 26)], (92, 93, 98), 2)
        c.line([(X(1), y1), (X(26), y1 - 26)], (62, 63, 68), 2)
        c.line([(X(28), y0 + 28), (X(28), y1 - 28)], (10, 10, 12), 2)



def bg():
    """What is round the unit: pure black (the housing stands proud of the case, and nothing fills the corners beside it)."""
    return (0, 0, 0)


def set_layout(layout):
    global L
    L = layout
    for fn in (face, face_alpha, _key_sprite, _knob_sprite, slider_cap):
        fn.cache_clear()


@lru_cache(maxsize=4)
def face(scale):
    """The whole panel with every control unlit, as an RGB image."""
    return _face(scale, bg())


@lru_cache(maxsize=4)
def face_alpha(scale):
    """Where the unit is in face(scale): 255 on the housing, 0 round it (grey on the edge, as the edge is drawn). Found by drawing
    the face on black and on white: only what is round it differs."""
    from PIL import ImageChops
    black = face(scale).split()[1]
    white = _face(scale, (255, 255, 255)).split()[1]
    return ImageChops.subtract(Image.new("L", black.size, 255), ImageChops.subtract(white, black))


def _sp16_face(c):
    bx0, by0, bx1, by1 = L.BODY
    c.gradient_rect(L.BODY, 9, (31, 31, 34), (22, 22, 25), "v")        # near black, brushed along its width
    c.brushed((bx0 + 3, by0 + 3, bx1 - 3, by1 - 3), 9)
    c.rect(L.BODY, radius=9, outline=BODY_EDGE, width=2)
    c.gradient_rect((bx0 + 2, by0 + 2, bx1 - 2, by0 + 28), 6, (17, 17, 19), (49, 49, 53))
    c.line([(bx0 + 15, by0 + 28), (bx1 - 15, by0 + 28)], (86, 87, 92), 2)
    c.shade_poly([(bx0 + 30, by0 + 40), (bx0 + 1100, by0 + 40), (bx0 + 700, by0 + 420), (bx0 + 30, by0 + 560)],
                 (255, 255, 255, 12), blur=70)                     # a broad light across the upper face, strongest at the left
    c.gradient_rect((bx0 + 3, by1 - 65, bx1 - 3, by1 - 2), 6, (39, 39, 42), (24, 24, 27))
    c.brushed((bx0 + 5, by1 - 63, bx1 - 5, by1 - 4), 6, seed=11)
    for x0, x1 in ((bx0 + 2, bx0 + 22), (bx1 - 22, bx1 - 2)):
        c.gradient_rect((x0, by0 + 2, x1, by1 - 2), 5, (48, 48, 52), (14, 14, 17), "h")

    x0, y0, x1, y1 = L.TOP_BLOCK
    # the screen's bezel: glossy black in a dark rim
    _bevel(c, L.TOP_BLOCK, L.LCD)
    c.rect(L.LCD, fill=(0, 0, 0))

    # flush with the face, its rim catching the light from the top
    x0, y0, x1, y1 = L.STRIP_PANEL
    c.rect(L.STRIP_PANEL, radius=7, fill=(46, 47, 52))
    c.gradient_rect((x0 + 1.5, y0 + 1.5, x1 - 1.5, y1 - 1.5), 6, (24, 24, 27), GLOSS)
    c.shade_poly([(x0 + 2, y0 + 2), (x1 - 2, y0 + 2), (x1 - 2, y0 + 116), (x0 + 2, y0 + 168)],
                 (255, 255, 255, 12), blur=2)
    _strip(c, L.STRIP)

    c.rect(L.USB_PORT, radius=5, fill=(5, 5, 6), outline=(80, 82, 88), width=2)
    x0, y0, x1, y1 = L.USB_PORT
    _usb_flap(c, (x0 + 5, y0 + 6, x1 - 5, y1 - 44))
    c.line([(x0 + 7, y1 - 41), (x1 - 7, y1 - 41)], (49, 50, 54), 2)
    stop = next(k for k in L.KEYS if k.name == "usb_stop").circle
    c.line([(stop[0] + 40, stop[1]), (x0 - 20, stop[1])], (142, 143, 148), 2)       # USB STOP's line toward the port

    x0, y0, x1, y1 = L.FILTER_PANEL
    # The box's top line stops short of its two titles, LOW PASS and HIGH PASS
    gaps = [(t.x - font(t.size).getlength(t.text) / 2 - 9, t.x + font(t.size).getlength(t.text) / 2 + 9)
            for t in L.TEXTS if t.text in ("LOW PASS", "HIGH PASS")]
    (a0, a1), (b0, b1) = sorted(gaps)
    c.line([(a0, y0), (x0, y0), (x0, y1), (x1, y1), (x1, y0), (min(b1, x1), y0)], (142, 143, 148), 2)
    c.line([(a1, y0), (b0, y0)], (142, 143, 148), 2)
    c.line([(680, y0 + 13), (680, y1 - 13)], (142, 143, 148), 2)
    active = next(k for k in L.KEYS if k.name == "filter")
    c.line([(x1, active.circle[1]), (active.circle[0] - active.well, active.circle[1])], (142, 143, 148), 2)   # on to ACTIVE
    for knob in L.KNOBS:
        cx, cy, r = knob.circle
        if knob.look == "knob":
            _draw_knob(c, knob, 0)
        if knob.look == "pot":
            _pot_scale(c, knob)

    for x in L.STEP_X[::4]:
        c.rect((x - 26, 785, x + 26, 801), outline=PRINT, width=1.5)
    _wells(c)
    for text in L.TEXTS:
        _print(c, text)
    for key in L.KEYS:
        _draw_key(c, key, 0, None, False)


def _face(scale, background):
    c = _Canvas(0, 0, L.W, L.H, scale, fill=(*background, 255))
    if L is layout_sp16:
        _sp16_face(c)
        return c.done().convert("RGB")
    _real_body(c)
    x0, y0, x1, y1 = L.LCD
    # the screen sits in a bevel, as on the SP-16
    b = L.SCREEN_BEVEL
    _bevel(c, (x0 - b, y0 - b, x1 + b, y1 + b), L.LCD)
    c.rect(L.LCD, fill=(0, 0, 0))
    # The selector's panel and the FX strip of hatching (the real unit has neither plate, nor a patch round FX).
    c.grain((46, 566, 294, 588), (58, 59, 63), (66, 67, 71))
    c.grain((200, 316, 354, 384), (40, 41, 45), (47, 48, 52))
    # USB port.
    c.rect(L.USB_PORT, radius=5, fill=(190, 192, 198))
    ux0, uy0, ux1, uy1 = L.USB_PORT
    c.rect((ux0 + 7, uy0 + 7, ux1 - 7, uy1 - 14), radius=2, fill=(16, 16, 18))
    _usb_flap(c, (ux0 + 9, uy0 + 9, ux1 - 9, uy1 - 22))
    # MODE block.
    # MODE block, and the touch strip's well with its LEDs: black, with a faint sheen from the top as on the SP-16.
    for box in ((82, 766, 276, 864), L.STRIP):
        c.rect(box, radius=6, fill=(10, 10, 12), outline=(52, 53, 57), width=2)
        x0, y0, x1, y1 = box
        d = min(x1 - x0, y1 - y0)                # a slant across its top, within it
        c.shade_poly([(x0 + 3, y0 + 3), (x1 - 3, y0 + 3), (x1 - 3, y0 + d * 0.5), (x0 + 3, y0 + d * 0.9)],
                     (255, 255, 255, 13), blur=3)
    _strip(c, L.STRIP_FRAME)
    hold = next(k for k in L.KEYS if k.name == "hold")
    hx, hy, _ = hold.circle
    for y in (922, 1006, 1090, 1174):    # a bracket for each length, 1/4's and 1/2's joined at a dot that leads to HOLD
        if y != 1090:
            c.line([(248, y + 6), (258, y + 6), (258, y + 30)], (200, 203, 208), 2)
        if y != 1006:
            c.line([(258, y + 52), (258, y + 76), (248, y + 76)], (200, 203, 208), 2)
    c.circle(258, hy, 3.5, fill=(200, 203, 208))           # the lines stop short of it
    c.line([(258, 1058), (258, hy - 7)], (200, 203, 208), 2)
    c.line([(258, hy + 7), (258, 1120)], (200, 203, 208), 2)
    c.line([(265, hy), (hx - hold.well, hy)], (200, 203, 208), 2)
    # Pads.
    px0, py0, px1, py1 = L.PAD_FRAME
    # a chrome frame round a glossy black surface with a streak of reflection across it
    c.rect(L.PAD_FRAME, radius=6, fill=(30, 30, 33))
    f = 9                                                               # bevelled: lit from the top left
    c.poly([(px0, py0), (px1, py0), (px1 - f, py0 + f), (px0 + f, py0 + f)], (176, 178, 184))
    c.poly([(px0, py0), (px0 + f, py0 + f), (px0 + f, py1 - f), (px0, py1)], (128, 130, 136))
    c.poly([(px1, py0), (px1, py1), (px1 - f, py1 - f), (px1 - f, py0 + f)], (40, 41, 45))
    c.poly([(px0, py1), (px1, py1), (px1 - f, py1 - f), (px0 + f, py1 - f)], (24, 24, 27))
    c.rect(L.PAD_FRAME, radius=2, outline=(14, 14, 16), width=1.5)
    c.rect((px0 + f, py0 + f, px1 - f, py1 - f), radius=3, fill=(2, 2, 3))
    c.shade_poly([(px1 - 9, py0 + 9), (px1 - 9, py0 + 150), (px0 + 9, py1 - 220), (px0 + 9, py1 - 400)], (255, 255, 255, 13), blur=4)
    c.line([(px0 + 14, py0 + 3), (px1 - 14, py0 + 3)], (250, 251, 253), 2)
    # Tempo slider.
    # a plate a little lighter than the case, sunk in it: shaded evenly round its edge
    c.rect(L.SLIDER_FRAME, radius=8, fill=(44, 44, 48))
    fx0, fy0, fx1, fy1 = L.SLIDER_FRAME
    for k in range(8):
        c.rect((fx0 + k, fy0 + k, fx1 - k, fy1 - k), radius=max(1, 8 - k), outline=_mix((8, 8, 9), (44, 44, 48), (k / 8) ** 0.8), width=1.5)
    sx, st, sb = L.SLIDER
    c.rect((sx - 4, st - 18, sx + 4, sb + 18), radius=3, fill=(4, 4, 5))
    for i in range(41):
        y = st + (sb - st) * i / 40
        half = 40 if i % 10 == 0 else 30
        c.line([(sx - half, y), (sx - 8, y)], (150, 152, 158), 1.5)
        c.line([(sx + 8, y), (sx + half, y)], (150, 152, 158), 1.5)
    for i in range(57):
        y = st + 22 + (sb - st - 44) * i / 56
        if abs(y - (st + sb) / 2) > 12:
            c.circle(1250, y, 1.1, fill=(170, 172, 178))
    # NUDGE's bezel, step marks and frames.
    # one rocker: a dark rim round two halves and a ridged middle
    c.rect((1216, 1446, 1412, 1500), radius=27, fill=(8, 8, 9), outline=(58, 59, 64), width=1.5)
    c.gradient_rect((1303, 1453, 1325, 1493), 0, (24, 25, 28), (12, 12, 14))
    c.rect((1233, 572, 1394, 650), radius=39, fill=(44, 44, 48))   # SYNC and MASTER's patch, lighter than the case
    for knob in L.KNOBS:                    # LEVEL/DEPTH's band, as round the SP-16's CUTOFF
        if knob.scale:
            _pot_scale(c, knob)
    for n in (0, 4, 8, 12):
        x, y = L.STEP_X[n % 8], L.STEP_Y[n // 8] - 71
        c.rect((x - 31, y - 10, x + 31, y + 10), outline=PRINT, width=1.5)
    _wells(c)
    _level_marks(c)
    # what stands on the face casts a little shade
    for knob in L.KNOBS:
        if knob.look == "knob":                      # (the encoder is round and even, with no shade to one side)
            cx, cy, r = knob.circle
            c.shade_circle(cx, cy + 5, r + 1, (0, 0, 0, 150), blur=6)
    for key in L.KEYS:
        if key.circle:
            cx, cy, r = key.circle
            c.shade_circle(cx, cy + 4, r * (REAL_BIG if key.kind == "big" else 1), (0, 0, 0, 130), blur=5)
        elif key.kind == "rect" and not key.name.startswith("nudge"):   # a rocker sits flush in its rim: no shade
            x0, y0, x1, y1 = key.box
            c.shade_rect((x0, y0 + 4, x1, y1 + 5), (0, 0, 0, 110), radius=8, blur=4)
    for t in L.TEXTS:
        _print(c, t)
    for knob in L.KNOBS:
        if knob.look == "knob":
            _draw_knob(c, knob, 0)
    for key in L.KEYS:
        _draw_key(c, key, 0, None, False)
    return c.done().convert("RGB")


# The Commit Collective mark (the same drawing as deckbench's icon): a closed path of relative moves, cubics and verticals in a 1000 x 480
# box, y up, and a dot. On a black square, scaled .8 and moved by (100, 308), as in the icon's SVG.
CC_PATH = ("m0 0c0-68-57-123-125-120-61 2.7-111 53-114 114-3.3 69 52 126 120 126v120c-131 0-238-105-240-236-.96-63-48-119-111-123-70-5.2-129 50-129 120 "
           "0 66 54 120 120 120v120c-142 0-254-123-238-267 13-113 105-202 219-211 80-6.3 151 26 199 81 44-50 108-82 180-82 133 0 240 107 240 240z")
CC_DOT = (940, 60, 60)


def _cc_outline():
    """The mark's outline as a list of (x, y) points in the 1000 x 1000 square of the icon (the curves cut into short lines)."""
    import re
    x = y = 0.0
    points = []
    tokens = re.findall(r"[mcvz]|-?\d*\.?\d+", CC_PATH)
    i = 0
    cmd = None
    while i < len(tokens):
        if tokens[i] in "mcvz":
            cmd = tokens[i]
            i += 1
            if cmd == "z":
                continue
        if cmd == "m":
            x, y = x + float(tokens[i]), y + float(tokens[i + 1])
            i += 2
            points.append((x, y))
        elif cmd == "v":
            y += float(tokens[i])
            i += 1
            points.append((x, y))
        elif cmd == "c":
            c = [float(t) for t in tokens[i:i + 6]]
            i += 6
            p0, p1, p2, p3 = (x, y), (x + c[0], y + c[1]), (x + c[2], y + c[3]), (x + c[4], y + c[5])
            for k in range(1, 25):
                t = k / 24.0
                u = 1 - t
                points.append((u ** 3 * p0[0] + 3 * u * u * t * p1[0] + 3 * u * t * t * p2[0] + t ** 3 * p3[0],
                               u ** 3 * p0[1] + 3 * u * u * t * p1[1] + 3 * u * t * t * p2[1] + t ** 3 * p3[1]))
            x, y = p3
    return points


def _cc_place(px, py):
    """A point of the mark (path at (719, 240), y up) in the icon's 1000 x 1000 square."""
    return 100 + 0.8 * (719 + px), 308 + 0.8 * (480 - (240 + py))


def cc_icon(size=256):
    """The Commit Collective mark, white on black, as deckbench's icon has it: a Pillow RGBA image."""
    k = 4
    n = size * k
    img = Image.new("RGBA", (n, n), (0, 0, 0, 255))
    d = ImageDraw.Draw(img)
    f = n / 1000.0
    d.polygon([(a * f, b * f) for a, b in (_cc_place(*p) for p in _cc_outline())], fill=(255, 255, 255, 255))
    cx, cy = _cc_place(CC_DOT[0] - 719, CC_DOT[1] - 240)
    r = CC_DOT[2] * 0.8 * f
    d.ellipse(((cx * f - r), (cy * f - r), (cx * f + r), (cy * f + r)), fill=(255, 255, 255, 255))
    return img.resize((size, size), Image.LANCZOS)


def icon(size=256):
    """The app's icon: the unit seen from above, a screen over a grid of sixteen pads, a few lit. Drawn like the rest, at four
    times the size and scaled down; returns a Pillow RGBA image."""
    k = 4
    n = size * k
    img = Image.new("RGBA", (n, n), (0, 0, 0, 0))
    d = ImageDraw.Draw(img)
    u = n / 256.0
    d.rounded_rectangle((0, 0, n - 1, n - 1), radius=int(54 * u), fill=BODY_EDGE)
    d.rounded_rectangle((6 * u, 6 * u, n - 1 - 6 * u, n - 1 - 6 * u), radius=int(48 * u), fill=GLOSS)
    d.rounded_rectangle((24 * u, 24 * u, 232 * u, 96 * u), radius=int(12 * u), fill=(3, 4, 6), outline=(70, 72, 78), width=max(1, int(3 * u)))
    wave = [(36, 62), (62, 62), (74, 40), (88, 84), (102, 48), (116, 76), (130, 62), (150, 62), (162, 44), (176, 80), (190, 62), (220, 62)]
    d.line([(x * u, y * u) for x, y in wave], fill=(235, 62, 48), width=max(1, int(5 * u)), joint="curve")
    lit = {0: (235, 62, 48), 3: (235, 62, 48), 5: (46, 120, 235), 9: (46, 120, 235), 10: (242, 176, 48), 12: (235, 62, 48), 15: (235, 62, 48)}
    for i in range(16):
        col, row = i % 4, i // 4
        x0, y0 = (24 + col * 54) * u, (112 + row * 34) * u
        d.rounded_rectangle((x0, y0, x0 + 46 * u, y0 + 28 * u), radius=int(7 * u), fill=lit.get(i, UNLIT_PAD))
    return img.resize((size, size), Image.LANCZOS)
