"""Builds the port's textures/dw3r set: DW8's battlefield ground layers replaced with ground
materials from the user's OWN copy of DYNASTY WARRIORS 3: Complete Edition Remastered (Steam app
3841510). Nothing from DW3R is shipped: this tool, the matching rules and mapping.tsv are.

  python tools/dw3r_ground.py [--work work] [--dw3r <install dir>] [--usmap <file>] [--dry-run]

Inputs (defaults under --work):
  user/textures/terrain_keys.tsv  ground textures the port saw (UC_TERRAIN_LOG, on in boot.sh)
  user/textures/dump/             the game's textures (UC_TEX_DUMP=1 sessions); a logged key
                                  without a dump is reported and skipped
  dw3r/tool/bin/build2/Dw3rTex.exe the exporter (C#, CUE4Parse; work/dw3r/tool)
  dw3r/dw3r.usmap                 UE4SS mappings dump (Ctrl+Numpad6 in DW3R), else found in
                                  the install's ue4ss folder
Output: user/textures/dw3r/<key>_<w>x<h>_dw3r.dds and dw3r/mapping.tsv (key -> DW3R material).
"""
import argparse
import glob
import os
import re
import subprocess
import sys

import numpy as np
from PIL import Image

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import make_hd  # noqa: E402

APP_ID = '3841510'
GROUND_DIRS = ('Stage/Landscape/', 'Megascans/Surfaces/')


def find_dw3r():
    """The install folder from Steam's library list and the app manifest."""
    roots = [r'C:\Program Files (x86)\Steam', r'C:\Program Files\Steam']
    libs = []
    for root in roots:
        vdf = os.path.join(root, 'steamapps', 'libraryfolders.vdf')
        if os.path.exists(vdf):
            libs += [p.replace('\\\\', '\\') for p in re.findall(r'"path"\s+"([^"]+)"', open(vdf).read())]
    for lib in libs:
        acf = os.path.join(lib, 'steamapps', f'appmanifest_{APP_ID}.acf')
        if os.path.exists(acf):
            m = re.search(r'"installdir"\s+"([^"]+)"', open(acf).read())
            if m:
                path = os.path.join(lib, 'steamapps', 'common', m.group(1))
                if os.path.isdir(path):
                    return path
    return None


def classify(rgba):
    """'normal', 'mask' or 'colour' for a DW8 texture (HxWx4 uint8)."""
    rgb = rgba[..., :3].astype(np.float32) / 255
    r, g, b = rgb[..., 0].mean(), rgb[..., 1].mean(), rgb[..., 2].mean()
    if b > 0.7 and abs(r - 0.5) < 0.15 and abs(g - 0.5) < 0.15:
        return 'normal'
    sat = (rgb.max(axis=2) - rgb.min(axis=2)).mean()
    if sat > 0.35:
        return 'mask'  # splat weights (pure red / green / blue areas)
    return 'colour'


def export(exe, paks, usmap, out, max_mip, filt):
    subprocess.run([exe, 'export', paks, usmap, out, str(max_mip), filt], check=True,
                   stdout=subprocess.DEVNULL)


def read_index(path):
    rows = []
    if os.path.exists(path):
        for line in open(path, encoding='utf-8'):
            c = line.rstrip('\n').split('\t')
            if len(c) >= 5:
                rows.append(c)
    return rows


def is_ground_colour(path):
    name = path.split('/')[-1]
    return (any(d in path for d in GROUND_DIRS) and ('_D' in name or 'alb' in name.lower())
            and not any(x in name for x in ('_N', 'ORD', 'nml', 'orm', 'Normal')))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--work', default=os.path.join(os.path.dirname(__file__), '..', '..', 'work'))
    ap.add_argument('--dw3r')
    ap.add_argument('--usmap')
    ap.add_argument('--model', help='upscaler for 2048 layers (default work/hdtools/models/4x-UltraSharp.pth)')
    ap.add_argument('--min-score', type=float, default=0.55, help='ground-likeness needed to swap')
    ap.add_argument('--dry-run', action='store_true')
    ap.add_argument('--keys', help='ground layers from find_ground_layers.py (candidates.tsv) '
                    'instead of / besides the terrain log')
    a = ap.parse_args()
    work = os.path.abspath(a.work)
    dw3r = a.dw3r or find_dw3r()
    if not dw3r:
        sys.exit('DYNASTY WARRIORS 3: Complete Edition Remastered not found (Steam app 3841510); '
                 'pass --dw3r <install folder>.')
    paks = os.path.join(dw3r, 'DW3CE_RE', 'Content', 'Paks')
    usmap = a.usmap or os.path.join(work, 'dw3r', 'dw3r.usmap')
    if not os.path.exists(usmap):
        found = glob.glob(os.path.join(dw3r, 'DW3CE_RE', 'Binaries', 'Win64', '**', '*.usmap'),
                          recursive=True)
        if not found:
            sys.exit('No mappings: start DW3R with UE4SS and press Ctrl+Numpad6 at the menu.')
        usmap = found[0]
    exe = os.path.join(work, 'dw3r', 'tool', 'bin', 'build2', 'Dw3rTex.exe')
    model = a.model or os.path.join(work, 'hdtools', 'models', '4x-UltraSharp.pth')
    print(f'DW3R: {dw3r}\nmappings: {usmap}')

    # 1. DW3R ground materials (previews, cached).
    cat_dir = os.path.join(work, 'dw3r', 'ground_catalog')
    if not os.path.exists(os.path.join(cat_dir, 'index.tsv')):
        for filt in ('content/stage/landscape/', 'megascans/surfaces/'):
            export(exe, paks, usmap, cat_dir, 256, filt)
    catalog = []
    seen = set()
    for c in read_index(os.path.join(cat_dir, 'index.tsv')):
        base = re.split(r'_(?:4K|8K|2K)', c[0].split('/')[-1])[0]
        if is_ground_colour(c[0]) and base not in seen:
            seen.add(base)
            catalog.append(c)
    print(f'{len(catalog)} DW3R ground materials')

    # 2. DW8 ground layers the port logged.
    log = os.path.join(work, 'user', 'textures', 'terrain_keys.tsv')
    dump = os.path.join(work, 'user', 'textures', 'dump')
    layers, missing = [], 0
    lines = list(open(log, encoding='utf-8')) if os.path.exists(log) else []
    if a.keys:
        lines += ['\t'.join(l.split('\t')[:2]) + '\tBc\n' for l in open(a.keys)]
    for line in lines:
        key, size, fmt = line.split('\t')[:3]
        w, h = map(int, size.split('x'))
        if w != h or w < 128 or w > 2048 or 'Bc' not in fmt:
            continue
        files = glob.glob(os.path.join(dump, f'{key}_*.dds'))
        if not files:
            missing += 1
            continue
        rgba, _ = make_hd.load_rgba8(files[0])
        if classify(rgba) == 'colour':
            layers.append((key, w, files[0]))
    layers = list({k: (k, w, f) for k, w, f in layers}.values())
    print(f'{len(layers)} DW8 ground colour layers ({missing} logged keys without a dump)')
    if not layers:
        return

    # 3. Match by appearance; dw3r_ground_map.tsv (materials checked in game) wins.
    curated = {}
    map_file = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'dw3r_ground_map.tsv')
    for line in open(map_file, encoding='utf-8') if os.path.exists(map_file) else []:
        if line.strip() and not line.startswith('#'):
            k, asset = line.rstrip('\n').split('\t')[:2]
            curated[k] = asset
    import torch
    import torchvision
    m = torchvision.models.resnet50(weights=torchvision.models.ResNet50_Weights.IMAGENET1K_V2)
    m.fc = torch.nn.Identity()
    m.eval().cuda()
    norm = torchvision.transforms.Normalize([0.485, 0.456, 0.406], [0.229, 0.224, 0.225])

    def feat(paths):
        x = torch.stack([norm(torchvision.transforms.functional.to_tensor(
            Image.open(p).convert('RGB').resize((224, 224), Image.BICUBIC))) for p in paths])
        with torch.no_grad():
            return torch.nn.functional.normalize(m(x.cuda()), dim=1).cpu()

    fc = feat([os.path.join(cat_dir, c[4]) for c in catalog])
    fl = feat([f for _, _, f in layers])
    sim = fl @ fc.T
    out_dir = os.path.join(work, 'user', 'textures', 'dw3r')
    full_dir = os.path.join(work, 'dw3r', 'ground_full')
    os.makedirs(out_dir, exist_ok=True)
    mapping = os.path.join(work, 'dw3r', 'mapping.tsv')
    import make_ground_swap  # noqa: E402
    with open(mapping, 'a', encoding='utf-8') as mp:
        for i, (key, w, path) in enumerate(layers):
            score, j = sim[i].max(0)
            mat = catalog[j.item()]
            if key in curated:
                # Checked in game: the curated material, named as the exporter names files.
                asset = curated[key]
                mat = [asset, '', '', '', asset.replace('.uasset', '').replace('/', '_') + '.png']
                score = torch.tensor(1.0)
            target = os.path.join(out_dir, f'{key}_{w}x{w}_dw3r.dds')
            print(f'{key} {w}x{w} -> {mat[0].split("/")[-1]} ({score:.2f})'
                  + ('' if score >= a.min_score else ' skipped: not ground-like'))
            if score < a.min_score or a.dry_run or os.path.exists(target):
                continue
            src_png = os.path.join(full_dir, mat[4])
            if not os.path.exists(src_png):
                export(exe, paks, usmap, full_dir, 8192, mat[0].replace('.uasset', '').lower())
            scale = 4 if w <= 512 else 2
            sys.argv = ['make_ground_swap.py', path, src_png, out_dir, str(scale), '--suffix', 'dw3r']
            if w * scale > 1024:
                sys.argv += ['--model', model]
            make_ground_swap.main()
            mp.write(f'{key}\t{w}x{w}\t{mat[0]}\t{score:.3f}\n')
    print(f'done: {out_dir}')


if __name__ == '__main__':
    main()
