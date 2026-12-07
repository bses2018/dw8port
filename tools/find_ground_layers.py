"""Finds DW8 ground layers among the texture dumps without playing each stage: square BC
textures (256..2048) that tile seamlessly (each edge continues into the opposite one), are not
normal maps or splat masks, and look like the DW3R ground catalog (ResNet features).

  python tools/find_ground_layers.py <dump dir> <catalog index.tsv> <out dir> [--seam 1.6] [--score 0.6]

Writes candidates.tsv (key, size, seam ratio, ground score, closest material) and a contact sheet.
"""
import argparse
import os
import sys

import numpy as np
import torch
import torchvision
from PIL import Image, ImageDraw

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from dw3r_ground import classify, is_ground_colour  # noqa: E402
import make_hd  # noqa: E402


def seam_ratio(rgb):
    """Edge-to-opposite-edge difference over the typical neighbour difference (1 = seamless)."""
    f = rgb.astype(np.float32)
    inner = (np.abs(np.diff(f, axis=1)).mean() + np.abs(np.diff(f, axis=0)).mean()) / 2 + 1e-3
    wrap = (np.abs(f[:, 0] - f[:, -1]).mean() + np.abs(f[0] - f[-1]).mean()) / 2
    return wrap / inner


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('dump')
    ap.add_argument('catalog')
    ap.add_argument('out')
    ap.add_argument('--seam', type=float, default=1.6)
    ap.add_argument('--score', type=float, default=0.6)
    a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True)

    cands = []
    for f in sorted(os.listdir(a.dump)):
        p = f.split('_')
        if len(p) < 3 or 'Bc' not in f:
            continue
        w, h = map(int, p[1].split('x'))
        if w != h or w < 256 or w > 2048:
            continue
        try:
            rgba, _ = make_hd.load_rgba8(os.path.join(a.dump, f))
        except Exception:
            continue
        if classify(rgba) != 'colour':
            continue
        r = seam_ratio(rgba[..., :3])
        if r <= a.seam:
            cands.append((p[0], w, os.path.join(a.dump, f), r))
    print(f'{len(cands)} seamless square colour textures', flush=True)

    base = os.path.dirname(a.catalog)
    cat = [l.rstrip('\n').split('\t') for l in open(a.catalog, encoding='utf-8')]
    cat = [c for c in cat if len(c) >= 5 and is_ground_colour(c[0])]
    m = torchvision.models.resnet50(weights=torchvision.models.ResNet50_Weights.IMAGENET1K_V2)
    m.fc = torch.nn.Identity()
    m.eval().cuda()
    norm = torchvision.transforms.Normalize([0.485, 0.456, 0.406], [0.229, 0.224, 0.225])

    def feat(paths):
        out = []
        for i in range(0, len(paths), 64):
            x = torch.stack([norm(torchvision.transforms.functional.to_tensor(
                Image.open(p).convert('RGB').resize((224, 224), Image.BICUBIC)))
                for p in paths[i:i + 64]])
            with torch.no_grad():
                out.append(torch.nn.functional.normalize(m(x.cuda()), dim=1).cpu())
        return torch.cat(out)

    fc = feat([os.path.join(base, c[4]) for c in cat])
    fd = feat([c[2] for c in cands])
    best, idx = (fd @ fc.T).max(1)
    rows = sorted([(best[i].item(), cands[i], cat[idx[i].item()][0].split('/')[-1])
                   for i in range(len(cands))], reverse=True)
    keep = [r for r in rows if r[0] >= a.score]
    with open(os.path.join(a.out, 'candidates.tsv'), 'w', encoding='utf-8') as o:
        for s, (k, w, p, r), mat in keep:
            o.write(f'{k}\t{w}x{w}\t{r:.2f}\t{s:.3f}\t{mat}\n')
    print(f'{len(keep)} ground-like (score >= {a.score})', flush=True)
    c, cols = 128, 10
    sheet = Image.new('RGB', (cols * c, ((len(keep) + cols - 1) // cols) * (c + 12)), (25, 25, 25))
    d = ImageDraw.Draw(sheet)
    for i, (s, (k, w, p, r), mat) in enumerate(keep):
        x, y = (i % cols) * c, (i // cols) * (c + 12)
        sheet.paste(Image.open(p).convert('RGB').resize((c, c)), (x, y))
        d.text((x + 2, y + c), f'{i} {w} {s:.2f}', fill=(255, 255, 0))
    sheet.save(os.path.join(a.out, 'candidates.png'))


if __name__ == '__main__':
    main()
