"""Sound banks: the PC's KWB2 (MS ADPCM) to the PS4's K4HD (ATRAC9).
The rules were read off the English banks, which exist in both versions (4075 of 4075 programs come out the same)."""
import struct
import codec
f = struct.pack
PROB = struct.unpack('<f', bytes.fromhex('9999993e'))[0]


def program(s, layers, first):
    kind, vol, n = s[0], s[2], s[3]; near, far, prob = struct.unpack_from('<3f', s, 8); tail = struct.unpack_from('<I', s, 36)[0]; delay = struct.unpack_from('<I', layers[0], 56)[0]
    fl = {0: 0, 0x20: 0x200 | s[7] << 16, 0x40: 0x400}[kind]   # 0x20: one of s[7] takes at random
    return f('<I3iI2f5I4I2fI', n, -1, -1, -1, fl, near, far, 0, 0, 0, 0, 0, tail, 0, 0, 0, PROB if prob else -1.0, float(delay), 0) + f('<%dI' % n, *range(first, first + n))


def region(s, l, wave):
    prob = struct.unpack_from('<f', s, 16)[0]; q = s[2]; v = int(31.75 + 0.635 * q) if prob else int(1.27 * q); vmin, vr, pm, pr, pan = struct.unpack_from('<5f', l, 32); vmax = vmin + vr
    mask = {0: 4, -1.0: 1, 1.0: 2}[pan]; p = {0: 0x40, -1.0: 0, 1.0: 0x7f}[pan]; fl = (1 if vr else 0) | (2 if pr else 0)
    return f('<IIIiIIiiIIIIIIIIIIIIIIIIBBBBI4fI', wave, v, 0, -1, 0, 0x7f, -1, -1, int(vmax * 4096), p, 0x800 if l[31] else 0, 0x40, 0x3c, 0, 0, 0, 0x18, 0x18, 0, 0, 0, 0, 0, mask,
             fl, 4, l[29] & 0x7f if s[0] == 0x20 else 0xff, 0, 0, 1.0, vmin / vmax if vmax else 1.0, pm + pr, pm, 0)


def read(x):
    """-> flag, {sound number: (44 bytes, [72 byte layers])}, wave data"""
    a, hs, do, ds = struct.unpack_from('<4I', x, 0); h = x[a:a + hs]; D = x[do:do + ds]
    if h[:8] != b'_HBW0000' or h[12:16] != b'KWB2' or D[:8] != b'_DBW0000': raise ValueError('not a PC bank')
    ver, n = struct.unpack_from('<HH', h, 16); flag = struct.unpack_from('<I', h, 28)[0]; r = {}
    for i, o in enumerate(struct.unpack_from('<%dI' % n, h, 36)):
        if o: s = h[12 + o:12 + o + 44]; r[i] = (s, [h[12 + o + 44 + 72 * j:12 + o + 44 + 72 * (j + 1)] for j in range(s[3])])
    return flag, r, D[12:]


# a line without a voice: the PC has a bank without sounds; the PS4 files never do, so it gets a tenth of a second of silence
SILENT = {0: (bytes.fromhex('00806401000000000000004000 00fa43'.replace(' ', '')) + b'\0' * 28, [f('<HBBHHII3II2f8I', 48000, 0x10, 1, 22, 32, 4, 4800, 0, 3300, 0, 0x8020, 1.0, *[0.0] * 1, 0, 0, 0, 0xbf800000, 0, 0, 0, 0)])}


def convert(x, config=0):
    flag, snd, D = read(x)
    if not snd: snd = SILENT; D = bytes.fromhex('00100000000000') .ljust(22, b'\0') * 150
    pg = b''; tab = [-1] * 128; rg = []; W = []; cache = {}
    for i in sorted(snd):
        s, ls = snd[i]; pr = program(s, ls, len(rg)); tab[i] = 0x220 + len(pg) + 64; pg += pr
        for l in ls:
            rate, kind, ch, block, per = struct.unpack_from('<HBBHH', l, 0); n, off, size = struct.unpack_from('<3I', l, 12)
            if (kind, ch, block, per) != (0x10, 1, 22, 32): raise ValueError('wave format %r' % ((kind, ch, block, per),))
            if off not in cache:
                if off + size > len(D): raise ValueError('wave outside the data')
                cache[off] = len(W); W.append(codec.wave(codec.to48(codec.adpcm(D[off:off + size], block, n), rate), config or (0xfe7006e0 if len(ls) == 2 and s[0] != 0x20 else 0xfe7004e0)))
            rg.append(region(s, l, cache[off]))
    G = f('<4sI6i', b'PPPG', 0x218 + len(pg), *[-1] * 6) + f('<128i', *tab) + pg
    T = f('<4sIIiIIii', b'PPTN', 24 + 0x7c * len(rg), 0x7c, -1, 0, len(rg) - 1, -1, -1) + b''.join(rg)
    data = b''.join(w + b'\0' * (-len(w) % 16) for w in W[:-1]) + W[-1]; o = 0; w = b''
    for z in W: w += f('<IIIiIII', o, 48000, len(z), -1, 2, 0, 0); o += len(z) + (-len(z) % 16)
    V = f('<4sIIiIIii', b'PPVA', 24 + 28 * len(W), 0x1c, -1, 0, len(W) - 1, -1, -1) + w
    h = f('<4s6I', b'K4HD', 0x38, 0x40000, flag, 0x40, 0x40 + len(G), 0x40 + len(G) + len(T)) + b'\xff' * 36 + G + T + V; h = b'_HBW0000' + f('<I', 12 + len(h)) + h
    data = b'_DBW0000' + f('<I', len(data)) + data; return f('<4I', 16, len(h), 16 + len(h), len(data)) + h + data
