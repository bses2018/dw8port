"""One file of the Japanese voice pack: what it holds decides how it is converted."""
import mmap, os, struct, sys, zlib
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import codec, scene_anim, wave_bank
FIRST, LAST = 22799, 23640


def cont(b):
    n = struct.unpack_from('<I', b, 0)[0]
    if not 0 < n < 20000 or len(b) < 4 + 8 * n: raise ValueError('not a container')
    T = [struct.unpack_from('<II', b, 4 + 8 * i) for i in range(n)]
    if any(o < 4 + 8 * n or o + s > len(b) for o, s in T): raise ValueError('container is cut off')
    return [b[o:o + s] for o, s in T]


def pack(P):
    o = 4 + 8 * len(P); t = []
    for x in P: t += [o, len(x)]; o += len(x)
    return struct.pack('<I%dI' % len(t), len(P), *t) + b''.join(P)


def unzip(d):
    """64 KB blocks, each packed (length + zlib) or, where that saves nothing, as it is"""
    csz, n, tot = struct.unpack_from('<III', d, 0); p = (12 + 4 * n + 0x7f) & ~0x7f; r = []; left = tot
    for l in struct.unpack_from('<%dI' % n, d, 12):
        w = min(csz, left); ln = struct.unpack_from('<I', d, p)[0]; b = d[p:p + l] if l == w else zlib.decompress(d[p + 4:p + 4 + ln])
        if len(b) != w: raise ValueError('packed block of %d instead of %d bytes' % (len(b), w))
        r.append(b); left -= w; p = (p + l + 0x7f) & ~0x7f
    if left: raise ValueError('packed part is cut off')
    return b''.join(r)


def pad4(b): return b + b'\0' * (-len(b) % 4)


def line(x):
    if not x: return b''   # empty in the PS4 files too
    a, rate = codec.ogg(x)
    if a.shape[1] != 1: raise ValueError('%d channels' % a.shape[1])
    return codec.riff(codec.to48(a[:, 0], rate))


def convert(d):
    """-> kind, PS4 bytes"""
    if d[16:24] == b'_HBW0000': return 'bank', wave_bank.convert(d)
    P = cont(d); h = next((x for x in P if x), b'')
    if h[16:24] == b'_HBW0000': return 'banks', pack([pad4(wave_bank.convert(x)) for x in P])
    if h[:4] == b'KOVS':
        return 'stream', pack([line(x) for x in P])
    if h[:8] == b'_A2G0300' or h[:4] == b'\0\0\1\0' and unzip(h)[:8] == b'_A2G0300': return 'scene', pack([scene_anim.convert(x if x[:4] == b'_A2G' else unzip(x)) for x in P])
    if len(P) == 14: return 'events', d
    raise ValueError('unknown kind of file')


def convert_file(src, dst):
    """The same from file to file; the long streams (up to 440 MB) go through line by line."""
    with open(src, 'rb') as f:
        head = f.read(12); size = os.path.getsize(src); n, o, _ = struct.unpack('<3I', head)
        stream = False
        if o == 4 + 8 * n < size:
            T = struct.unpack('<%dI' % (2 * n), (head + f.read(8 * n - 8))[4:]); T = list(zip(T[::2], T[1::2])); first = next((p for p, s in T if s), 0); f.seek(first); stream = f.read(4) == b'KOVS'
        if not stream:
            f.seek(0); kind, d = convert(f.read())
            with open(dst, 'wb') as g: g.write(d)
            return kind
        if any(p + s > size for p, s in T): raise ValueError('container is cut off')
        with mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ) as m, open(dst, 'wb') as g:
            at = 4 + 8 * n; g.write(b'\0' * at); t = []
            for p, s in T: x = line(m[p:p + s]); g.write(x); t += [at, len(x)]; at += len(x)
            g.seek(0); g.write(struct.pack('<I%dI' % len(t), n, *t))
    return 'stream'
