"""Xbox and Nintendo Switch button glyphs for DW8's prompts, made from the game's PS4 ones.

python tools/make_glyphs.py <dump dir> <textures dir>

<dump dir> holds the game's glyphs dumped by UC_TEX_DUMP=1 (tex_replace.h); the results go to
<textures dir>/glyphs-xbox and glyphs-switch as <key>_<name>.dds, the key of the PS4 texture
they replace. Needs Pillow and numpy.

The buttons keep the game's look: the PS4 button bodies with the symbol or label taken off (each
pixel from the glyphs where it is not part of a symbol), then the new letter or label drawn in
the same manner.
"""
import os
import struct
import sys

import numpy as np
from PIL import Image, ImageDraw, ImageFilter, ImageFont

HERE = os.path.dirname(os.path.abspath(__file__))
FONT = os.path.join(HERE, '..', 'gpu', 'third_party', 'fonts', 'BarlowCondensed-Bold.ttf')

# The game's PS4 glyphs (64x64 RGBA unless noted), by the key the port gives them.
FACE = {'triangle': '876c282677689b0a', 'cross': 'c5211d1a3769cc25',
        'square': '7635cf7fe21cebbf', 'circle': '782b7b9a926f92d2'}
SHOULDER = {'l1': '195520625562bebc', 'l2': '84505a27252bcf1f',
            'r1': '7e0245db40b5195d', 'r2': '88f9e24b5d580d4d'}
OPTIONS = '10d9aca24b82c018'                   # 128x64: "OPTIONS" over the button
PRESS = {'press': 'af4ee2a6c827b76e',          # 1024x128 "PRESS TOUCH PAD BUTTON" (title)
         'press_blur': '19236b7a68698cee',     # 1024x128, the same blurred (its fade in)
         'press_2p': 'f4aa8ac4a9c726a8'}       # 512x64 "2P PRESS TOUCH PAD BUTTON"
CONTROLLER = '7bc82b0df323dc0e'                # 1024x512 DualShock 4 drawing (Options > Controller)
PROMPTS = '96d47f0365a69f44'                   # 256x128 BC3: the in-stage prompts' symbols

# Physical positions: PS4 triangle/circle/cross/square are top/right/bottom/left.
STYLES = {
    'xbox': {
        'face': {'triangle': ('Y', (246, 200, 60)), 'circle': ('B', (236, 84, 72)),
                 'cross': ('A', (120, 200, 80)), 'square': ('X', (80, 150, 236))},
        'shoulder': {'l1': 'LB', 'l2': 'LT', 'r1': 'RB', 'r2': 'RT'},
        'menu': 'menu', 'back': 'view',
    },
    'switch': {
        'face': {'triangle': ('X', (236, 236, 236)), 'circle': ('A', (236, 236, 236)),
                 'cross': ('B', (236, 236, 236)), 'square': ('Y', (236, 236, 236))},
        'shoulder': {'l1': 'L', 'l2': 'ZL', 'r1': 'R', 'r2': 'ZR'},
        'menu': 'plus', 'back': 'minus',
    },
}


# ---- DDS ---------------------------------------------------------------------------------------

# DW8 keeps its UI textures as blue-green-red in RGBA images (the texture descriptors swap red and
# blue back), and dumps and replacements hold the stored order: here images are in screen colours,
# swapped when read and written.

def load_dds(path):
    b = open(path, 'rb').read()
    h, w = struct.unpack_from('<II', b, 12)
    dxgi = struct.unpack_from('<I', b, 128)[0]
    assert dxgi in (28, 29), (path, dxgi)
    return Image.frombytes('RGBA', (w, h), b[148:148 + w * h * 4], 'raw', 'BGRA')


def save_dds(path, im):
    w, h = im.size
    header = [0] * 37
    header[0] = 0x20534444
    header[1] = 124
    header[2] = 0x1 | 0x2 | 0x4 | 0x1000 | 0x8
    header[3], header[4], header[5], header[7] = h, w, w * 4, 1
    header[19], header[20], header[21] = 32, 0x4, 0x30315844  # 'DX10'
    header[27] = 0x1000
    header[32], header[33], header[35] = 28, 3, 1              # R8G8B8A8_UNORM, 2D, 1 layer
    with open(path, 'wb') as f:
        f.write(struct.pack('<37I', *header))
        f.write(im.convert('RGBA').tobytes('raw', 'BGRA'))


# ---- Helpers -----------------------------------------------------------------------------------

def arr(im):
    return np.asarray(im).astype(np.float32)


def blank_from(images, is_mark):
    """Per pixel, the mean of the images where is_mark(image) is False there."""
    stack = np.stack([arr(i) for i in images])
    marks = np.stack([is_mark(a) for a in stack])
    keep = ~marks
    weight = keep.sum(0)[..., None]
    mean = (stack * keep[..., None]).sum(0) / np.maximum(weight, 1)
    return mean, weight[..., 0] == 0


def inpaint(a, hole, usable=None):
    """Fills the hole pixels from their neighbours (only `usable` ones), outside in."""
    a = a.copy()
    hole = hole.copy()
    while hole.any():
        known = ~hole if usable is None else usable & ~hole
        acc = np.zeros_like(a)
        cnt = np.zeros(hole.shape, np.float32)
        for dy, dx in ((-1, 0), (1, 0), (0, -1), (0, 1), (-1, -1), (-1, 1), (1, -1), (1, 1)):
            k = np.roll(np.roll(known, dy, 0), dx, 1)
            v = np.roll(np.roll(a, dy, 0), dx, 1)
            acc += v * k[..., None]
            cnt += k
        fill = hole & (cnt > 0)
        if not fill.any():
            break
        a[fill] = acc[fill] / cnt[fill][..., None]
        hole &= ~fill
    return a


def saturated(a):
    """The coloured symbol and its glow (grown by 2 pixels)."""
    rgb = a[..., :3]
    mark = (rgb.max(-1) - rgb.min(-1) > 24) & (a[..., 3] > 8)
    grown = Image.fromarray((mark * 255).astype(np.uint8)).filter(ImageFilter.MaxFilter(5))
    return np.asarray(grown) > 0


def font(size):
    return ImageFont.truetype(FONT, size)


def text_layer(size, text, px, center, fill=(255, 255, 255, 255), stroke=0,
               stroke_fill=(0, 0, 0, 255), squeeze=1.0):
    """Text drawn at 4x and reduced: smooth edges at 64 px."""
    s = 4
    big = Image.new('RGBA', (size[0] * s, size[1] * s), (0, 0, 0, 0))
    d = ImageDraw.Draw(big)
    f = font(px * s)
    box = d.textbbox((0, 0), text, font=f, stroke_width=stroke * s)
    tw, th = box[2] - box[0], box[3] - box[1]
    layer = Image.new('RGBA', (tw + 8, th + 8), (0, 0, 0, 0))
    ImageDraw.Draw(layer).text((4 - box[0], 4 - box[1]), text, font=f, fill=fill,
                               stroke_width=stroke * s, stroke_fill=stroke_fill)
    if squeeze != 1.0:
        layer = layer.resize((max(1, int(layer.width * squeeze)), layer.height), Image.LANCZOS)
    big.alpha_composite(layer, (int(center[0] * s - layer.width / 2),
                                int(center[1] * s - layer.height / 2)))
    return big.resize(size, Image.LANCZOS)


# ---- Face buttons ------------------------------------------------------------------------------

def blank_face(src):
    """The round button without its symbol."""
    images = [load_dds(src[k]) for k in FACE.values()]
    base, hole = blank_from(images, saturated)
    base = inpaint(base, hole)
    return Image.fromarray(np.clip(base, 0, 255).astype(np.uint8), 'RGBA')


def face_buttons(src, style):
    images = {n: load_dds(src[k]) for n, k in FACE.items()}
    base = blank_face(src)
    # The symbols' centre and size: the top face of the button.
    marks = np.zeros((64, 64), bool)
    for im in images.values():
        marks |= saturated(arr(im))
    ys, xs = np.nonzero(marks)
    cx, cy = (xs.min() + xs.max() + 1) / 2, (ys.min() + ys.max() + 1) / 2
    out = {}
    for name, (letter, color) in style['face'].items():
        im = base.copy()
        dark = tuple(int(c * 0.45) for c in color) + (255,)
        glow = text_layer((64, 64), letter, 34, (cx, cy + 1), fill=color + (255,), stroke=1,
                          stroke_fill=dark)
        soft = glow.filter(ImageFilter.GaussianBlur(1.6))
        a = np.asarray(soft).copy()
        a[..., 3] = (a[..., 3] * 0.55).astype(np.uint8)
        im.alpha_composite(Image.fromarray(a, 'RGBA'))
        im.alpha_composite(glow)
        out[FACE[name]] = (name, im)
    return out


# ---- Shoulder buttons --------------------------------------------------------------------------

def shoulder_buttons(src, style):
    images = {n: load_dds(src[k]) for n, k in SHOULDER.items()}

    def label(a):
        rgb = a[..., :3]
        white = (rgb.min(-1) > 150) & (a[..., 3] > 8)
        # The label's black outline: dark pixels next to white ones.
        w = Image.fromarray((white * 255).astype(np.uint8)).filter(ImageFilter.MaxFilter(9))
        return np.asarray(w) > 0

    base, uncovered = blank_from(list(images.values()), label)
    # The button body: what shows of it beside and below the labels, a rectangle up to the top
    # of its sides; where every label covers it, filled from around (inpaint). Above it, nothing.
    body = np.zeros((64, 64), bool)
    for im in images.values():
        a = arr(im)
        body |= (a[..., 3] > 8) & ~label(a)
    ys, xs = np.nonzero(body)
    rect = np.zeros((64, 64), bool)
    rect[ys.min():ys.max() + 1, xs.min():xs.max() + 1] = True
    base[~rect] = 0
    base = inpaint(base, uncovered & rect, usable=rect)
    base[uncovered & ~rect] = 0
    base = Image.fromarray(np.clip(base, 0, 255).astype(np.uint8), 'RGBA')

    # The label box: union of the PS4 labels' white parts.
    marks = np.zeros((64, 64), bool)
    for im in images.values():
        a = arr(im)
        marks |= (a[..., :3].min(-1) > 150) & (a[..., 3] > 8)
    ys, xs = np.nonzero(marks)
    cx, cy = (xs.min() + xs.max() + 1) / 2, (ys.min() + ys.max() + 1) / 2
    height = ys.max() - ys.min() + 1
    out = {}
    for name, text in style['shoulder'].items():
        im = base.copy()
        im.alpha_composite(text_layer((64, 64), text, int(height * 1.32), (cx, cy), stroke=2,
                                      squeeze=1.0 if len(text) < 2 else 0.92))
        out[SHOULDER[name]] = (name, im)
    return out


# ---- OPTIONS: the menu button ------------------------------------------------------------------

def icon_layer(kind, size, center, scale, fill=(236, 236, 236, 255)):
    s = 4
    big = Image.new('RGBA', (size[0] * s, size[1] * s), (0, 0, 0, 0))
    d = ImageDraw.Draw(big)
    cx, cy, r = center[0] * s, center[1] * s, scale * s
    if kind == 'menu':      # three bars
        for i in (-1, 0, 1):
            y = cy + i * r * 0.42
            d.rounded_rectangle((cx - r * 0.6, y - r * 0.11, cx + r * 0.6, y + r * 0.11),
                                radius=r * 0.1, fill=fill)
    elif kind == 'view':    # two overlapping windows
        w = r * 0.62
        d.rounded_rectangle((cx - w, cy - w * 0.95, cx + w * 0.3, cy + w * 0.35),
                            radius=r * 0.1, outline=fill, width=max(1, int(r * 0.16)))
        d.rounded_rectangle((cx - w * 0.3, cy - w * 0.35, cx + w, cy + w * 0.95),
                            radius=r * 0.1, fill=fill)
    elif kind in ('plus', 'minus'):
        t = r * 0.14
        d.rounded_rectangle((cx - r * 0.62, cy - t, cx + r * 0.62, cy + t), radius=t, fill=fill)
        if kind == 'plus':
            d.rounded_rectangle((cx - t, cy - r * 0.62, cx + t, cy + r * 0.62), radius=t,
                                fill=fill)
    return big.resize(size, Image.LANCZOS)


def menu_button(src, style):
    im = load_dds(src[OPTIONS])
    a = arr(im)
    # The button: the grey blob under the text; the text: the rows above it.
    rgb = a[..., :3]
    white = (rgb.min(-1) > 150) & (a[..., 3] > 8)
    # The text: the first run of rows with white (the oval below has a light highlight).
    rows = np.nonzero(white.any(1))[0]
    run_end = rows[0]
    while run_end + 1 in rows:
        run_end += 1
    white[run_end + 1:] = False
    ys, xs = np.nonzero(white)
    # The PS4 oval goes; a small round button like the face buttons takes its place, from the
    # text's foot to the oval's bottom.
    below = a.copy()
    below[:ys.max() + 5] = 0
    by, bx = np.nonzero(below[..., 3] > 128)
    bottom = int(by.max()) + 1
    width = int(bx.max() - bx.min() + 1)
    cx = float(bx.min() + bx.max() + 1) / 2
    # The round button as drawn (its transparent margin cropped), as wide as the oval is tall.
    face = blank_face(src)
    face = face.crop(face.getbbox())
    bw = int(round(width * 1.15))
    bh = int(round(bw * face.height / face.width))
    face = face.resize((bw, bh), Image.LANCZOS)
    out = Image.new('RGBA', im.size, (0, 0, 0, 0))
    left, top = int(round(cx - bw / 2)), bottom - bh
    out.alpha_composite(face, (left, top))
    # The icon on the top face (the button's side shows below it).
    out.alpha_composite(icon_layer(style['menu'], im.size, (cx, top + bh * 0.44), bw * 0.34))
    tcx, tcy = (xs.min() + xs.max() + 1) / 2, (ys.min() + ys.max() + 1) / 2
    out.alpha_composite(text_layer(im.size, 'MENU', int((ys.max() - ys.min() + 1) * 1.45),
                                   (tcx, tcy), stroke=2))
    return {OPTIONS: ('options', out)}


# ---- "PRESS TOUCH PAD BUTTON" ------------------------------------------------------------------

def words(a, gap):
    """Column spans of the words (columns with ink, split at gaps of `gap` empty columns)."""
    ink = (a[..., 3] > 40).any(0)
    spans, start, empty = [], None, 0
    for x, on in enumerate(ink):
        if on:
            if start is None:
                start = x
            empty = 0
            end = x
        elif start is not None:
            empty += 1
            if empty >= gap:
                spans.append((start, end + 1))
                start = None
    if start is not None:
        spans.append((start, end + 1))
    return spans


def press_texture(src, key, style, two_player):
    if key == PRESS['press_blur']:
        # The blurred one: the sharp result blurred, as bright as the original.
        sharp = press_texture(src, PRESS['press'], style, False)[PRESS['press']][1]
        orig = arr(load_dds(src[key]))
        out = arr(sharp.filter(ImageFilter.GaussianBlur(3)))
        out[..., 3] *= orig[..., 3].max() / max(1.0, out[..., 3].max())
        return {key: ('press_blur', Image.fromarray(np.clip(out, 0, 255).astype(np.uint8)))}
    im = load_dds(src[key])
    a = arr(im)
    w, h = im.size
    # Word columns from the sharp core (alpha high), padded by the glow.
    core = a.copy()
    core[..., 3] = np.where(a[..., 3] > 200, a[..., 3], 0)
    spans = words(core, gap=max(4, w // 128))
    # PRESS, TOUCH, PAD, BUTTON (2P first on the two-player one).
    if two_player:
        spans = spans[:2] + [spans[-1]]   # 2P, PRESS, BUTTON
    else:
        spans = [spans[0], spans[-1]]     # PRESS, BUTTON
    pad = max(3, w // 100)
    pieces = [im.crop((max(0, s - pad), 0, min(w, e + pad), h)) for s, e in spans]
    ys = np.nonzero((a[..., 3] > 200).any(1))[0]
    cap = int(ys.max() - ys.min() + 1)
    mid = float(ys.min() + ys.max() + 1) / 2
    space = int(cap * 0.45)
    # The icon in the letters' manner: their gradient, the glow from the original's colour.
    icon = icon_layer(style['back'], (int(cap * 1.5), h), (cap * 0.75, mid), cap * 0.85)
    letters = a[a[..., 3] > 200]
    top = a[ys.min():ys.min() + 2][a[ys.min():ys.min() + 2][..., 3] > 200][..., :3].mean(0)
    bottom = a[ys.max() - 1:ys.max() + 1][a[ys.max() - 1:ys.max() + 1][..., 3] > 200][..., :3].mean(0)
    ia = arr(icon)
    t = np.clip((np.arange(h) - ys.min()) / max(1, cap - 1), 0, 1)[:, None, None]
    ia[..., :3] = top * (1 - t) + bottom * t
    icon = Image.fromarray(np.clip(ia, 0, 255).astype(np.uint8), 'RGBA')
    halo = a[(a[..., 3] > 20) & (a[..., 3] < 160)]
    if len(halo) and len(letters):
        glow_color = tuple(int(c) for c in np.median(halo[..., :3], 0))
        glow = Image.new('RGBA', icon.size, glow_color + (0,))
        ga = np.asarray(icon.split()[3].filter(ImageFilter.GaussianBlur(cap * 0.12)))
        glow.putalpha(Image.fromarray(np.clip(ga * 1.4, 0, 255).astype(np.uint8)))
        glow.alpha_composite(icon)
        icon = glow
    parts = pieces[:-1] + [icon, pieces[-1]]
    total = sum(p.width for p in parts) + space * (len(parts) - 1) - 2 * pad * (len(parts) - 1)
    # Same centre as the original text.
    ink = np.nonzero((a[..., 3] > 40).any(0))[0]
    x = int((ink.min() + ink.max() + 1) / 2 - total / 2)
    out = Image.new('RGBA', (w, h), (0, 0, 0, 0))
    for p in parts:
        out.alpha_composite(p, (max(0, x), 0))
        x += p.width + space - 2 * pad
    return {key: ('press_2p' if two_player else 'press', out)}


def ps5_symbol(name, size, center, extent, stroke):
    """A DualSense symbol as a coverage mask: thin single lines, no fill. `extent` is the
    symbol's width in pixels, `stroke` its line width."""
    s = 4
    big = Image.new('L', (size[0] * s, size[1] * s), 0)
    d = ImageDraw.Draw(big)
    cx, cy, r, w = center[0] * s, center[1] * s, extent * s / 2, max(1, int(stroke * s))
    if name == 'circle':
        d.ellipse((cx - r, cy - r, cx + r, cy + r), outline=255, width=w)
    elif name == 'cross':
        k = r * 0.86
        for sx in (-1, 1):
            d.line((cx - k, cy - sx * k, cx + k, cy + sx * k), fill=255, width=w)
    elif name == 'square':
        k = r * 0.8
        d.rectangle((cx - k, cy - k, cx + k, cy + k), outline=255, width=w)
    elif name == 'triangle':
        h = r * 1.732
        top, bottom = cy - h * 0.62, cy + h * 0.38
        d.line((cx - r, bottom, cx, top, cx + r, bottom, cx - r, bottom, cx, top), fill=255,
               width=w, joint='curve')
    return big.resize(size, Image.LANCZOS)


def ps5_face_buttons(src):
    """DualSense: light, colourless caps with thin grey symbols (the game's button shape and
    shading, brightened; its dark outline kept so they read on bright scenes)."""
    base = arr(blank_face(src))
    lum = base[..., :3].mean(-1, keepdims=True)
    # The body's greys lifted towards white, the outline (darkest) left dark.
    lift = np.clip((lum - 28) / 30, 0, 1)
    cap = base.copy()
    cap[..., :3] = base[..., :3] * (1 - lift) + (255 - (255 - lum) * 0.32) * lift
    cap[..., 2:3] += lift * 4                       # a cool white, like the controller
    # The symbols sit where the PS4 ones do (the top face), thinner and smaller as on the pad.
    marks = np.zeros((64, 64), bool)
    for key in FACE.values():
        marks |= saturated(arr(load_dds(src[key])))
    ys, xs = np.nonzero(marks)
    cx, cy = (xs.min() + xs.max() + 1) / 2, (ys.min() + ys.max() + 1) / 2
    extent = (xs.max() - xs.min() + 1) * 0.62
    out = {}
    for name, key in FACE.items():
        t = arr(ps5_symbol(name, (64, 64), (cx, cy), extent, extent * 0.1))[..., None] / 255
        im = cap.copy()
        im[..., :3] = im[..., :3] * (1 - t) + np.array([104, 107, 117], np.float32) * t
        out[key] = (name, Image.fromarray(np.clip(im, 0, 255).astype(np.uint8), 'RGBA'))
    return out


# ---- In-stage prompts: the outline atlas ------------------------------------------------------

def prompt_symbol(mask, color, shadow=64, fill=86, edge=5):
    """A symbol in the atlas's manner from its coverage: a full-alpha outline, the inside at a
    third, one colour, a faint shadow down-right. edge=0: the mask drawn solid (line art)."""
    m = np.asarray(mask).astype(np.float32) / 255
    if edge:
        eroded = np.asarray(mask.filter(ImageFilter.MinFilter(edge))).astype(np.float32) / 255
        alpha = np.maximum(np.clip(m - eroded, 0, 1) * 255, m * fill)
    else:
        alpha = m * 255
    out = np.zeros(m.shape + (4,), np.uint8)
    out[..., 3] = np.clip(np.roll(np.roll(m, 1, 0), 1, 1) * shadow, 0, 255).astype(np.uint8)
    sym = np.zeros(m.shape + (4,), np.uint8)
    sym[..., :3] = color
    sym[..., 3] = np.clip(alpha, 0, 255).astype(np.uint8)
    im = Image.fromarray(out, 'RGBA')
    im.alpha_composite(Image.fromarray(sym, 'RGBA'))
    return im


def prompt_text(text, height, max_width, size=(64, 64), center=(32, 32)):
    """`text` as a coverage mask: caps `height` px tall, no wider than `max_width`."""
    s = 4
    f = font(int(height * 1.38 * s))
    d = ImageDraw.Draw(Image.new('L', (1, 1)))
    box = d.textbbox((0, 0), text, font=f)
    layer = Image.new('L', (box[2] - box[0] + 8, box[3] - box[1] + 8), 0)
    ImageDraw.Draw(layer).text((4 - box[0], 4 - box[1]), text, font=f, fill=255)
    layer = layer.crop(layer.getbbox())
    w, h = layer.size
    th = height * s
    tw = min(max_width * s, w * th / h)
    layer = layer.resize((max(1, int(tw)), int(th)), Image.LANCZOS)
    big = Image.new('L', (size[0] * s, size[1] * s), 0)
    big.paste(layer, (int(center[0] * s - layer.width / 2), int(center[1] * s - layer.height / 2)))
    return big.resize(size, Image.LANCZOS)


def prompt_atlas(src, style_name):
    """The atlas the in-stage prompts ("press X to mount") draw from: 64x64 cells, circle cross
    triangle square over L1 L2 R1 R2. Colours are in screen order here (unlike the RGBA UI
    textures). PS5: the symbols in the DualSense's grey; the shoulder labels kept."""
    if PROMPTS not in src:
        return {}
    orig = Image.open(src[PROMPTS]).convert('RGBA')
    out = orig.copy()
    a = arr(orig)
    cells = {'circle': 0, 'cross': 1, 'triangle': 2, 'square': 3,
             'l1': 4, 'l2': 5, 'r1': 6, 'r2': 7}
    for name, i in cells.items():
        x0, y0 = (i % 4) * 64, (i // 4) * 64
        cell = a[y0:y0 + 64, x0:x0 + 64]
        ys, xs = np.nonzero(cell[..., 3] > 20)
        if style_name == 'ps5':
            if name in FACE:
                # Thin light lines, no fill; a little smaller than the PS4 symbols.
                cx, cy = (xs.min() + xs.max() + 1) / 2, (ys.min() + ys.max() + 1) / 2
                if name == 'triangle':
                    cy = 32
                mask = ps5_symbol(name, (64, 64), (cx, cy), 48, 4.2)
                out.paste(prompt_symbol(mask, (226, 229, 236), fill=0, edge=0), (x0, y0))
            continue
        style = STYLES[style_name]
        if name in FACE:
            letter, color = style['face'][name]
            mask = prompt_text(letter, 46, 50)
        else:
            letter, color = style['shoulder'][name], (255, 255, 255)
            mask = prompt_text(letter, ys.max() - ys.min() + 1, 54,
                               center=(32, (ys.min() + ys.max() + 1) / 2))
        out.paste(prompt_symbol(mask, color), (x0, y0))
    return {PROMPTS: ('prompts', out)}


def save_bc3(path, im):
    im.convert('RGBA').save(path, 'DDS', pixel_format='DXT5')


def main(dump, dest):
    src = {}
    for f in os.listdir(dump):
        if f.endswith('.dds'):
            src[f[:16]] = os.path.join(dump, f)
    sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))  # embedded Python
    import make_pads
    for style_name in list(STYLES) + ['ps5']:
        out_dir = os.path.join(dest, 'glyphs-' + style_name)
        os.makedirs(out_dir, exist_ok=True)
        results = {}
        if style_name == 'ps5':
            results.update(ps5_face_buttons(src))
        else:
            style = STYLES[style_name]
            results.update(face_buttons(src, style))
            results.update(shoulder_buttons(src, style))
            results.update(menu_button(src, style))
            for name, key in PRESS.items():
                if key in src:
                    results.update(press_texture(src, key, style, name == 'press_2p'))
        results[CONTROLLER] = ('controller', make_pads.draw(style_name))
        for key, (name, im) in results.items():
            save_dds(os.path.join(out_dir, '%s_%s.dds' % (key, name)), im)
        for key, (name, im) in prompt_atlas(src, style_name).items():
            save_bc3(os.path.join(out_dir, '%s_%s.dds' % (key, name)), im)
            results[key] = (name, im)
        print(style_name, len(results), 'glyphs ->', out_dir)


if __name__ == '__main__':
    main(sys.argv[1], sys.argv[2])
