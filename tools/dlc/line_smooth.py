# SPDX-License-Identifier: GPL-2.0-or-later
"""Straighten stair-stepped relief lines in a normal map: smooth ALONG each line, never across it.

The direction comes from the structure tensor of the xy channels; each pass averages along that direction
(a short curved path), weighted by how line-like the spot is, so corners, flat areas and grain stay."""
import numpy as np


def _blur(x, s):
    r = max(1, int(3 * s + .5)); k = np.exp(-np.arange(-r, r + 1, dtype=np.float32) ** 2 / (2 * s * s)); k /= k.sum()
    for ax in (2, 1):
        n = x.shape[ax]; p = np.pad(x, [(r, r) if a == ax else (0, 0) for a in range(3)], 'reflect'); x = sum(w * np.take(p, np.arange(i, i + n), ax) for i, w in enumerate(k))
    return x


def _linear(a, px, py):
    H, W = a.shape[1:]; px = px.clip(0, W - 1); py = py.clip(0, H - 1); x0 = np.floor(px).astype(int); y0 = np.floor(py).astype(int); fx = px - x0; fy = py - y0; x1 = np.minimum(x0 + 1, W - 1); y1 = np.minimum(y0 + 1, H - 1)
    return (a[:, y0, x0] * (1 - fx) + a[:, y0, x1] * fx) * (1 - fy) + (a[:, y1, x0] * (1 - fx) + a[:, y1, x1] * fx) * fy


def smooth(xy, length=8, sigma=1.5, rho=5., passes=2):
    """xy: 2xHxW float32, -1..1. length = reach along the line in texels, rho = how far around the direction is measured."""
    H, W = xy.shape[1:]; gy, gx = np.mgrid[0:H, 0:W].astype(np.float32); w = np.exp(-(np.arange(length + 1) / (length / 2)) ** 2 / 2)
    for _ in range(passes):
        b = _blur(xy, sigma); dx = np.zeros_like(b); dy = np.zeros_like(b); dx[..., 1:-1] = b[..., 2:] - b[..., :-2]; dy[:, 1:-1] = b[:, 2:] - b[:, :-2]
        a, c, d = _blur(np.stack([(dx * dx).sum(0), (dx * dy).sum(0), (dy * dy).sum(0)]), rho)
        t = .5 * np.arctan2(2 * c, a - d); T = np.stack([-np.sin(t), np.cos(t)]); co = np.sqrt((a - d) ** 2 + 4 * c * c) / (a + d + 1e-4); acc, tot = xy.copy(), 1.
        for sgn in (1, -1):
            px, py = gx, gy; vx, vy = T * sgn
            for i in range(1, length + 1):
                px, py = px + vx, py + vy; acc = acc + w[i] * _linear(xy, px, py); tot += w[i]
                q = T[:, np.rint(py).astype(int).clip(0, H - 1), np.rint(px).astype(int).clip(0, W - 1)]; s = np.where(q[0] * vx + q[1] * vy < 0, -1., 1.); vx, vy = q * s
        xy = (xy + (acc / tot - xy) * ((co - .35) / .4).clip(0, 1)).astype(np.float32)
    return xy
