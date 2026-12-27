# SPDX-License-Identifier: GPL-2.0-or-later
"""Fine metal grain as the PS4 costumes have it. The pattern is made at conversion time from the player's own
PS4 files: spectrum and channel correlation of smooth metal patches, with random phases (nothing is copied).
Channels: albedo rgb, normal xy, params R (shine), G."""
import numpy as np
from PIL import Image, ImageFilter
import dlc_convert as dc, g1t_tool
N = 256
SOURCES = [('LINKDATA1', 756), ('LINKDATA1', 759), ('LINKDATA1', 739), ('LINKDATA2', 891), ('LINKDATA2', 843), ('LINKDATA2', 863), ('LINKDATA2', 831), ('LINKDATA2', 881)]
_tile = {}


def _blur(a, s): return np.dstack([np.asarray(Image.fromarray(np.ascontiguousarray(a[..., k]).astype(np.uint8)).filter(ImageFilter.GaussianBlur(s))) for k in range(a.shape[2])]).astype(np.float32)


def tile(source, seed=8):
    """(N, N, 7) zero-mean periodic noise with the grain statistics of the source costumes' metal."""
    if 't' in _tile: return _tile['t']
    P = []
    for e in SOURCES:
        Q = []
        T = g1t_tool.parse(dc.cont(source.ps4_entry(*e))[1])[1]; al, no, pa = (dc.decode(T[k])[..., :3] for k in (0, 1, 3))
        a = np.dstack([al, no[..., :2], pa[..., :2]]).astype(np.float32); b = _blur(a, 5); h = a - b; nb = b[..., 3:5]
        g = np.abs(np.diff(nb, axis=1, prepend=nb[:, :1])).max(-1) + np.abs(np.diff(nb, axis=0, prepend=nb[:1])).max(-1); m = (pa[..., 2] > 200) & (g < 2); m[:512, :768] = False
        for y in range(0, 2048 - 127, 64):
            for x in range(0, 2048 - 127, 64):
                s = m[y:y + 128, x:x + 128].mean()
                if s > .8: Q.append((s, h[y:y + 128, x:x + 128] * m[y:y + 128, x:x + 128, None]))
        P += [p for _, p in sorted(Q, key=lambda q: -q[0])[:5]]
    assert P, 'no smooth metal found'
    w = np.hanning(128)[:, None] * np.hanning(128)[None]; rng = np.random.default_rng(seed); out = np.zeros((N, N, 7), np.float32)
    def turn(p):  # any of the 8 orientations, normals turned along: no preferred direction
        p = p.copy()
        if rng.random() < .5: p = p[:, ::-1].copy(); p[..., 3] *= -1
        if rng.random() < .5: p = p[::-1].copy(); p[..., 4] *= -1
        return p.transpose(1, 0, 2)[..., [0, 1, 2, 4, 3, 5, 6]] if rng.random() < .5 else p
    for p in [turn(p) for p in P for _ in range(4)]:  # sum of the patches' spectra, each with its own random phase shared by all channels
        q = np.zeros((N, N, 7)); q[:128, :128] = (p - p.mean((0, 1))) * w[..., None]; ph = np.fft.fft2(rng.standard_normal((N, N))); ph /= np.abs(ph) + 1e-9
        out += np.fft.ifft2(np.fft.fft2(q, axes=(0, 1)) * ph[..., None], axes=(0, 1)).real
    std = np.median([p.std((0, 1)) for p in P], 0); out -= out.mean((0, 1)); out *= std / out.std((0, 1)); _tile['t'] = out; _tile['n'] = len(P); return out


def add(img, chans, metal, t, amount):
    """img HxWx4 uint8 (2048), chans: (image channel, tile channel) pairs, metal: HxW 0..255 at the same size."""
    h, w = img.shape[:2]; g = np.tile(t, (h // N, w // N, 1)); m = np.clip((metal.astype(np.float32) - 140) / 80, 0, 1) * amount; o = img.astype(np.float32)
    for c, k in chans: o[..., c] += g[..., k] * m
    return o.round().clip(0, 255).astype(np.uint8)
