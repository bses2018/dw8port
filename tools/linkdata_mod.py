"""Replaces entries of DW8's game archives (LINKDATA*.IDX/.BIN) for the port's UC_LINKDATA_MODS:
the game files stay untouched; the mods folder gets a patched index and the replacement entries
appended past the end of the game's .BIN (src/runtime_file.c joins the two).

  python tools/linkdata_mod.py extract <game dir> <ARCHIVE> <entry> <out.bin>
      an entry as the game reads it (zlib chunks decompressed)
  python tools/linkdata_mod.py build <game dir> <mods dir> <ARCHIVE> <entry>=<file.bin> [...]
      writes <mods dir>/<ARCHIVE>.IDX and <ARCHIVE>.BIN.append (replacements stored uncompressed,
      flag 0, which the game supports: ~1800 of its own entries are stored that way)
"""
import os
import struct
import sys
import zlib


def unz(h):
    csz, n, tot = struct.unpack_from('<III', h, 0)
    sizes = struct.unpack_from('<%dI' % n, h, 12)
    p = (12 + 4 * n + 0x7f) & ~0x7f
    out = bytearray()
    for sz in sizes:
        ln = struct.unpack_from('<I', h, p)[0]
        try:
            out += zlib.decompress(h[p + 4:p + 4 + ln])
        except Exception:
            out += h[p:p + sz]
        p = (p + sz + 0x7f) & ~0x7f
    return bytes(out)


def entry(game, archive, i):
    idx = open(os.path.join(game, archive + '.IDX'), 'rb').read()
    off, size, cs, fl = struct.unpack_from('<QQQQ', idx, i * 32)
    with open(os.path.join(game, archive + '.BIN'), 'rb') as f:
        f.seek(off)
        d = f.read(cs)
    return unz(d) if fl else d


def main():
    if len(sys.argv) >= 6 and sys.argv[1] == 'extract':
        game, archive, i, out = sys.argv[2], sys.argv[3], int(sys.argv[4]), sys.argv[5]
        data = entry(game, archive, i)
        open(out, 'wb').write(data)
        print(f'{archive}:{i}: {len(data)} bytes -> {out}')
        return
    if len(sys.argv) >= 6 and sys.argv[1] == 'build':
        game, mods, archive = sys.argv[2], sys.argv[3], sys.argv[4]
        os.makedirs(mods, exist_ok=True)
        idx = bytearray(open(os.path.join(game, archive + '.IDX'), 'rb').read())
        base = os.path.getsize(os.path.join(game, archive + '.BIN'))
        appended = bytearray()
        for spec in sys.argv[5:]:
            i, path = spec.split('=', 1)
            i = int(i)
            data = open(path, 'rb').read()
            pos = (len(appended) + 0x7f) & ~0x7f
            appended += b'\0' * (pos - len(appended)) + data
            struct.pack_into('<QQQQ', idx, i * 32, base + pos, len(data), len(data), 0)
            print(f'{archive}:{i} <- {path} ({len(data)} bytes at {base + pos:#x})')
        open(os.path.join(mods, archive + '.IDX'), 'wb').write(idx)
        open(os.path.join(mods, archive + '.BIN.append'), 'wb').write(appended)
        return
    print(__doc__)
    sys.exit(1)


if __name__ == '__main__':
    main()
