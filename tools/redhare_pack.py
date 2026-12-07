"""Packs a G1M into a DW8 model entry (LINKDATA container: G1M + G1T), reusing the G1T of an
existing entry.

  python tools/redhare_pack.py <model.g1m> <reference entry .bin (G1T source)> <out entry .bin> [--g1mf WORD=VALUE ...]

--g1mf 20=4: set G1MF header words (word 20 = number of normal submeshes; gust_stuff's importer
writes the total including DW8's strand-hair entries, the game shipped 4).
"""
import struct
import sys


def main():
    g1m_path, ref_path, out_path = sys.argv[1:4]
    g1m = bytearray(open(g1m_path, 'rb').read())
    ref = open(ref_path, 'rb').read()
    n, off1, size1, off2, size2 = struct.unpack_from('<5I', ref, 0)
    assert n == 2 and off1 == 20 and ref[off2:off2 + 4] in (b'G1TG', b'GT1G'), (n, off1, ref[off2:off2 + 4])
    g1t = ref[off2:off2 + size2]
    fixes = [a.split('=') for a in sys.argv[sys.argv.index('--g1mf') + 1:]] if '--g1mf' in sys.argv else []
    if fixes:
        fs, hs, res, ns = struct.unpack_from('<IIII', g1m, 8)
        assert g1m[hs:hs + 4] == b'FM1G'
        for word, value in fixes:
            o = hs + 4 * int(word)
            old = struct.unpack_from('<I', g1m, o)[0]
            struct.pack_into('<I', g1m, o, int(value))
            print(f'G1MF word {word}: {old} -> {value}')
    out = struct.pack('<5I', 2, 20, len(g1m), 20 + len(g1m), len(g1t)) + bytes(g1m) + g1t
    open(out_path, 'wb').write(out)
    print(f'{out_path}: {len(out)} bytes (G1M {len(g1m)}, G1T {len(g1t)})')


if __name__ == '__main__':
    main()
