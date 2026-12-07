"""The minimap's player arrow (16x16 RGBA8, key f3ea82143517843f) redrawn as vector art at 8x.

python tools/make_arrow_hd.py <out dir> [preview.png]

The game's 16 px icon is a chevron: dark green outline, mint fill, brighter strokes along both
legs, a notch at the base, soft edges. Drawn at 4x supersampling of 128 px, in display colours,
stored BGRA like the game's UI textures (make_glyphs.py), full mips (make_hd.py writer).
"""
import os
import sys

import numpy as np
from PIL import Image, ImageDraw, ImageFilter

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import make_hd  # noqa: E402

KEY = 'f3ea82143517843f'
SIZE, SS = 128, 4
OUTLINE = (0, 43, 21)      # display order (stored 21,43,0)
FILL = (37, 217, 101)
MID = (61, 243, 155)
BRIGHT = (80, 251, 196)


def chevron(scale, inset=0.0):
    """The arrow polygon in 16 px units (pixel centres from the game's alpha), scaled, inset."""
    c = 8.0
    pts = [(c, 1.2), (12.9, 14.6), (10.2, 14.6), (c, 10.4), (5.8, 14.6), (3.1, 14.6)]
    if inset:
        # move every point toward the shape's centroid (simple, fine for a convex-ish chevron)
        cx, cy = c, 10.0
        pts = [(x + (cx - x) * inset, y + (cy - y) * inset) for x, y in pts]
    return [(x * scale, y * scale) for x, y in pts]


def draw():
    s = SIZE * SS / 16.0
    img = Image.new('RGBA', (SIZE * SS, SIZE * SS), (0, 0, 0, 0))
    # soft outer glow (the game's 63/150 alpha fringe)
    glow = Image.new('L', img.size, 0)
    ImageDraw.Draw(glow).polygon(chevron(s), fill=255)
    glow = glow.filter(ImageFilter.GaussianBlur(SS * 3))
    g = Image.new('RGBA', img.size, OUTLINE + (0,))
    g.putalpha(glow.point(lambda v: int(v * 0.55)))
    img.alpha_composite(g)
    d = ImageDraw.Draw(img)
    d.polygon(chevron(s), fill=OUTLINE + (255,))                 # outline
    d.polygon(chevron(s, 0.16), fill=FILL + (255,))              # body
    d.polygon(chevron(s, 0.30), fill=MID + (255,))               # lighter centre
    # bright strokes along both legs, just inside the outline
    p = chevron(s, 0.22)
    w = int(SS * 2.2)
    d.line([p[5], p[0], p[1]], fill=BRIGHT + (255,), width=w, joint='curve')
    d.line([p[4], p[3], p[2]], fill=MID + (255,), width=int(w * 0.6), joint='curve')
    return img.resize((SIZE, SIZE), Image.LANCZOS)


def main():
    out = sys.argv[1]
    im = draw()
    a = np.asarray(im).copy()
    stored = a[..., [2, 1, 0, 3]].copy()  # display -> stored (BGRA) order
    os.makedirs(out, exist_ok=True)
    path = os.path.join(out, f'{KEY}_16x16_vector.dds')
    make_hd.save_dds(path, make_hd.mips(stored), 28)
    print(path)
    if len(sys.argv) > 2:
        bg = Image.new('RGBA', (SIZE * 2, SIZE), (45, 45, 45, 255))
        bg.alpha_composite(im, (SIZE, 0))
        old = make_hd.load_rgba8(os.path.join(os.path.dirname(out), 'dump',
                                              f'{KEY}_16x16_R8G8B8A8Unorm.dds'))[0][..., [2, 1, 0, 3]]
        bg.alpha_composite(Image.fromarray(old.copy(), 'RGBA').resize((SIZE, SIZE), Image.BILINEAR))
        bg.resize((SIZE * 4, SIZE * 2), Image.NEAREST).save(sys.argv[2])


if __name__ == '__main__':
    main()
