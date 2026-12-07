"""Matches DW8 textures (work/user/textures/dump, the PS4 game's own) against another game's
texture previews (e.g. DW3 Remastered, exported from the user's install by work/dw3r/tool) by
appearance, for the texture-swap study.

  python tools/match_textures.py <dw8 dump dir> <other index.tsv> <out dir> [--keys keys.txt]

Features: an ImageNet ResNet-50 (pooled layer4) on the RGB, plus a 64-bit difference hash for
near-identical copies. Writes matches.tsv (dw8 key, rank, score, dhash distance, other path) and
sheet_*.png contact sheets of the best pairs (DW8 left, candidates right).
"""
import argparse
import os
import sys

import numpy as np
import torch
import torchvision
from PIL import Image, ImageDraw

COLOUR_HINTS = ('_alb', '_d.', '_d_', 'basecolor', 'albedo', '_bc', 'diffuse', '_col', '_dif')
DATA_HINTS = ('_nml', '_n.', '_n_', 'normal', '_orm', '_ort', 'mask', 'rough', '_ao', 'height',
              '_h.', 'opacity', '_dpr', 'metal', 'emis', 'flow', 'noise', 'briefingmap')


def is_colour(path):
    p = path.lower()
    if any(h in p for h in DATA_HINTS):
        return False
    return any(h in p for h in COLOUR_HINTS)


def load_rgb(path, size=224):
    im = Image.open(path)
    im.load()
    return im.convert('RGB').resize((size, size), Image.BICUBIC)


def dhash(im):
    g = np.asarray(im.convert('L').resize((9, 8), Image.BILINEAR), dtype=np.int16)
    bits = (g[:, 1:] > g[:, :-1]).flatten()
    return int(''.join('1' if b else '0' for b in bits), 2)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('dw8_dir')
    ap.add_argument('other_index')
    ap.add_argument('out_dir')
    ap.add_argument('--keys', help='only these DW8 keys (one per line, first column)')
    ap.add_argument('--top', type=int, default=5)
    ap.add_argument('--min-size', type=int, default=64)
    a = ap.parse_args()
    os.makedirs(a.out_dir, exist_ok=True)

    want = None
    if a.keys:
        want = {l.split()[0] for l in open(a.keys) if l.strip()}
    dw8 = []
    for f in sorted(os.listdir(a.dw8_dir)):
        parts = f.split('_')
        if len(parts) < 3 or not f.endswith('.dds') or 'Bc' not in f:
            continue
        w, h = map(int, parts[1].split('x'))
        if min(w, h) < a.min_size or (want is not None and parts[0] not in want):
            continue
        dw8.append((parts[0], os.path.join(a.dw8_dir, f), f'{w}x{h}'))
    base = os.path.dirname(a.other_index)
    other = []
    for line in open(a.other_index, encoding='utf-8'):
        c = line.rstrip('\n').split('\t')
        if len(c) >= 5 and is_colour(c[0]):
            other.append((c[0], os.path.join(base, c[4]), c[2]))
    print(f'DW8 {len(dw8)} textures, other {len(other)} colour textures', flush=True)

    dev = 'cuda' if torch.cuda.is_available() else 'cpu'
    model = torchvision.models.resnet50(weights=torchvision.models.ResNet50_Weights.IMAGENET1K_V2)
    model.fc = torch.nn.Identity()
    model.eval().to(dev)
    norm = torchvision.transforms.Normalize([0.485, 0.456, 0.406], [0.229, 0.224, 0.225])

    def embed(items):
        feats, hashes, ok = [], [], []
        batch, idx = [], []
        for i, it in enumerate(items):
            try:
                im = load_rgb(it[1])
            except Exception:
                continue
            hashes.append(dhash(im))
            ok.append(i)
            batch.append(norm(torchvision.transforms.functional.to_tensor(im)))
            if len(batch) == 64:
                with torch.no_grad():
                    feats.append(torch.nn.functional.normalize(model(torch.stack(batch).to(dev)), dim=1).cpu())
                batch = []
        if batch:
            with torch.no_grad():
                feats.append(torch.nn.functional.normalize(model(torch.stack(batch).to(dev)), dim=1).cpu())
        return torch.cat(feats), hashes, ok

    f8, h8, ok8 = embed(dw8)
    fo, ho, oko = embed(other)
    print(f'embedded {len(ok8)} / {len(oko)}', flush=True)
    sim = f8 @ fo.T
    top = torch.topk(sim, k=min(a.top, sim.shape[1]), dim=1)
    rows = []
    with open(os.path.join(a.out_dir, 'matches.tsv'), 'w', encoding='utf-8') as out:
        for r, i8 in enumerate(ok8):
            key, path8, size8 = dw8[i8]
            for rank in range(top.indices.shape[1]):
                j = top.indices[r, rank].item()
                io = oko[j]
                ham = bin(h8[r] ^ ho[j]).count('1')
                score = top.values[r, rank].item()
                out.write(f'{key}\t{size8}\t{rank}\t{score:.4f}\t{ham}\t{other[io][0]}\t{other[io][2]}\n')
                if rank == 0:
                    rows.append((score, key, path8, size8, r))
    rows.sort(reverse=True)

    # Contact sheets: the 120 best DW8 textures, each with its top candidates.
    cell, per = 128, 40
    for s in range(0, min(len(rows), 120), per):
        chunk = rows[s:s + per]
        sheet = Image.new('RGB', ((1 + a.top) * cell + 8, len(chunk) * (cell + 14)), (25, 25, 25))
        d = ImageDraw.Draw(sheet)
        for n, (score, key, path8, size8, r) in enumerate(chunk):
            y = n * (cell + 14)
            sheet.paste(load_rgb(path8, cell), (0, y))
            d.text((2, y + cell), f'DW8 {key[:8]} {size8}', fill=(255, 255, 0))
            for rank in range(top.indices.shape[1]):
                j = top.indices[r, rank].item()
                io = oko[j]
                sheet.paste(load_rgb(other[io][1], cell), (8 + (1 + rank) * cell, y))
                d.text((10 + (1 + rank) * cell, y + cell),
                       f'{top.values[r, rank].item():.2f} {os.path.basename(other[io][0])[:16]}',
                       fill=(180, 220, 255))
        sheet.save(os.path.join(a.out_dir, f'sheet_{s // per}.png'))
    print('done', flush=True)


if __name__ == '__main__':
    sys.exit(main())
