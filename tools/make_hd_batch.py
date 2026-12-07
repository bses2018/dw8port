"""Batch HD UI: every UI candidate (scratchpad/agents/hd_ui/ui_candidates.csv) through make_hd.py.

python tools/make_hd_batch.py <candidates.csv> <dump dir> <out dir> <model.pth> [--limit N]

RGBA8/BGRA8 candidates with max side <= 2048: x4 up to 256 px, x2 above. Files already in <out dir>
are skipped (resumable); BC formats are skipped (make_hd.py writes RGBA8 only). Progress on stdout.
"""
import argparse
import csv
import os
import sys
import time

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import make_hd  # noqa: E402


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('csv')
    ap.add_argument('dump')
    ap.add_argument('out')
    ap.add_argument('model')
    ap.add_argument('--limit', type=int, default=0)
    ap.add_argument('--bc-banners', action='store_true',
                    help='instead of the CSV: BC1/BC3 dumps at least 4x wider than tall, <= 2048 px '
                         '(stage names, menu titles: baked text banners)')
    a = ap.parse_args()
    done = {n[:16] for n in os.listdir(a.out)} if os.path.isdir(a.out) else set()
    todo = []
    if a.bc_banners:
        for name in sorted(os.listdir(a.dump)):
            parts = name[:-4].split('_')
            if not name.endswith('.dds') or len(parts) < 3:
                continue
            fmt = '_'.join(parts[2:])
            if fmt not in ('Bc3UnormBlock', 'Bc3SrgbBlock', 'Bc1RgbaUnormBlock', 'Bc1RgbaSrgbBlock'):
                continue
            w, h = map(int, parts[1].split('x'))
            if w < 4 * h or w > 2048 or name[:16] in done:
                continue
            todo.append((name[:16], name, w, h))
    else:
        for r in csv.DictReader(open(a.csv)):
            if r.get('ui_candidate', '1') != '1' or r['kind'] != 'rgba8' or int(r['max_side']) > 2048:
                continue
            if r['key'] in done:
                continue
            todo.append((r['key'], r['file'], int(r['width']), int(r['height'])))
    if a.limit:
        todo = todo[:a.limit]
    print(f'{len(todo)} textures to do', flush=True)
    make_hd.load_model(a.model)
    os.makedirs(a.out, exist_ok=True)
    t0 = time.time()
    for i, (key, name, w, h) in enumerate(todo):
        scale = 4 if max(w, h) <= 256 else 2
        path = os.path.join(a.dump, name)
        try:
            img, dxgi = make_hd.load_rgba8(path)
            top = make_hd.upscale(img, scale, 0.5)
            make_hd.save_dds(os.path.join(a.out, f'{key}_{w}x{h}_hd.dds'), make_hd.mips(top), dxgi)
        except Exception as e:  # keep going; report
            print(f'  {name}: {e}', flush=True)
            continue
        if i % 10 == 0 or i == len(todo) - 1:
            el = time.time() - t0
            print(f'{i + 1}/{len(todo)}  {el / 60:.1f} min, ~{el / (i + 1) * (len(todo) - i - 1) / 60:.0f} min left',
                  flush=True)
    print('done', flush=True)


if __name__ == '__main__':
    main()
