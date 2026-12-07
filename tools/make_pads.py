"""Controller pictures for DW8's controller settings page (Options > Controller).

The game shows a flat DualShock 4 drawing (a 1024x512 texture) with white callout lines ending at
fixed points, where it prints the button's action. These put an Xbox One controller, a Switch Pro
Controller and a DualSense in its place: pictures from assets/controllers, cut out (the Switch one,
black and white, also put into the game's greys), fitted where the DualShock is, with the lines from their own buttons to
the same end points. make_glyphs.py saves them.
"""
import math
import os
from collections import deque

import numpy as np
from PIL import Image, ImageDraw

HERE = os.path.dirname(os.path.abspath(__file__))
ASSETS = os.path.join(HERE, '..', 'assets', 'controllers')

SIZE = (1024, 512)
SS = 4                       # lines drawn at 4x, then reduced
CX = 270                     # the controller's centre line (as in the game's drawing)
TOP = 16                     # the top of the game's DualShock 4 (its shoulders)
MAX_SIZE = (516, 262)        # about its width and height

WHITE = (255, 255, 255, 255)

# Callout end points (the game prints the actions there): left side x=27, right side x=512.
LEFT_ENDS = {'l2': 5.5, 'l1': 68.5}
RIGHT_ENDS = {'r2': 5.5, 'r1': 68.5, 'triangle': 131.5, 'circle': 194.5, 'cross': 257.5,
              'square': 320.5}
LINE = 4

# Per picture: the file, how its tones map to the game's greys (luminance 0..1 -> grey), and
# where its buttons are (picture pixels; radius for the face buttons; shoulders: the points the
# trigger and bumper lines go to). The face buttons by position: top, right, bottom, left.
PICTURES = {
    'xbox': {
        'file': 'xbox_one.png',
        'tones': None,                      # its own colours
        'shadow_below': 392,
        'face': {'triangle': (387, 149), 'circle': (420, 181), 'cross': (387, 214),
                 'square': (355, 181)},
        'radius': 14,
        'width': 430,
        'l2': (112, 116), 'l1': (150, 101), 'r2': (400, 116), 'r1': (362, 101),
    },
    'switch': {
        'file': 'switch_pro.webp',
        'tones': [(0.0, 20), (0.15, 24), (0.5, 70), (1.0, 150)],
        'cut_white': True,
        'face': {'triangle': (254, 113), 'circle': (274, 133), 'cross': (254, 154),
                 'square': (233, 133)},
        'radius': 10,
        'width': 440,
        'l2': (88, 77), 'l1': (66, 96), 'r2': (262, 77), 'r1': (284, 96),
    },
    'ps5': {
        'file': 'dualsense.png',
        'tones': None,                      # its own colours (white)
        'face': {'triangle': (375, 190), 'circle': (403, 217), 'cross': (375, 245),
                 'square': (348, 217)},
        'radius': 13,
        'width': 470,
        'l2': (132, 150), 'l1': (156, 158), 'r2': (380, 150), 'r1': (356, 158),
    },
}


# ---- Picture -----------------------------------------------------------------------------------

def cut_white(im):
    """Alpha for a dark drawing on a light background: the light area joined to the border goes
    (its edge pixels partly), light parts inside the drawing stay."""
    a = np.asarray(im.convert('RGB')).astype(np.float32)
    lum = a.mean(-1)
    h, w = lum.shape
    light = lum > 200
    bg = np.zeros((h, w), bool)
    # The border frame some pictures have (grey) goes too, and the flood starts there.
    bg[:2] = bg[-2:] = True
    bg[:, :2] = bg[:, -2:] = True
    queue = deque(zip(*np.nonzero(bg)))
    while queue:
        y, x = queue.popleft()
        for yy, xx in ((y - 1, x), (y + 1, x), (y, x - 1), (y, x + 1)):
            if 0 <= yy < h and 0 <= xx < w and light[yy, xx] and not bg[yy, xx]:
                bg[yy, xx] = True
                queue.append((yy, xx))
    # The drawing's anti-aliased edge: grey pixels next to the background, partly transparent.
    near = np.zeros_like(bg)
    near[1:] |= bg[:-1]
    near[:-1] |= bg[1:]
    near[:, 1:] |= bg[:, :-1]
    near[:, :-1] |= bg[:, 1:]
    alpha = np.where(bg, 0.0, 255.0)
    edge = near & ~bg
    alpha[edge] = np.clip((255 - lum[edge]) / 235 * 255, 0, 255)
    rgb = np.where(edge[..., None], 0, a)
    return Image.fromarray(np.dstack([rgb, alpha]).astype(np.uint8), 'RGBA')


def flatten(im, tones):
    """The game's flat finish: luminance through the tone map to its blue-tinted greys; colours
    kept, a little darker and less saturated."""
    a = np.asarray(im).astype(np.float32)
    rgb, alpha = a[..., :3], a[..., 3]
    lum = (rgb @ np.array([0.299, 0.587, 0.114], np.float32)) / 255
    xs, ys = zip(*tones)
    grey = np.interp(lum, xs, ys)
    tint = np.interp(grey, (20, 120), (7, 0))          # the game's greys lean blue when dark
    flat = np.dstack([grey, grey, grey + tint])
    sat = (rgb.max(-1) - rgb.min(-1)) / 255
    colour = rgb * 0.8 + rgb.mean(-1, keepdims=True) * 0.2
    t = np.clip((sat - 0.25) * 2.5, 0, 1)[..., None]
    out = flat * (1 - t) + colour * 0.85 * t
    return Image.fromarray(np.dstack([np.clip(out, 0, 255), alpha]).astype(np.uint8), 'RGBA')


def picture(style):
    spec = PICTURES[style]
    im = Image.open(os.path.join(ASSETS, spec['file']))
    im = cut_white(im) if spec.get('cut_white') else im.convert('RGBA')
    if 'shadow_below' in spec:
        # The drop shadow under the grips: light grey below the given row.
        a = np.asarray(im).copy()
        lum = a[..., :3].mean(-1)
        rows = np.arange(a.shape[0])[:, None]
        a[(rows >= spec['shadow_below']) & (lum > 140), 3] = 0
        im = Image.fromarray(a, 'RGBA')
    if spec['tones'] is None:
        return im, spec
    return flatten(im, spec['tones']), spec


# ---- Callouts ----------------------------------------------------------------------------------

def callout(d, center, radius, end, clear_x=None):
    """A line from a button's edge to an end point, as the game draws them: a diagonal from the
    button, then horizontal; a long drop goes straight down first."""
    ax, ay = center
    ex, ey = end
    side = 1 if ex > ax else -1
    dy = ey - ay
    room = max(0.0, abs(ex - ax) - 22)
    if abs(dy) < 1:
        pts = [(ax, ay), (ex, ey)]
    elif clear_x is not None:
        # Straight out past the buttons beside it first, then down (45 degrees, steeper when
        # there is no room).
        turn = max(clear_x * side, (ex - side * (22 + abs(dy))) * side) * side
        pts = [(ax, ay), (turn, ay), (ex - side * 22, ey), (ex, ey)]
        if abs(ex - side * 22 - turn) > abs(dy) + 0.5:
            pts[2:2] = [(turn + side * abs(dy), ey)]
    elif abs(dy) <= 1.3 * room:
        run = min(abs(dy), room)
        pts = [(ax, ay), (ax + side * run, ey), (ex, ey)]
    else:
        pts = [(ax, ay), (ax, ey - math.copysign(room, dy)), (ax + side * room, ey), (ex, ey)]
    # Start at the button's edge: cut the path `radius` from the centre.
    left = radius
    while len(pts) > 1:
        (x0, y0), (x1, y1) = pts[0], pts[1]
        seg = math.hypot(x1 - x0, y1 - y0)
        if seg > left:
            pts[0] = (x0 + (x1 - x0) * left / seg, y0 + (y1 - y0) * left / seg)
            break
        left -= seg
        pts.pop(0)
    d.line([(x * SS, y * SS) for x, y in pts], fill=WHITE, width=LINE * SS, joint='curve')


def draw(style):
    pic, spec = picture(style)
    box = pic.getbbox()
    pic = pic.crop(box)
    scale = min(spec['width'] / pic.width, MAX_SIZE[1] / pic.height)
    w, h = int(round(pic.width * scale)), int(round(pic.height * scale))
    x0, y0 = int(round(CX - w / 2)), TOP

    def place(p):
        return (x0 + (p[0] - box[0]) * scale, y0 + (p[1] - box[1]) * scale)

    out = Image.new('RGBA', SIZE, (0, 0, 0, 0))
    out.alpha_composite(pic.resize((w, h), Image.LANCZOS), (x0, y0))
    lines = Image.new('RGBA', (SIZE[0] * SS, SIZE[1] * SS), (0, 0, 0, 0))
    d = ImageDraw.Draw(lines)
    r = spec['radius'] * scale
    callout(d, place(spec['l2']), 2, (27, LEFT_ENDS['l2']))
    callout(d, place(spec['l1']), 2, (27, LEFT_ENDS['l1']))
    callout(d, place(spec['r2']), 2, (512, RIGHT_ENDS['r2']))
    callout(d, place(spec['r1']), 2, (512, RIGHT_ENDS['r1']))
    face = {k: place(p) for k, p in spec['face'].items()}
    for kind, pos in face.items():
        # The top button's line passes over the right one, clear of it.
        clear = face['circle'][0] + r + 8 if kind == 'triangle' else None
        callout(d, pos, r, (512, RIGHT_ENDS[kind]), clear)
    out.alpha_composite(lines.resize(SIZE, Image.LANCZOS))
    return out
