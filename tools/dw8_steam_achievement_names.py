"""Trophy names and descriptions for the port's achievements from the player's own Steam copy of
DYNASTY WARRIORS 8: Xtreme Legends Complete Edition (app 278080), whose 44 achievements are the
PS4 trophies in the same order (achievement 0 = the platinum "True Warrior of the 3 Kingdoms").

The PS4 trophy text is encrypted with a console key; Steam keeps the PC achievement list in
<Steam>/appcache/stats/UserGameStatsSchema_278080.bin (binary KeyValues). This writes
work/user/achievements/names.tsv (id<TAB>name<TAB>description) for tools/dw8_achievements.py.

  python tools/dw8_steam_achievement_names.py [--schema <file>] [--out <names.tsv>] [--language english]
"""
import argparse
import os
import struct
import sys
from pathlib import Path


def read_kv(b):
    """Binary KeyValues (types 0 nested, 1 string, 2 int32, 3 float, 7 uint64, 8 end)."""
    p = 0

    def text(end):
        raw = b[p:end]
        try:
            return raw.decode('utf-8')
        except UnicodeDecodeError:
            return raw.decode('cp1252', 'replace')

    def node():
        nonlocal p
        out = {}
        while True:
            t = b[p]
            p += 1
            if t == 8:
                return out
            e = b.index(b'\0', p)
            key = text(e)
            p = e + 1
            if t == 0:
                out[key] = node()
            elif t == 1:
                e = b.index(b'\0', p)
                out[key] = text(e)
                p = e + 1
            elif t in (2, 3):
                out[key] = struct.unpack_from('<i' if t == 2 else '<f', b, p)[0]
                p += 4
            elif t == 7:
                out[key] = struct.unpack_from('<Q', b, p)[0]
                p += 8
            else:
                raise ValueError(f'KeyValues type {t} at {p}')
    return node()


def achievements(schema, language):
    """[(name, description)] in the schema's order: stat blocks by id, bits by index."""
    stats = schema.get('278080', schema).get('stats', {})
    found = []
    for block_id in sorted(stats, key=lambda k: int(k) if k.isdigit() else 0):
        bits = stats[block_id].get('bits', {}) if isinstance(stats[block_id], dict) else {}
        for bit in sorted(bits, key=lambda k: int(k) if k.isdigit() else 0):
            disp = bits[bit].get('display', {})
            pick = lambda v: v.get(language, v.get('english', '')) if isinstance(v, dict) else v
            found.append((pick(disp.get('name', '')), pick(disp.get('desc', ''))))
    return found


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    steam = Path(os.environ.get('ProgramFiles(x86)', r'C:\Program Files (x86)')) / 'Steam'
    p.add_argument('--schema', default=str(steam / 'appcache' / 'stats' / 'UserGameStatsSchema_278080.bin'))
    here = Path(__file__).resolve().parent
    p.add_argument('--out', default=str(here.parent.parent / 'work' / 'user' / 'achievements' / 'names.tsv'))
    p.add_argument('--language', default='english')
    args = p.parse_args(argv)
    try:
        data = Path(args.schema).read_bytes()
    except OSError:
        print(f'no Steam achievement list at {args.schema} (Steam copy of the game not installed / never started)')
        return 1
    rows = achievements(read_kv(data), args.language)
    if len(rows) != 44:
        print(f'expected 44 achievements, found {len(rows)}: not written')
        return 1
    out = Path(args.out)
    out.parent.mkdir(parents=True, exist_ok=True)
    clean = lambda s: s.replace('\t', ' ').replace('\n', ' ').strip()
    out.write_text(''.join(f'{i}\t{clean(n)}\t{clean(d)}\n' for i, (n, d) in enumerate(rows)), encoding='utf-8')
    print(f'{len(rows)} names -> {out}')
    return 0


if __name__ == '__main__':
    sys.exit(main())
