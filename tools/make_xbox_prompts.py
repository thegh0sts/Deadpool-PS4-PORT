#!/usr/bin/env python3
"""Draws the port's own Xbox button prompts and writes gpu/shim/bbport_button_art.h.

Each picture replaces one of the game's PlayStation button textures (found by the XXH3 of its bytes
in guest memory, BB_DUMP_TEXTURES), at the same size and format: BC3, one mip, rows of 4x4 blocks
left to right (the layout the texture cache uploads from). Drawn here from shapes and the launcher's
Barlow Condensed (OFL); nothing comes from the game. Run: python3 tools/make_xbox_prompts.py [--preview out.png]
"""
import sys
from pathlib import Path
import numpy as np
from PIL import Image, ImageDraw, ImageFont

ROOT = Path(__file__).resolve().parent.parent
FONT = ROOT / 'launcher/imgui/fonts/BarlowCondensed-ExtraBold.ttf'
SS = 8  # drawn at 8x, then scaled down

DISC = (24, 26, 30, 255)
GREY = (150, 150, 150, 255)
WHITE = (236, 236, 236, 255)
FACE = {'A': (92, 184, 46), 'B': (232, 72, 64), 'X': (52, 136, 232), 'Y': (240, 186, 30)}


def font(px):
    return ImageFont.truetype(str(FONT), px)


def text_mid(d, cx, cy, s, px, fill):
    f = font(px)
    l, t, r, b = d.textbbox((0, 0), s, font=f)
    d.text((cx - (l + r) / 2, cy - (t + b) / 2), s, font=f, fill=fill)


def face_button(size, letter):
    """A, B, X, Y: a light ring in the button's colour, a dark disc, the letter in the colour (brighter
    than the game's PlayStation ones, so they hold up against its comic lettering)."""
    n = size * SS
    im = Image.new('RGBA', (n, n), (0, 0, 0, 0)); d = ImageDraw.Draw(im)
    c = FACE[letter]
    light = tuple(min(255, int(v * 0.55 + 255 * 0.45)) for v in c)
    d.ellipse((n * 0.03, n * 0.03, n * 0.97, n * 0.97), fill=light + (255,))
    r = n * 0.11
    d.ellipse((n * 0.03 + r, n * 0.03 + r, n * 0.97 - r, n * 0.97 - r), fill=(18, 18, 22, 255))
    text_mid(d, n / 2, n / 2 + n * 0.02, letter, round(n * 0.66), c + (255,))
    return im


def shoulder(size, label, trigger):
    n = size * SS
    im = Image.new('RGBA', (n, n), (0, 0, 0, 0)); d = ImageDraw.Draw(im)
    w = max(2, round(n * 0.06))
    if trigger:  # a trigger seen from the front: rounded top, straight sides
        box = (n * 0.16, n * 0.06, n * 0.84, n * 0.94)
        d.rounded_rectangle(box, radius=n * 0.28, fill=GREY)
        d.rounded_rectangle((box[0] + w, box[1] + w, box[2] - w, box[3] - w), radius=n * 0.24, fill=DISC)
        text_mid(d, n / 2, n * 0.56, label, round(n * 0.46), WHITE)
    else:  # a bumper: wide, rounded
        box = (n * 0.03, n * 0.17, n * 0.97, n * 0.83)
        d.rounded_rectangle(box, radius=n * 0.2, fill=GREY)
        d.rounded_rectangle((box[0] + w, box[1] + w, box[2] - w, box[3] - w), radius=n * 0.16, fill=DISC)
        text_mid(d, n / 2, n / 2, label, round(n * 0.46), WHITE)
    return im


def stick(size, label):
    n = size * SS
    im = Image.new('RGBA', (n, n), (0, 0, 0, 0)); d = ImageDraw.Draw(im)
    w = max(2, round(n * 0.07))
    d.ellipse((n * 0.04, n * 0.04, n * 0.96, n * 0.96), fill=GREY)
    d.ellipse((n * 0.04 + w, n * 0.04 + w, n * 0.96 - w, n * 0.96 - w), fill=DISC)
    text_mid(d, n / 2, n / 2, label, round(n * 0.5), WHITE)
    return im


def dpad(size, direction):
    """Xbox's d-pad, one solid plus, with the arm for `direction` lit and an arrow beyond it (the game's
    PlayStation d-pad pictures: four arrows, the pad set off to leave room for the arrow)."""
    n = size * SS
    im = Image.new('RGBA', (n, n), (0, 0, 0, 0)); d = ImageDraw.Draw(im)
    cx, cy = {'up': (0.5, 0.6), 'down': (0.5, 0.4), 'left': (0.62, 0.5), 'right': (0.38, 0.5)}[direction]
    cx, cy = cx * n, cy * n
    arm, half = n * 0.29, n * 0.105  # from the centre to an arm's end; half an arm's width
    edge = max(2, round(n * 0.035))
    def plus(grow, fill):
        a, h = arm + grow, half + grow
        d.rounded_rectangle((cx - a, cy - h, cx + a, cy + h), radius=h * 0.45, fill=fill)
        d.rounded_rectangle((cx - h, cy - a, cx + h, cy + a), radius=h * 0.45, fill=fill)
    plus(edge, (12, 12, 14, 255))
    plus(0, (78, 78, 82, 255))
    dx, dy = {'up': (0, -1), 'down': (0, 1), 'left': (-1, 0), 'right': (1, 0)}[direction]
    # The lit arm: from the centre outwards.
    x0, x1 = sorted((cx + dx * half * 0.3, cx + dx * arm)) if dx else (cx - half, cx + half)
    y0, y1 = sorted((cy + dy * half * 0.3, cy + dy * arm)) if dy else (cy - half, cy + half)
    d.rounded_rectangle((x0, y0, x1, y1), radius=half * 0.45, fill=(226, 226, 226, 255))
    # The arrow beyond it.
    tip, base, wide = arm + n * 0.2, arm + n * 0.06, n * 0.085
    if dx:
        pts = [(cx + dx * tip, cy), (cx + dx * base, cy - wide), (cx + dx * base, cy + wide)]
    else:
        pts = [(cx, cy + dy * tip), (cx - wide, cy + dy * base), (cx + wide, cy + dy * base)]
    d.polygon(pts, fill=WHITE)
    return im


def view(size):  # View: two overlapping windows
    n = size * SS
    im = Image.new('RGBA', (n, n), (0, 0, 0, 0)); d = ImageDraw.Draw(im)
    w = max(2, round(n * 0.06))
    d.ellipse((n * 0.06, n * 0.06, n * 0.94, n * 0.94), fill=GREY)
    d.ellipse((n * 0.06 + w, n * 0.06 + w, n * 0.94 - w, n * 0.94 - w), fill=DISC)
    lw = max(2, round(n * 0.05))
    d.rounded_rectangle((n * 0.40, n * 0.30, n * 0.72, n * 0.56), radius=n * 0.03, outline=WHITE, width=lw)
    d.rounded_rectangle((n * 0.28, n * 0.44, n * 0.60, n * 0.70), radius=n * 0.03, fill=DISC, outline=WHITE, width=lw)
    return im.transpose(Image.FLIP_LEFT_RIGHT)  # the back window at the top left, as on the controller


def menu(size):  # Menu: three lines
    n = size * SS
    im = Image.new('RGBA', (n, n), (0, 0, 0, 0)); d = ImageDraw.Draw(im)
    w = max(2, round(n * 0.06))
    d.ellipse((n * 0.06, n * 0.06, n * 0.94, n * 0.94), fill=GREY)
    d.ellipse((n * 0.06 + w, n * 0.06 + w, n * 0.94 - w, n * 0.94 - w), fill=DISC)
    lw = max(2, round(n * 0.07))
    for y in (0.36, 0.5, 0.64):
        d.rounded_rectangle((n * 0.30, n * y - lw / 2, n * 0.70, n * y + lw / 2), radius=lw / 2, fill=WHITE)
    return im


# The game's texture (XXH3 of its guest bytes, its size) -> the picture in its place.
PROMPTS = [
    ('cross',        0x6bd50c5192ddf569, 64, lambda s: face_button(s, 'A')),
    ('cross_small',  0x04865c8d3b5b0105, 32, lambda s: face_button(s, 'A')),
    ('circle',       0x9461e058d8875ae1, 64, lambda s: face_button(s, 'B')),
    ('circle_small', 0xb60522904ad66155, 32, lambda s: face_button(s, 'B')),
    # The game's highlighted Circle (a glow ring around a smaller button): a plain full-size B, so
    # it matches A beside it.
    ('circle_glow',  0x9cf1b547377fa198, 64, lambda s: face_button(s, 'B')),
    ('square',       0x4915b4b3f3b90914, 32, lambda s: face_button(s, 'X')),
    ('triangle',     0xb60b2a8857794483, 32, lambda s: face_button(s, 'Y')),
    ('l1',           0x3b245d2d098eabb7, 32, lambda s: shoulder(s, 'LB', False)),
    ('r2',           0x675c660427e25340, 32, lambda s: shoulder(s, 'RT', True)),
    ('l2',           0x683b3421d77e38fd, 32, lambda s: shoulder(s, 'LT', True)),
    ('lstick',       0x7e3fa12bd7005da6, 32, lambda s: stick(s, 'LS')),
    ('rstick',       0x4d138e348231d6f3, 32, lambda s: stick(s, 'RS')),
    ('r3',           0x937edd070695a2b8, 32, lambda s: stick(s, 'RS')),
    ('dpad_up',      0x92574a01a7ab2c1d, 64, lambda s: dpad(s, 'up')),
    ('dpad_down',    0x1b488c132fbf52c9, 64, lambda s: dpad(s, 'down')),
    ('dpad_right',   0xc7f23532a780de53, 64, lambda s: dpad(s, 'right')),
    ('touchpad',     0x1e58edb5fb5dba20, 32, view),
    ('options',      0xfba47c5c9d31b739, 32, menu),
]


def render(make, size):
    big = make(size)
    return np.asarray(big.resize((size, size), Image.LANCZOS)).astype(np.float32)


def to565(c):
    r, g, b = (np.clip(np.round(c), 0, 255)).astype(int)
    return int((r * 31 + 127) // 255 << 11 | (g * 63 + 127) // 255 << 5 | (b * 31 + 127) // 255)


def from565(v):
    r, g, b = (v >> 11) & 31, (v >> 5) & 63, v & 31
    return np.array([(r << 3) | (r >> 2), (g << 2) | (g >> 4), (b << 3) | (b >> 2)], np.float32)


def bc3_block(px):
    """px: 16 x 4 floats (straight RGBA). BC3: 8 bytes alpha, 8 bytes colour (4-colour mode)."""
    a = px[:, 3]
    a0, a1 = int(round(a.max())), int(round(a.min()))
    if a0 == a1:
        alpha = bytes([a0, a1]) + bytes(6)
    else:
        pal = [a0, a1] + [((7 - i) * a0 + i * a1) / 7 for i in range(1, 7)]
        idx = [int(np.argmin([abs(v - p) for p in pal])) for v in a]
        bits = 0
        for i, k in enumerate(idx):
            bits |= k << (3 * i)
        alpha = bytes([a0, a1]) + bits.to_bytes(6, 'little')
    rgb = px[:, :3]
    seen = rgb[a > 8] if (a > 8).any() else rgb
    # Endpoints: the extremes along the colours' main axis.
    mean = seen.mean(0)
    axis = np.linalg.svd(seen - mean, full_matrices=False)[2][0] if len(seen) > 1 else np.array([1, 1, 1], np.float32)
    proj = (seen - mean) @ axis
    c0, c1 = to565(mean + axis * proj.max()), to565(mean + axis * proj.min())
    if c0 < c1:
        c0, c1 = c1, c0
    if c0 == c1:
        return alpha + c0.to_bytes(2, 'little') + c1.to_bytes(2, 'little') + bytes(4)
    e0, e1 = from565(c0), from565(c1)
    pal = [e0, e1, (2 * e0 + e1) / 3, (e0 + 2 * e1) / 3]
    bits = 0
    for i, p in enumerate(rgb):
        bits |= int(np.argmin([((p - q) ** 2).sum() for q in pal])) << (2 * i)
    return alpha + c0.to_bytes(2, 'little') + c1.to_bytes(2, 'little') + bits.to_bytes(4, 'little')


def bc3(img):
    h, w, _ = img.shape
    out = bytearray()
    for by in range(0, h, 4):
        for bx in range(0, w, 4):
            out += bc3_block(img[by:by + 4, bx:bx + 4].reshape(16, 4))
    return bytes(out)


def main():
    lines = ['// Generated by tools/make_xbox_prompts.py: the port\'s own Xbox button prompts (drawn from shapes',
             '// and Barlow Condensed, OFL). Each replaces one PlayStation button texture of the game, matched by',
             '// the XXH3 of its guest bytes; BC3, one mip, blocks in rows. Do not edit: run the tool.',
             '#pragma once', '#include <cstdint>', '', 'namespace BbButtonArt {',
             'struct Prompt { std::uint64_t ps_hash; std::uint32_t size; const char* name; const unsigned char* bc3; std::uint32_t bytes; };']
    previews = []
    for name, h, size, make in PROMPTS:
        img = render(make, size)
        data = bc3(img)
        assert len(data) == size * size, (name, len(data))
        previews.append(img)
        body = ','.join(f'0x{b:02x}' for b in data)
        lines.append(f'inline constexpr unsigned char k_{name}[{len(data)}] = {{{body}}};')
    lines.append('inline constexpr Prompt Prompts[] = {')
    for name, h, size, make in PROMPTS:
        lines.append(f'    {{0x{h:016x}ull, {size}, "{name}", k_{name}, {size * size}}},')
    lines += ['};', '} // namespace BbButtonArt', '']
    (ROOT / 'gpu/shim/bbport_button_art.h').write_text('\n'.join(lines))
    if len(sys.argv) > 2 and sys.argv[1] == '--preview':
        cell = 192
        sheet = Image.new('RGB', (cell * len(previews), cell), (40, 40, 40))
        for i, p in enumerate(previews):
            im = Image.fromarray(np.clip(p, 0, 255).astype(np.uint8), 'RGBA').resize((cell, cell), Image.NEAREST)
            bg = Image.new('RGBA', (cell, cell), (40, 40, 40, 255)); bg.alpha_composite(im)
            sheet.paste(bg.convert('RGB'), (i * cell, 0))
        sheet.save(sys.argv[2])


if __name__ == '__main__':
    main()
