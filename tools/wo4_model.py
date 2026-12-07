"""A model of WARRIORS OROCHI 4 (the player's own PS4 dump, CUSA12641) as a mod for DW8's port.

  python tools/wo4_model.py <wo4 dir> <wo4 archive> <wo4 entry> <dw8 dir> <dw8 archive> <dw8 entry>
                            <mods folder> <mod name> [--description TEXT] [--tail physics|rigid]

--tail: a tail modelled on bones 27-30, which DW8's animations do not pose for it (g1m_tail.py).

WO4 PS4 and DW8 PS4 share the engine generation: same skeleton, matrix, geometry, collision and
texture formats (G1MS 0032, G1MM 0020, G1MG 0044, COLL 0012, EXTR 0010, G1T 0060 with PS4 tiling).
What differs, found by comparing the generic horse in both games (WO4 2643, DW8 953):
  G1M   0037 -> 0036
  G1MF  0026 -> 0023   the same words, 18 more at the end (all zero): cut
  NUNO  0027 -> 0024   the 0x30002 block unchanged; 0x30001 / 0x30003 added around it (empty): removed
  NUNV  0011 -> 0010   16 more bytes per chain: removed
  HAIR  absent in WO4; DW8's horses have an empty section: DW8's empty one is added
  names WO4 hashes the shader names in MESH_LOD (@8FAA321A): DW8's own names instead
Nothing of another game is shipped: this converts the player's files on their machine.
"""
import json
import os
import struct
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import g1m_tail  # noqa: E402
import linkdata_mod  # noqa: E402

# WO4's hashed shader names -> DW8's (body, cloth with a driver mesh, and their shadow passes).
SHADERS = {b'@8FAA321A': b'PBB-AN', b'@FB3C2F5F': b'PBB-AN', b'@6C4913E4': b'PBAS-AN',
           b'@F0615241': b'PBB-ACN', b'@84E9DF33': b'SHADOW', b'@7F9C218D': b'SDCTH'}
MB = 1 << 20


def container(b):
    n = struct.unpack_from('<I', b, 0)[0]
    return [struct.unpack_from('<II', b, 4 + 8 * i) for i in range(n)]


def sections(g):
    first, = struct.unpack_from('<I', g, 12)
    count, = struct.unpack_from('<I', g, 20)
    out = []
    o = first
    for _ in range(count):
        size, = struct.unpack_from('<I', g, o + 8)
        out.append((g[o:o + 4][::-1].decode('latin1'), bytearray(g[o:o + size])))
        o += size
    return out


def set_version(section, version):
    section[4:8] = version.encode()[::-1]


def convert_g1mf(s):
    set_version(s, '0023')
    if any(s[204:]):
        raise SystemExit('G1MF: words past those of version 0023 are in use: not handled')
    del s[204:]
    struct.pack_into('<I', s, 8, len(s))
    return s


def convert_nuno(s):
    count, = struct.unpack_from('<I', s, 12)
    o = 16
    keep = None
    for _ in range(count):
        kind, size, entries = struct.unpack_from('<III', s, o)
        if kind == 0x30002:
            keep = bytes(s[o:o + size])
        elif entries:
            raise SystemExit(f'NUNO block {kind:#x} has {entries} entries: not handled')
        o += size
    out = bytearray(s[:16])
    set_version(out, '0024')
    struct.pack_into('<I', out, 12, 1 if keep else 0)
    out += keep or b''
    struct.pack_into('<I', out, 8, len(out))
    return out


def convert_nunv(s):
    count, = struct.unpack_from('<I', s, 12)
    out = bytearray(s[:16])
    set_version(out, '0010')
    o = 16
    for _ in range(count):
        kind, size, entries = struct.unpack_from('<III', s, o)
        if kind != 0x50001:
            raise SystemExit(f'NUNV block {kind:#x}: not handled')
        block = bytearray(s[o:o + 12])
        p = o + 12
        for _ in range(entries):
            points, extra, skip = struct.unpack_from('<IIi', s, p + 4)
            header = 16 + 0x54
            block += s[p:p + header]              # without the 16 bytes version 0011 adds
            body = p + header + 0x10
            length = 16 * points + 24 * points + 48 * extra + 4 * skip
            block += s[body:body + length]
            p = body + length
        assert p == o + size, (p, o + size)
        struct.pack_into('<I', block, 4, len(block))
        out += block
        o += size
    struct.pack_into('<I', out, 8, len(out))
    return out


def convert_g1mg(s):
    for hashed, name in SHADERS.items():
        s = bytearray(bytes(s).replace(hashed.ljust(16, b'\0'), name.ljust(16, b'\0')))
    # Any name left that DW8's shaders do not know would stop the model loading: say so.
    at = bytes(s).find(b'@')
    while at >= 0:
        field = bytes(s[at:at + 16])
        if len(field) == 16 and field[9:] == bytes(7) and all(c in b'0123456789ABCDEF' for c in field[1:9]):
            raise SystemExit(f'unknown shader name {field[:9].decode()} in MESH_LOD: add it to SHADERS')
        at = bytes(s).find(b'@', at + 1)
    return s


def pool_needed(g1mg):
    """The model GPU pool the geometry needs: vertex bytes, index bytes (dw8_patches.py modelpool)."""
    o = 16
    while struct.unpack_from('<I', g1mg, o)[0] >> 16 != 1:
        o += 4
    vb = ib = 0
    while o < len(g1mg) - 8:
        kind, size, count = struct.unpack_from('<III', g1mg, o)
        if kind == 0x10004:      # vertex buffers: unknown, stride, count, [unknown] data
            p = o + 12
            for _ in range(count):
                stride, vertices = struct.unpack_from('<II', g1mg, p + 4)
                vb += stride * vertices
                p += 16 + stride * vertices
        elif kind == 0x10007:    # index buffers: count, bits, unknown, data
            p = o + 12
            for _ in range(count):
                indices, bits = struct.unpack_from('<II', g1mg, p)
                ib += indices * bits // 8
                p = (p + 12 + indices * bits // 8 + 3) & ~3
        o += size
    return vb, ib


def convert(entry, target, tail=None):
    parts = container(entry)
    g1m = entry[parts[0][0]:parts[0][0] + parts[0][1]]
    g1t = entry[parts[1][0]:parts[1][0] + parts[1][1]]
    if g1m[:4] != b'_M1G' or g1t[:4] != b'GT1G':
        raise SystemExit('expected a G1M and a G1T in the entry')
    target_parts = container(target)
    target_g1m = target[target_parts[0][0]:target_parts[0][0] + target_parts[0][1]]
    hair = [s for n, s in sections(target_g1m) if n == 'HAIR']
    out = []
    for name, s in sections(g1m):
        if name == 'G1MF':
            s = convert_g1mf(s)
        elif name == 'NUNO':
            s = convert_nuno(s)
        elif name == 'NUNV':
            s = convert_nunv(s)
        elif name == 'G1MG':
            s = convert_g1mg(s)
        elif name == 'HAIR':
            continue
        out.append(s)
    if hair:
        empty = bytearray(hair[0][:12]) + struct.pack('<I', 0)
        struct.pack_into('<I', empty, 8, len(empty))
        out.append(empty)
    first, = struct.unpack_from('<I', g1m, 12)
    head = bytearray(g1m[:first])
    head[4:8] = b'0036'[::-1]
    struct.pack_into('<I', head, 20, len(out))
    body = b''.join(bytes(s) for s in out)
    struct.pack_into('<I', head, 8, first + len(body))
    new_g1m = bytes(head) + body
    if tail == 'physics':
        new_g1m = g1m_tail.physics_tail(new_g1m)
    elif tail == 'rigid':
        new_g1m = g1m_tail.rigid_tail(new_g1m)
    pool = pool_needed(dict(sections(new_g1m))['G1MG'])
    pack = struct.pack('<5I', 2, 20, len(new_g1m), 20 + len(new_g1m), len(g1t)) + new_g1m + bytes(g1t)
    return pack, pool


def main():
    args = sys.argv[1:]

    def option(flag):
        if flag not in args:
            return None
        at = args.index(flag)
        value = args[at + 1]
        del args[at:at + 2]
        return value
    description = option('--description') or ''
    tail = option('--tail')
    if len(args) != 8 or tail not in (None, 'physics', 'rigid'):
        sys.exit(__doc__)
    wo4, wo4_arch, wo4_entry, dw8, dw8_arch, dw8_entry, mods, name = args
    entry = linkdata_mod.entry(wo4, wo4_arch, int(wo4_entry))
    target = linkdata_mod.entry(dw8, dw8_arch, int(dw8_entry))
    pack, (vb, ib) = convert(entry, target, tail)
    folder = os.path.join(mods, name)
    os.makedirs(os.path.join(folder, dw8_arch), exist_ok=True)
    path = os.path.join(folder, dw8_arch, f'{dw8_entry}.bin')
    with open(path, 'wb') as f:
        f.write(pack)
    # Headroom over what the geometry needs, in the patch's units (dw8_patches.py modelpool).
    pool_vb = max(0x69000, ((vb + 0x40000) + 0xFFFF) & ~0xFFFF)
    pool_ib = max(0x19000, ((ib + 0x8000) + 0xFFFF) & ~0xFFFF)
    manifest = {'format': 1, 'name': name,
                'author': 'dw8port tools (made from your own WARRIORS OROCHI 4 PS4 dump)', 'version': '1',
                'description': description, 'game': 'CUSA00365',
                'entries': {f'{dw8_arch}/{dw8_entry}.bin': ''},
                'requires': {'model_pool': f'{pool_vb:#x},{pool_ib:#x}'}}
    with open(os.path.join(folder, 'mod.json'), 'w', encoding='utf-8') as f:
        json.dump(manifest, f, indent=2)
    print(f'{name}: {len(pack) / MB:.1f} MB -> {path}')
    print(f'geometry: {vb} vertex bytes, {ib} index bytes -> model pool {pool_vb:#x},{pool_ib:#x}')


if __name__ == '__main__':
    main()
