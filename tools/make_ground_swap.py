"""Replaces a DW8 tiling texture (terrain layer) with another image (e.g. a DW3 Remastered ground
material exported from the user's install), as an HD replacement for the port's texture loader.

  python tools/make_ground_swap.py <dw8 dump .dds> <source image> <out dir> <scale> [--suffix s]
      [--model x4.pth] [--match 1.0]

The source is resized (or AI-upscaled with --model when it is smaller) to the DW8 size x scale,
its colours are moved to the DW8 layer's per-channel mean and spread (--match: 0 = keep the
source's own colours, 1 = DW8's), and DW8's alpha (blend / data channel) is kept, resized.
Output: <key>_<w>x<h>_<suffix>.dds with a full mip chain, in the DW8 format (BC1/BC3).
"""
import argparse
import os
import sys

import numpy as np
from PIL import Image

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import make_hd  # noqa: E402


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('dump')
    ap.add_argument('source')
    ap.add_argument('out')
    ap.add_argument('scale', type=int)
    ap.add_argument('--suffix', default='swap')
    ap.add_argument('--model')
    ap.add_argument('--match', type=float, default=1.0)
    a = ap.parse_args()

    dw8, dxgi = make_hd.load_rgba8(a.dump)
    h, w = dw8.shape[:2]
    tw, th = w * a.scale, h * a.scale
    src = np.asarray(Image.open(a.source).convert('RGB'))
    # Tiling textures: wrap-pad before the model / resize so the borders stay seamless.
    p = 16
    sh, sw = src.shape[:2]
    src = np.pad(src, ((p, p), (p, p), (0, 0)), mode='wrap')
    s = 1
    if a.model and (sw < tw or sh < th):
        make_hd.load_model(a.model)
        src = make_hd.run_model(src)
        s = make_hd._model.scale
    fx, fy = tw / (sw * s), th / (sh * s)
    big = Image.fromarray(src).resize((round(src.shape[1] * fx), round(src.shape[0] * fy)), Image.LANCZOS)
    ox, oy = round(p * s * fx), round(p * s * fy)
    src = np.asarray(big)[oy:oy + th, ox:ox + tw].astype(np.float32)

    ref = dw8[..., :3].astype(np.float32)
    for c in range(3):
        sm, ss = src[..., c].mean(), src[..., c].std() + 1e-3
        rm, rs = ref[..., c].mean(), ref[..., c].std() + 1e-3
        moved = (src[..., c] - sm) * (rs / ss) + rm
        src[..., c] = src[..., c] * (1 - a.match) + moved * a.match
    alpha = np.asarray(Image.fromarray(dw8[..., 3]).resize((tw, th), Image.LANCZOS))
    top = np.dstack([np.clip(src, 0, 255).astype(np.uint8), alpha])

    key = os.path.basename(a.dump).split('_')[0]
    os.makedirs(a.out, exist_ok=True)
    out = os.path.join(a.out, f'{key}_{w}x{h}_{a.suffix}.dds')
    if os.path.exists(make_hd.TEXCONV):
        make_hd.save_texconv(out, top, dxgi)
    else:
        make_hd.save_dds(out, make_hd.mips(top, premultiply=False), dxgi)
    print(out, f'{w}x{h} -> {tw}x{th}')


if __name__ == '__main__':
    main()
