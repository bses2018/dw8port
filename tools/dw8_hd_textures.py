#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Builds the optional HD textures for the launcher's "Build HD textures..." button, on the
player's PC, from the player's own game files. Nothing upscaled is distributed with the port.

  python tools/dw8_hd_textures.py --game <game dir> --data <data dir> [--download] [--levels 1,2,3]
                                  [--cancel FILE] [--status] [--limit N] [--tile 256] [--cpu]

What it makes: tools/dw8_hd_recipe.json lists the textures (keys, places in LINKDATA, kind and
scale; no pictures). Each one is read from the game's archives, checked against its key (so
another version of the game leaves a texture out instead of producing a wrong one), made 2x or 4x
larger and written to <data>/user/textures/hd/<key>_<w>x<h>_hd.dds, the way
gpu/shadps4/video_core/texture_cache/tex_replace.cpp reads larger replacements (a whole multiple
of the game's size, the game's format, a full mip chain). In order of how visible they are:

  level 1  menus and HUD     RGBA8: the model on colour (after spreading colour into see-through
                             texels) and on alpha, x4 up to 256 px, else x2; and the minimap arrow
  level 2  banners, titles   BC1/BC3 banners: the same, written in the game's format
  level 3  text              the text atlas: alpha scaled x4 (Lanczos) and steepened, no model

A finished level is usable at once: <hd>/dw8-hd-set.txt (the manifest the game and the launcher
look for) is rewritten after each one. Files that exist are skipped, so a cancelled or
interrupted run goes on where it stopped; each file is written as *.part and renamed.

The upscaler (asked for in the launcher, downloaded only with --download, into
<data>/hdtools/, each file kept only when its size and SHA-256 match the pinned ones):
  ncnn (Tencent, BSD 3-Clause)        the official PyPI wheel for this Python: Vulkan inference
                                      on NVIDIA, AMD and Intel graphics cards
  4x-UltraSharp (Kim2091,             the NCNN files from the author's own repository on
  CC BY-NC-SA 4.0: non-commercial)    Hugging Face, pinned to a commit
numpy and Pillow come with the release (pylibs/).

Output, one line each (other lines are the graphics driver's or Python's):
  @need BYTES              bytes still to download (0: the upscaler is installed)
  @disk NEED FREE          bytes the remaining textures take, bytes free on the data drive
  @plan LEVEL DONE TOTAL   per level: textures made already / in the recipe
  @download DONE TOTAL     download progress in bytes
  @gpu NAME                the graphics card used
  @level LEVEL DONE TOTAL  after each texture
  @texture TEXT            the texture being made
  @eta SECONDS             estimated time left (first from a short benchmark)
  @complete LEVEL          the level is finished and in the manifest
  @note TEXT / @error TEXT / @done
"""
import argparse
import hashlib
import json
import os
import shutil
import struct
import sys
import time
import zipfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
PYLIBS = os.path.join(HERE, '..', 'pylibs')
RECIPE = os.path.join(HERE, 'dw8_hd_recipe.json')
MANIFEST = 'dw8-hd-set.txt'
USER_AGENT = 'dw8port-launcher'

NCNN_VERSION = '1.0.20261020'
_PYPI = 'https://files.pythonhosted.org/packages/'
# The official ncnn wheels on PyPI (pypi.org/project/ncnn), by Python version: name, size, SHA-256, URL.
NCNN_WHEELS = {
    (3, 11): ('ncnn-1.0.20261020-cp311-cp311-win_amd64.whl', 7098743,
              '2b7af908b1a30e2b15f90a9b35762aaf4a822bd6885d52263b7ac3414ff697b4',
              _PYPI + '7c/66/266c9f51d50a6e827c48432933fa661ad70fbc7efa6f6fc19239452b4690/'),
    (3, 12): ('ncnn-1.0.20261020-cp312-cp312-win_amd64.whl', 7104002,
              'ea2b804ace61e77e6aedbbb165bf9856ac7aff6c383712dcd53b2914b639d392',
              _PYPI + '0f/80/abe2603b5061cca5312a098b04e02a2597eb0050789f8a65f71c70a178d4/'),
    (3, 13): ('ncnn-1.0.20261020-cp313-cp313-win_amd64.whl', 7103711,
              '6d7a6572d289d508f03f0fa490a2c6702f6d4efac56ead2d1c454a6d1e3e68c9',
              _PYPI + '01/8d/6315718623d1d34b3eb00591fe405352e8a9cac3766926f07f33e384de25/'),
    (3, 14): ('ncnn-1.0.20261020-cp314-cp314-win_amd64.whl', 7338572,
              '33820e5c5f5c7023ddc547c33c17884eca73f2915e7d8b34899d98016abe5474',
              _PYPI + '5d/d5/1a7569ca253b1762428047715d5e023e8cde9b5515cf4b9b6fc1ea5bf859/'),
    (3, 15): ('ncnn-1.0.20261020-cp315-cp315-win_amd64.whl', 7338590,       # the release's python/
              '88b831ae1208a70cfbbc2003933619c65cd8ccca5dc6bd31872fe525ac29a975',
              _PYPI + '2b/c8/f7205c358e860712d57a9d6ff96011ffcbca6166650b2807385fa3b8fc4f/'),
}
# 4x-UltraSharp by Kim2091, CC BY-NC-SA 4.0: the author's NCNN files, at a fixed commit.
_MODEL = 'https://huggingface.co/Kim2091/UltraSharp/resolve/920fe218c211f831b43cb30327f203e2b59f5dab/NCNN/'
MODEL_FILES = (
    ('4x-UltraSharp-fp16.bin', 33424520, '713ce69a8642b1907cc24da7573560dcc933faf0c74e48ab0b3b379245618701'),
    ('4x-UltraSharp-fp16.param', 165579, '0332002123306541c803cd675280eee7f9cdd96f0804a47129f86ebbf9ed4174'),
)
MODEL_SCALE, MODEL_IN, MODEL_OUT = 4, 'data', 'output'

# G1T format code -> (DXGI format = the port's format family, bytes per element, pixels per element side)
FORMATS = {0x0a: (28, 4, 1), 0x60: (71, 8, 4), 0x62: (77, 16, 4)}
SUFFIX = {'ui': 'hd', 'banner': 'hd', 'font': 'hd4x', 'vector': 'vector'}
FONT_STEEPEN = 3.0      # the text atlas: coverage around one half made this much steeper


class Cancelled(Exception):
    pass


class Stop(Exception):
    """An error for the player: one line."""


def say(*words):
    print(*words, flush=True)


# ---- The upscaler's files ---------------------------------------------------------------------
def sha256_of(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        for block in iter(lambda: f.read(1 << 20), b''):
            h.update(block)
    return h.hexdigest()


def components(tools_dir):
    """[(path, url, size, sha256)] of the files to download for this Python."""
    wheel = NCNN_WHEELS.get(sys.version_info[:2])
    if not wheel or sys.platform != 'win32' or struct.calcsize('P') != 8:
        raise Stop(f'the upscaler has no build for this Python ({sys.version.split()[0]}, {sys.platform}): '
                   "use the release's own python folder (64-bit Python 3.11 to 3.15 on Windows)")
    name, size, digest, url = wheel
    files = [(os.path.join(tools_dir, name), url + name, size, digest)]
    files += [(os.path.join(tools_dir, 'model', n), _MODEL + n, s, d) for n, s, d in MODEL_FILES]
    return files


def missing_components(tools_dir):
    """The files not there yet or of another size (their hashes are checked when they are used)."""
    return [f for f in components(tools_dir) if not os.path.isfile(f[0]) or os.path.getsize(f[0]) != f[2]]


def download(files, cancel):
    """Each file from its pinned https address through <file>.part; kept only when size and
    SHA-256 match."""
    import urllib.request
    total, base = sum(f[2] for f in files), 0
    for path, url, size, digest in files:
        os.makedirs(os.path.dirname(path), exist_ok=True)
        name = os.path.basename(path)
        for attempt in range(1, 4):
            h, done, last, part = hashlib.sha256(), 0, 0.0, path + '.part'
            try:
                request = urllib.request.Request(url, headers={'User-Agent': USER_AGENT})
                with urllib.request.urlopen(request, timeout=30) as reply, open(part, 'wb') as out:
                    while done <= size:
                        if cancel and os.path.exists(cancel):
                            raise Cancelled()
                        block = reply.read(1 << 18)
                        if not block:
                            break
                        out.write(block)
                        h.update(block)
                        done += len(block)
                        if time.monotonic() - last >= 0.2:
                            last = time.monotonic()
                            say(f'@download {base + done} {total}')
                if done != size or h.hexdigest() != digest:
                    raise Stop(f'{name}: the downloaded file does not match the pinned one ({done} bytes, '
                               f'SHA-256 {h.hexdigest()[:16]}...): not installed')
                os.replace(part, path)
                break
            except OSError as error:
                if attempt == 3:
                    raise Stop(f'{name}: {error} (tried 3 times)')
                time.sleep(2)
            finally:
                if os.path.exists(part):
                    os.remove(part)
        base += size
        say(f'@download {base} {total}')


NOTICE = f"""The upscaler for the port's "Build HD textures", downloaded by tools/dw8_hd_textures.py
after you agreed in the launcher. These files are not part of the port and keep their own licenses.

ncnn {NCNN_VERSION} (the .whl file and the folder unpacked from it)
  Tencent's neural-network inference library. BSD 3-Clause License; the license text and the
  notices of its parts are in the unpacked folder (ncnn-*.dist-info/licenses/LICENSE.txt).
  From https://pypi.org/project/ncnn/{NCNN_VERSION}/ (source: https://github.com/Tencent/ncnn).

model/4x-UltraSharp-fp16.bin, model/4x-UltraSharp-fp16.param
  4x-UltraSharp, an image upscaling model by Kim2091. License: Creative Commons
  Attribution-NonCommercial-ShareAlike 4.0 International (CC BY-NC-SA 4.0),
  https://creativecommons.org/licenses/by-nc-sa/4.0/ : credit the author, no commercial use,
  share adaptations under the same license. Unmodified, from the author's repository
  https://huggingface.co/Kim2091/UltraSharp (commit 920fe218c211f831b43cb30327f203e2b59f5dab).

Deleting this folder removes them; the launcher downloads them again when asked.
"""


def write_notice(tools_dir):
    try:
        with open(os.path.join(tools_dir, 'README.txt'), 'w', encoding='utf-8') as f:
            f.write(NOTICE)
    except OSError:
        pass


def load_ncnn(tools_dir):
    """Checks the downloaded files against their pins, unpacks the wheel (only names inside its
    own folders) and imports ncnn from it. Returns (module, model folder)."""
    files = components(tools_dir)
    for path, _, size, digest in files:
        if not os.path.isfile(path) or os.path.getsize(path) != size or sha256_of(path) != digest:
            raise Stop(f'{os.path.basename(path)} is missing or changed: build the HD textures from the launcher again')
    wheel = files[0][0]
    target = os.path.join(tools_dir, f'ncnn-{NCNN_VERSION}-py{sys.version_info[0]}{sys.version_info[1]}')
    with zipfile.ZipFile(wheel) as z:
        wanted = [i for i in z.infolist() if not i.is_dir()]
        for info in wanted:
            parts = info.filename.split('/')
            if (info.filename.startswith(('/', '\\')) or '..' in parts or ':' in info.filename or '\\' in info.filename
                    or not parts[0].startswith('ncnn')):
                raise Stop('the ncnn wheel holds an unexpected file name: not used')
        stale = any(not os.path.isfile(os.path.join(target, *i.filename.split('/'))) or
                    os.path.getsize(os.path.join(target, *i.filename.split('/'))) != i.file_size for i in wanted)
        if stale:
            shutil.rmtree(target, ignore_errors=True)
            for info in wanted:
                out = os.path.join(target, *info.filename.split('/'))
                os.makedirs(os.path.dirname(out), exist_ok=True)
                with z.open(info) as src, open(out, 'wb') as dst:
                    shutil.copyfileobj(src, dst)
    sys.path.insert(0, target)
    import ncnn
    return ncnn, os.path.join(tools_dir, 'model')


class Engine:
    """4x-UltraSharp through ncnn: on the graphics card (Vulkan), else on the processor."""

    def __init__(self, ncnn, model_dir, tile, cpu, cancel):
        self.ncnn, self.tile, self.cancel = ncnn, tile, cancel
        self.model_dir = model_dir
        self.gpu = -1 if cpu or ncnn.get_gpu_count() == 0 else ncnn.get_default_gpu_index()
        self.name = 'the processor (no Vulkan graphics card found: slow)'
        if self.gpu >= 0:
            self.name = ncnn.get_gpu_info(self.gpu).device_name()
        self.pixels = 0          # source pixels through the model, for the time estimate
        self._load()

    def _load(self):
        ncnn = self.ncnn
        self.net = ncnn.Net()
        self.net.opt.use_vulkan_compute = self.gpu >= 0
        if self.gpu >= 0:
            self.net.set_vulkan_device(self.gpu)
        if (self.net.load_param(os.path.join(self.model_dir, MODEL_FILES[1][0])) or
                self.net.load_model(os.path.join(self.model_dir, MODEL_FILES[0][0]))):
            raise Stop('the upscaling model could not be loaded')

    def _tile(self, chw):
        ex = self.net.create_extractor()
        ex.input(MODEL_IN, self.ncnn.Mat(chw))
        code, out = ex.extract(MODEL_OUT)
        if code != 0:
            raise RuntimeError('ncnn: the model did not run')
        import numpy as np
        result = np.array(out)
        if result.shape != (3, chw.shape[1] * MODEL_SCALE, chw.shape[2] * MODEL_SCALE):
            raise RuntimeError('ncnn: the model gave no picture (out of graphics memory?)')
        return result

    def run(self, rgb, tile=None, pad=16):
        """rgb: HxWx3 uint8 -> 4H x 4W x 3 uint8, in overlapping tiles (as tools/make_hd.py's
        run_model). A tile of one colour stays that colour without running the model."""
        import numpy as np
        tile = tile or self.tile
        s = MODEL_SCALE
        h, w = rgb.shape[:2]
        out = np.empty((h * s, w * s, 3), np.uint8)
        for y0 in range(0, h, tile):
            for x0 in range(0, w, tile):
                if self.cancel and os.path.exists(self.cancel):
                    raise Cancelled()
                y1, x1 = min(h, y0 + tile), min(w, x0 + tile)
                ya, xa = max(0, y0 - pad), max(0, x0 - pad)
                yb, xb = min(h, y1 + pad), min(w, x1 + pad)
                src = rgb[ya:yb, xa:xb]
                self.pixels += (y1 - y0) * (x1 - x0)
                if (src == src[0, 0]).all():
                    out[y0 * s:y1 * s, x0 * s:x1 * s] = src[0, 0]
                    continue
                chw = np.ascontiguousarray(src.transpose(2, 0, 1), np.float32) / 255.0
                try:
                    r = self._tile(chw)
                except RuntimeError:
                    if tile <= 64:
                        raise Stop('the graphics card could not run the upscaling model (out of memory?)')
                    self.tile = tile // 2                # smaller tiles from here on
                    say(f'@note the graphics card is short of memory: tiles of {self.tile} px')
                    self._load()
                    out[y0 * s:y1 * s, x0 * s:x1 * s] = self.run(rgb[y0:y1, x0:x1], self.tile, pad)
                    continue
                oy, ox = (y0 - ya) * s, (x0 - xa) * s
                r = r[:, oy:oy + (y1 - y0) * s, ox:ox + (x1 - x0) * s]
                out[y0 * s:y1 * s, x0 * s:x1 * s] = (np.clip(r, 0, 1) * 255 + 0.5).astype(np.uint8).transpose(1, 2, 0)
        return out

    def benchmark(self):
        """Source pixels per second, measured on tiles of noise after one run that also builds
        the card's pipelines: a small tile first, and on a fast card the size the build uses."""
        import numpy as np
        rng = np.random.default_rng(1)

        def timed(side):
            noise = rng.random((3, side, side), np.float32)
            start = time.monotonic()
            self._tile(noise)
            return side * side / max(time.monotonic() - start, 1e-3)

        timed(144)
        rate = timed(144)
        if rate > 144 * 144 * 2:                         # under half a second: measure the real size
            timed(288)
            rate = max(timed(288), timed(288))
        return rate

    def close(self):
        self.net = None
        if self.gpu >= 0:
            self.ncnn.destroy_gpu_instance()


# ---- The game's textures ----------------------------------------------------------------------
class Game:
    """Reads recipe textures from the archives; the last entry and part stay in memory, so the
    textures of one G1T cost one read."""

    def __init__(self, folder):
        self.folder = folder
        self._entry = self._part = (None, None)

    def _g1t(self, archive, entry, parts):
        import linkdata_mod
        if self._entry[0] != (archive, entry):
            self._entry = ((archive, entry), linkdata_mod.entry(self.folder, archive, entry))
        if self._part[0] != (archive, entry, tuple(parts)):
            blob = self._entry[1]
            for part in parts:
                count = struct.unpack_from('<I', blob, 0)[0]
                if part >= count or 4 + 8 * count > len(blob):
                    raise ValueError(f'no part {part}')
                offset, size = struct.unpack_from('<II', blob, 4 + 8 * part)
                blob = blob[offset:offset + size]
                if blob[:4] == b'\x00\x00\x08\x00':      # compressed once more, as the archive's entries
                    blob = linkdata_mod.unz(blob)
            if blob[:4] == b'\x00\x00\x08\x00':
                blob = linkdata_mod.unz(blob)
            self._part = ((archive, entry, tuple(parts)), blob)
        return self._part[1]

    def texture(self, row):
        """The texture of a recipe row as (RGBA uint8 array in stored channel order, DXGI format);
        ValueError when the game files do not hold it at its place with its key."""
        import numpy as np
        import dw8_game_textures as gt
        key, _, _, _, archive, entry, parts, index, width, height, code = row
        try:
            g1t = self._g1t(archive, entry, parts)
            if g1t[:4] != b'GT1G':
                raise ValueError('not a G1T')
            table, count = struct.unpack_from('<II', g1t, 12)
            if index >= count:
                raise ValueError(f'no texture {index}')
            pos = table + struct.unpack_from('<I', g1t, table + 4 * index)[0]
            head = g1t[pos:pos + 8]
            pos += 8
            if head[7] >= 0x10:
                pos += struct.unpack_from('<I', g1t, pos)[0]
        except (struct.error, IndexError, OSError) as error:
            raise ValueError(str(error) or type(error).__name__)
        if head[1] != code or (1 << (head[2] & 15), 1 << (head[2] >> 4)) != (width, height):
            raise ValueError('another texture is at its place')
        dxgi, element, side = FORMATS[code]
        # The PS4 stores whole 8x8 tiles of elements: a smaller level is padded, and the key
        # covers the padding.
        columns, rows = max(width // side, 8), max(height // side, 8)
        stored = g1t[pos:pos + columns * rows * element]
        if len(stored) != columns * rows * element or f'{gt.texture_key(stored, width, height, dxgi):016x}' != key:
            raise ValueError('its key differs')
        linear = gt.untile(stored, columns, rows, element)[:height // side, :width // side]
        if dxgi == 28:
            return np.ascontiguousarray(linear), dxgi
        return np.asarray(gt.decode_bc(np.ascontiguousarray(linear).tobytes(), width, height, dxgi)).copy(), dxgi


# ---- Making one texture -----------------------------------------------------------------------
def make(row, game, engine, make_hd):
    """The mip levels (RGBA arrays) and DXGI format of a recipe row's HD texture."""
    import numpy as np
    from PIL import Image
    kind, scale = row[2], row[3]
    if kind == 'vector':                               # the minimap arrow: drawn, not upscaled
        import make_arrow_hd
        if make_arrow_hd.KEY != row[0] or make_arrow_hd.SIZE != row[8] * scale:
            raise ValueError('not the arrow tools/make_arrow_hd.py draws')
        display = np.asarray(make_arrow_hd.draw())
        return make_hd.mips(display[..., [2, 1, 0, 3]].copy()), 28
    image, dxgi = game.texture(row)
    if kind == 'font':
        # White with coverage in alpha: Lanczos, then coverage made steeper around one half
        # (crisp glyph edges with their anti-aliasing kept).
        height, width = image.shape[:2]
        alpha = Image.fromarray(image[..., 3], 'L').resize((width * scale, height * scale), Image.LANCZOS)
        steep = np.clip((np.asarray(alpha).astype(np.float32) - 128.0) * FONT_STEEPEN + 128.0 + 0.5, 0, 255)
        top = np.full((height * scale, width * scale, 4), 255, np.uint8)
        top[..., 3] = steep.astype(np.uint8)
        return make_hd.mips(top, premultiply=False), dxgi
    return make_hd.mips(make_hd.upscale(image, scale, 0.5)), dxgi


def hd_bytes(row):
    """Size of a row's HD file (full mip chain, about 4/3 of the first level)."""
    scale, width, height, code = row[3], row[8], row[9], row[10]
    per_pixel = {28: 4.0, 71: 0.5, 77: 1.0}[FORMATS[code][0]] if row[2] != 'vector' else 4.0
    return int(width * scale * height * scale * per_pixel * 4 / 3) + 148


def model_pixels(row):
    """Source pixels the model sees for a row: colour and alpha each once."""
    return 2 * row[8] * row[9] if row[2] in ('ui', 'banner') else 0


def file_name(row):
    return f'{row[0]}_{row[8]}x{row[9]}_{SUFFIX[row[2]]}.dds'


# ---- The manifest -----------------------------------------------------------------------------
def read_skipped(hd_dir):
    """Keys a former run could not make from these game files (recorded in the manifest)."""
    skipped = set()
    try:
        for line in open(os.path.join(hd_dir, MANIFEST), encoding='utf-8'):
            words = line.split()
            if len(words) == 2 and words[0] == 'skipped':
                skipped.add(words[1])
    except OSError:
        pass
    return skipped


def write_manifest(hd_dir, recipe, recipe_id, skipped):
    """<hd>/dw8-hd-set.txt: what the game (tex_replace.cpp) and the launcher take as "an HD set is
    installed": a 'level N complete' line for every level whose textures are all there. Returns
    the complete levels."""
    lines = ['dw8-hd-set 1', f'recipe {recipe_id}', f'game {recipe["game"]}',
             f'made-with 4x-UltraSharp by Kim2091 (CC BY-NC-SA 4.0), ncnn {NCNN_VERSION}',
             'made-from the game files on this PC by tools/dw8_hd_textures.py; for use on this PC']
    complete = []
    for level in sorted(recipe['levels'], key=int):
        rows = [r for r in recipe['textures'] if r[1] == int(level)]
        have = sum(os.path.isfile(os.path.join(hd_dir, file_name(r))) for r in rows)
        left_out = sum(r[0] in skipped and not os.path.isfile(os.path.join(hd_dir, file_name(r))) for r in rows)
        if rows and have and have + left_out == len(rows):
            lines.append(f'level {level} complete {have} {left_out}')
            complete.append(int(level))
    lines += [f'skipped {key}' for key in sorted(skipped)]
    os.makedirs(hd_dir, exist_ok=True)
    tmp = os.path.join(hd_dir, MANIFEST + '.part')
    with open(tmp, 'w', encoding='utf-8', newline='\n') as f:
        f.write('\n'.join(lines) + '\n')
    os.replace(tmp, os.path.join(hd_dir, MANIFEST))
    return complete


# ---- The run ----------------------------------------------------------------------------------
def run(a):
    recipe = json.load(open(RECIPE, encoding='utf-8'))
    recipe_id = sha256_of(RECIPE)[:16]
    hd_dir = os.path.join(a.data, 'user', 'textures', 'hd')
    tools_dir = os.path.join(a.data, 'hdtools')
    levels = sorted(int(n) for n in (a.levels.split(',') if a.levels else recipe['levels']))
    skipped = read_skipped(hd_dir)

    def done(row):
        return os.path.isfile(os.path.join(hd_dir, file_name(row)))

    by_level = {n: [r for r in recipe['textures'] if r[1] == n] for n in levels}
    if a.limit:                                         # testing: the first N textures of each level
        by_level = {n: rows[:a.limit] for n, rows in by_level.items()}
    todo = {n: [r for r in rows if not done(r)] for n, rows in by_level.items()}
    need = missing_components(tools_dir)
    disk = sum(hd_bytes(r) for rows in todo.values() for r in rows)
    os.makedirs(a.data, exist_ok=True)
    say(f'@need {sum(f[2] for f in need)}')
    say(f'@disk {disk} {shutil.disk_usage(a.data).free}')
    for n in levels:
        say(f'@plan {n} {len(by_level[n]) - len(todo[n])} {len(by_level[n])}')
    if a.status:
        return 0
    if not any(todo.values()):
        if not a.limit:
            write_manifest(hd_dir, recipe, recipe_id, skipped)
        say('@done')
        return 0
    if not os.path.isfile(os.path.join(a.game, 'LINKDATA.IDX')):
        raise Stop(f'the game files are not in {a.game}')
    if disk + (64 << 20) > shutil.disk_usage(a.data).free:
        raise Stop(f'not enough free disk space: {disk / 2 ** 30:.1f} GB needed in {a.data}')
    if need:
        if not a.download:
            raise Stop('the upscaler is not installed (the launcher downloads it after you agree)')
        download(need, a.cancel)
    write_notice(tools_dir)

    if os.path.isdir(PYLIBS):
        sys.path.insert(0, PYLIBS)
    try:
        import numpy  # noqa: F401
        import PIL  # noqa: F401
    except ImportError:
        raise Stop("numpy and Pillow are needed (the release has them in pylibs/)")
    import make_hd
    ncnn, model_dir = load_ncnn(tools_dir)
    engine = Engine(ncnn, model_dir, a.tile, a.cpu, a.cancel)
    try:
        say(f'@gpu {engine.name}')
        make_hd._model = engine                         # tools/make_hd.py's pipeline, with this engine
        make_hd.run_model = lambda rgb, tile=256, pad=16: engine.run(rgb)
        left = sum(model_pixels(r) for rows in todo.values() for r in rows)
        # Measured on the whole set (GeForce RTX 4090: 483 s): the tiles' overlap costs about what
        # the one-colour tiles save, so the benchmark's rate stands for the run as it is.
        rate = engine.benchmark()
        say(f'@eta {int(left / rate) + 1}')
        game = Game(a.game)
        start, worked, failures, made = time.monotonic(), 0, 0, 0
        for n in levels:
            total = len(by_level[n])
            count = total - len(todo[n])
            say(f'@level {n} {count} {total}')
            # In the order of the archives: the textures of one G1T are read together.
            for row in sorted(todo[n], key=lambda r: (r[4], r[5], r[6], r[7])):
                if a.cancel and os.path.exists(a.cancel):
                    raise Cancelled()
                say(f'@texture {row[0]} {row[8]}x{row[9]} x{row[3]}')
                path = os.path.join(hd_dir, file_name(row))
                try:
                    mips, dxgi = make(row, game, engine, make_hd)
                    os.makedirs(hd_dir, exist_ok=True)
                    make_hd.save_dds(path + '.part', mips, dxgi)
                    os.replace(path + '.part', path)
                    skipped.discard(row[0])
                    made += 1
                except ValueError as error:             # not in these game files: left out
                    failures += 1
                    skipped.add(row[0])
                    say(f'@note {row[0]} left out: {error}')
                    if failures >= 20 and not made:
                        raise Stop('the game files do not match the recipe (CUSA00365 01.00 is supported): '
                                   'no HD textures made')
                finally:
                    if os.path.exists(path + '.part'):
                        os.remove(path + '.part')
                count += 1
                worked += model_pixels(row)
                left -= model_pixels(row)
                say(f'@level {n} {count} {total}')
                elapsed = time.monotonic() - start
                if worked > 2_000_000:
                    rate = worked / elapsed
                say(f'@eta {int(left / rate) + 1}')
            if not a.limit and n in write_manifest(hd_dir, recipe, recipe_id, skipped):
                say(f'@complete {n}')
    finally:
        engine.close()
    say('@done')
    return 0


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('--game', required=True, help='the folder with LINKDATA.IDX')
    p.add_argument('--data', required=True, help="the port's data folder (user/textures/hd goes there)")
    p.add_argument('--download', action='store_true', help='download the upscaler when it is not installed')
    p.add_argument('--levels', help='e.g. 1 or 1,2 (default: all)')
    p.add_argument('--cancel', help='stop when this file appears')
    p.add_argument('--status', action='store_true', help='only print @need, @disk and @plan')
    p.add_argument('--limit', type=int, default=0, help='testing: the first N textures of each level, no manifest')
    p.add_argument('--tile', type=int, default=256)
    p.add_argument('--cpu', action='store_true', help='testing: run the model on the processor')
    a = p.parse_args()
    try:
        code = run(a)
    except Cancelled:
        say('@error cancelled')
        code = 1
    except Stop as error:
        say(f'@error {error}')
        code = 1
    sys.stdout.flush()
    sys.stderr.flush()
    # ncnn's Vulkan teardown at interpreter exit can crash after its instance was destroyed:
    # everything is written and flushed, so leave at once.
    os._exit(code)


if __name__ == '__main__':
    main()
