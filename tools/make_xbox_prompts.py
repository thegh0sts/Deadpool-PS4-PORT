#!/usr/bin/env python3
"""Draws the port's own Xbox and keyboard-and-mouse button prompts and writes gpu/shim/bbport_button_art.h.

Each picture replaces one of the game's PlayStation button textures (found by the XXH3 of its bytes
in guest memory, BB_DUMP_TEXTURES), at the same size and format: BC3, one mip, rows of 4x4 blocks
left to right (the layout the texture cache uploads from). Drawn here from shapes and the launcher's
Barlow Condensed (OFL); nothing comes from the game. Run: python3 tools/make_xbox_prompts.py [--preview out.png]
"""
import sys
from pathlib import Path
import numpy as np
from PIL import Image, ImageChops, ImageDraw, ImageFont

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


KEY_TOP = (40, 40, 46, 255)
KEY_SIDE = (12, 12, 14, 255)
KEY_RIM = (150, 150, 158, 255)


def keycap(size, label, wide=False, arrow=None):
    """A key seen from the front: a light rim, a dark top over a darker side, the key's name in white.
    Wide keys (Space, Shift) fill the width at half the height."""
    n = size * SS
    im = Image.new('RGBA', (n, n), (0, 0, 0, 0)); d = ImageDraw.Draw(im)
    x0, x1 = (n * 0.02, n * 0.98) if wide else (n * 0.08, n * 0.92)
    y0, y1 = (n * 0.22, n * 0.78) if wide else (n * 0.08, n * 0.92)
    r, side, w = n * 0.14, n * 0.08, max(2, round(n * 0.05))
    d.rounded_rectangle((x0, y0, x1, y1), radius=r, fill=KEY_RIM)
    d.rounded_rectangle((x0 + w, y0 + w, x1 - w, y1 - w), radius=r - w, fill=KEY_SIDE)
    d.rounded_rectangle((x0 + w, y0 + w, x1 - w, y1 - w - side), radius=r - w, fill=KEY_TOP)
    cy = (y0 + y1 - side) / 2
    if arrow:  # an arrow key: a white triangle pointing its way
        k = n * 0.17
        dx, dy = {'up': (0, -1), 'down': (0, 1), 'left': (-1, 0), 'right': (1, 0)}[arrow]
        cx = n / 2
        tip = (cx + dx * k, cy + dy * k)
        back = (cx - dx * k * 0.7, cy - dy * k * 0.7)
        d.polygon([tip, (back[0] + dy * k, back[1] + dx * k), (back[0] - dy * k, back[1] - dx * k)], fill=WHITE)
        return im
    px = round(n * (0.30 if wide else 0.52 if len(label) == 1 else 0.36 if len(label) <= 3 else 0.27))
    f = font(px)
    while d.textbbox((0, 0), label, font=f)[2] > (x1 - x0) - 4 * w and px > 8:
        px -= 2; f = font(px)
    text_mid(d, n / 2, cy, label, px, WHITE)
    return im


def mouse(size, part):
    """A mouse from above: part 'left' or 'right' lights that button, 'move' draws arrows beside it."""
    n = size * SS
    im = Image.new('RGBA', (n, n), (0, 0, 0, 0)); d = ImageDraw.Draw(im)
    bw, bh = n * 0.50, n * 0.80
    x0, y0 = (n - bw) / 2, (n - bh) / 2
    x1, y1 = x0 + bw, y0 + bh
    w = max(2, round(n * 0.05))
    d.rounded_rectangle((x0, y0, x1, y1), radius=bw / 2, fill=KEY_RIM)
    d.rounded_rectangle((x0 + w, y0 + w, x1 - w, y1 - w), radius=bw / 2 - w, fill=KEY_TOP)
    split, mid = y0 + bh * 0.42, n / 2
    if part in ('left', 'right'):  # the button: the top quarter of the body on its side
        lit = Image.new('RGBA', (n, n), (0, 0, 0, 0)); ld = ImageDraw.Draw(lit)
        ld.rounded_rectangle((x0 + w, y0 + w, x1 - w, y1 - w), radius=bw / 2 - w, fill=WHITE)
        mask = Image.new('L', (n, n), 0); md = ImageDraw.Draw(mask)
        md.rectangle((x0, y0, mid, split) if part == 'left' else (mid, y0, x1, split), fill=255)
        im.paste(lit, (0, 0), ImageChops.multiply(lit.split()[3], mask))
    d.line((x0 + w, split, x1 - w, split), fill=KEY_RIM, width=w)
    d.line((mid, y0 + w, mid, split), fill=KEY_RIM, width=w)
    ww, wh = n * 0.05, n * 0.09
    d.rounded_rectangle((mid - ww, y0 + bh * 0.15, mid + ww, y0 + bh * 0.15 + wh * 2), radius=ww,
                        fill=WHITE if part == 'middle' else KEY_RIM)  # the wheel, lit for a middle click
    if part in ('side4', 'side5'):  # the side buttons, on the left: 5 (forward) above 4 (back)
        by = split + (n * 0.04 if part == 'side5' else n * 0.17)
        d.rounded_rectangle((x0 - n * 0.07, by, x0 + w, by + n * 0.10), radius=n * 0.03, fill=WHITE)
    if part in ('wheelup', 'wheeldown'):  # the wheel lit, an arrow beside it
        d.rounded_rectangle((mid - ww, y0 + bh * 0.15, mid + ww, y0 + bh * 0.15 + wh * 2), radius=ww, fill=WHITE)
        k, ty, sgn = n * 0.08, y0 + bh * 0.15 + wh, (-1 if part == 'wheelup' else 1)
        tx = x1 + n * 0.10
        d.polygon([(tx, ty + sgn * k), (tx - k, ty - sgn * k * 0.6), (tx + k, ty - sgn * k * 0.6)], fill=WHITE)
    if part == 'move':  # arrows left and right of it
        k = n * 0.09
        for dx in (-1, 1):
            tx = mid + dx * (bw / 2 + n * 0.20)
            d.polygon([(tx, n / 2), (tx - dx * k * 1.5, n / 2 - k), (tx - dx * k * 1.5, n / 2 + k)], fill=WHITE)
    return im


# The game's texture (XXH3 of its guest bytes, its size) -> the Xbox picture and the keyboard-and-mouse one
# (the port's default keys, src/runtime_pad.c bind_defaults) in its place.
# In menus (the main menu, or one over the game) Back is Escape (runtime_pad.c): the Circle prompts' keyboard picture there.
MENU_KBM = {n: (lambda s: keycap(s, 'ESC')) for n in ('circle', 'circle_small', 'circle_glow')}
# ...and Start (the start screen's "press Start") is Enter there.
MENU_KBM['options'] = lambda s: keycap(s, 'ENTER')
# ...and OK shows Enter (Space works too).
for _n in ('cross', 'cross_small'):
    MENU_KBM[_n] = lambda s: keycap(s, 'ENTER')

PROMPTS = [
    ('cross',        0x6bd50c5192ddf569, 64, lambda s: face_button(s, 'A'), lambda s: keycap(s, 'SPACE', True)),
    ('cross_small',  0x04865c8d3b5b0105, 32, lambda s: face_button(s, 'A'), lambda s: keycap(s, 'SPACE', True)),
    ('circle',       0x9461e058d8875ae1, 64, lambda s: face_button(s, 'B'), lambda s: keycap(s, 'SHIFT', True)),
    ('circle_small', 0xb60522904ad66155, 32, lambda s: face_button(s, 'B'), lambda s: keycap(s, 'SHIFT', True)),
    # The game's highlighted Circle (a glow ring around a smaller button): a plain full-size B, so
    # it matches A beside it.
    ('circle_glow',  0x9cf1b547377fa198, 64, lambda s: face_button(s, 'B'), lambda s: keycap(s, 'SHIFT', True)),
    ('square',       0x4915b4b3f3b90914, 32, lambda s: face_button(s, 'X'), lambda s: keycap(s, 'Q')),
    ('triangle',     0xb60b2a8857794483, 32, lambda s: face_button(s, 'Y'), lambda s: keycap(s, 'E')),
    ('l1',           0x3b245d2d098eabb7, 32, lambda s: shoulder(s, 'LB', False), lambda s: keycap(s, 'R')),
    ('r2',           0x675c660427e25340, 32, lambda s: shoulder(s, 'RT', True), lambda s: mouse(s, 'left')),
    ('l2',           0x683b3421d77e38fd, 32, lambda s: shoulder(s, 'LT', True), lambda s: mouse(s, 'right')),
    ('lstick',       0x7e3fa12bd7005da6, 32, lambda s: stick(s, 'LS'), lambda s: keycap(s, 'WASD')),
    ('rstick',       0x4d138e348231d6f3, 32, lambda s: stick(s, 'RS'), lambda s: mouse(s, 'move')),
    ('r3',           0x937edd070695a2b8, 32, lambda s: stick(s, 'RS'), lambda s: mouse(s, 'middle')),
    ('dpad_up',      0x92574a01a7ab2c1d, 64, lambda s: dpad(s, 'up'), lambda s: keycap(s, 'T')),
    ('dpad_down',    0x1b488c132fbf52c9, 64, lambda s: dpad(s, 'down'), lambda s: keycap(s, '3')),
    ('dpad_right',   0xc7f23532a780de53, 64, lambda s: dpad(s, 'right'), lambda s: keycap(s, '2')),
    ('touchpad',     0x1e58edb5fb5dba20, 32, view, lambda s: keycap(s, 'TAB')),
    ('options',      0xfba47c5c9d31b739, 32, menu, lambda s: keycap(s, 'ESC')),
]


# Every key a binding can name (SDL's scancode names, as src/runtime_pad.c reads them) and the mouse's
# inputs: the in-game prompts follow the player's own keys (texture_cache.cpp, runtime_key_for_prompt).
KEY_NAMES = (
    [chr(c) for c in range(ord('A'), ord('Z') + 1)] + [str(i) for i in range(1, 10)] + ['0'] +
    ['Return', 'Escape', 'Backspace', 'Tab', 'Space', '-', '=', '[', ']', '\\', '#', ';', "'", '`', ',', '.', '/',
     'CapsLock'] + [f'F{i}' for i in range(1, 13)] +
    ['PrintScreen', 'ScrollLock', 'Pause', 'Insert', 'Home', 'PageUp', 'Delete', 'End', 'PageDown',
     'Right', 'Left', 'Down', 'Up', 'Numlock', 'Keypad /', 'Keypad *', 'Keypad -', 'Keypad +', 'Keypad Enter'] +
    [f'Keypad {i}' for i in range(1, 10)] + ['Keypad 0', 'Keypad .', 'NonUSBackslash', 'Application',
     'Left Ctrl', 'Left Shift', 'Left Alt', 'Left GUI', 'Right Ctrl', 'Right Shift', 'Right Alt', 'Right GUI'])
KEY_LABELS = {
    'Return': 'ENTER', 'Escape': 'ESC', 'Backspace': 'BKSP', 'Space': 'SPACE', 'Tab': 'TAB', 'CapsLock': 'CAPS',
    'PrintScreen': 'PRTSC', 'ScrollLock': 'SCRLK', 'Pause': 'PAUSE', 'Insert': 'INS', 'Home': 'HOME',
    'PageUp': 'PGUP', 'Delete': 'DEL', 'End': 'END', 'PageDown': 'PGDN', 'Numlock': 'NUM',
    'Keypad Enter': 'ENTER', 'NonUSBackslash': '\\', 'Application': 'MENU',
    'Left Ctrl': 'CTRL', 'Left Shift': 'SHIFT', 'Left Alt': 'ALT', 'Left GUI': 'WIN',
    'Right Ctrl': 'R CTRL', 'Right Shift': 'R SHIFT', 'Right Alt': 'R ALT', 'Right GUI': 'R WIN',
}
ARROWS = {'Up': 'up', 'Down': 'down', 'Left': 'left', 'Right': 'right'}
MOUSE_PARTS = {'Mouse Left': 'left', 'Mouse Right': 'right', 'Mouse Middle': 'middle', 'Mouse 4': 'side4',
               'Mouse 5': 'side5', 'Wheel Up': 'wheelup', 'Wheel Down': 'wheeldown'}


def key_maker(name):
    if name in MOUSE_PARTS:
        return lambda s: mouse(s, MOUSE_PARTS[name])
    if name in ARROWS:
        return lambda s: keycap(s, '', arrow=ARROWS[name])
    label = KEY_LABELS.get(name) or (('N' + name[7:]) if name.startswith('Keypad ') else name.upper())
    return lambda s: keycap(s, label, wide=len(label) >= 4)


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
    lines = ['// Generated by tools/make_xbox_prompts.py: the port\'s own Xbox and keyboard-and-mouse button prompts (drawn from shapes',
             '// and Barlow Condensed, OFL). Each replaces one PlayStation button texture of the game, matched by',
             '// the XXH3 of its guest bytes; BC3, one mip, blocks in rows. Do not edit: run the tool.',
             '#pragma once', '#include <cstdint>', '', 'namespace BbButtonArt {',
             'struct Prompt { std::uint64_t ps_hash; std::uint32_t size; const char* name; const unsigned char* bc3; std::uint32_t bytes; const unsigned char* kbm; const unsigned char* kbm_menu; };']
    previews = []
    for name, h, size, make, make_kbm in PROMPTS:
        makers = [('', make), ('_kbm', make_kbm)]
        if name in MENU_KBM:
            makers.append(('_kbm_menu', MENU_KBM[name]))
        for suffix, maker in makers:
            img = render(maker, size)
            data = bc3(img)
            assert len(data) == size * size, (name, len(data))
            previews.append(img)
            body = ','.join(f'0x{b:02x}' for b in data)
            lines.append(f'inline constexpr unsigned char k_{name}{suffix}[{len(data)}] = {{{body}}};')
    lines.append('inline constexpr Prompt Prompts[] = {')
    for name, h, size, make, make_kbm in PROMPTS:
        menu = f'k_{name}_kbm_menu' if name in MENU_KBM else 'nullptr'
        lines.append(f'    {{0x{h:016x}ull, {size}, "{name}", k_{name}, {size * size}, k_{name}_kbm, {menu}}},')
    lines += ['};', '} // namespace BbButtonArt', '']
    (ROOT / 'gpu/shim/bbport_button_art.h').write_text('\n'.join(lines))
    keys = ['// Generated by tools/make_xbox_prompts.py: a keyboard-and-mouse prompt for every key a binding can',
            '// name, at the game\'s two prompt sizes (32 and 64), for the in-game prompts that follow the player\'s',
            '// own keys. BC3, one mip, blocks in rows. Do not edit: run the tool.',
            '#pragma once', '#include <cstdint>', '', 'namespace BbKeyArt {',
            'struct Key { const char* name; std::uint32_t size; const unsigned char* bc3; };']
    entries = []
    for i, name in enumerate(list(KEY_NAMES) + list(MOUSE_PARTS)):
        for size in (32, 64):
            data = bc3(render(key_maker(name), size))
            assert len(data) == size * size
            keys.append(f'inline constexpr unsigned char k_{i}_{size}[{len(data)}] = {{{",".join(f"0x{b:02x}" for b in data)}}};')
            cname = name.replace('\\', '\\\\').replace('"', '\\"')
            entries.append(f'    {{"{cname}", {size}, k_{i}_{size}}},')
    keys += ['inline constexpr Key Keys[] = {'] + entries + ['};', '} // namespace BbKeyArt', '']
    (ROOT / 'gpu/shim/bbport_key_art.h').write_text('\n'.join(keys))
    if len(sys.argv) > 2 and sys.argv[1] == '--preview':
        cell = 128
        cols = (len(previews) + 2) // 3
        sheet = Image.new('RGB', (cell * cols, cell * 3), (40, 40, 40))
        for i, p in enumerate(previews):
            im = Image.fromarray(np.clip(p, 0, 255).astype(np.uint8), 'RGBA').resize((cell, cell), Image.NEAREST)
            bg = Image.new('RGBA', (cell, cell), (40, 40, 40, 255)); bg.alpha_composite(im)
            sheet.paste(bg.convert('RGB'), ((i % cols) * cell, (i // cols) * cell))
        sheet.save(sys.argv[2])


if __name__ == '__main__':
    main()
