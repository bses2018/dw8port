#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Text and banners for the port's native menu entries (tools/dw8_native_menu.py; graphics_tab
agent, 2026-11-06), from the player's own game files.  Nothing of the game is shipped.

  python tools/graphics_tab.py <game dir> <out dir> [--quit-key KEY] [--no-textures]

Writes to <out dir>:
  LINKDATA_1.bin      LINKDATA entry 1 (the three languages' string tables) with
                        table 4 #452 "Matching Settings" -> "Graphics" (the page behind the
                        Options list's fourth entry, should it ever open) and
                        table 4 #813 "Use the DYNASTY WARRIORS 8 disc ..." -> the Quit Game
                        description (the main menu's description box), table 0 #12 "Network"
                        -> "Graphics" (fr/de too).
  mod.json            the entries this mod replaces, for a mod library that merges overlays
                        (launcher_mods): {"entries": {"LINKDATA": {"1": "LINKDATA_1.bin"}}}.
  linkdata/           a ready UC_LINKDATA_MODS folder of this mod alone (tools/linkdata_mod.py
                        build): LINKDATA.IDX + LINKDATA.BIN.append.  work/boot.sh uses it when
                        UC_LINKDATA_MODS is not set already.
  textures/           replacement pictures in the game's style, named by the port's texture key
                        (the launcher copies the folder to <user>/textures/replace/graphics_tab):
                        399800c9f80b59ef (the menus' list labels, 4096x2048 BC3: the game's own
                        atlas with its two NETWORK cells redrawn as GRAPHICS, every other block
                        as the game stores it), the main menu's hidden eighth banner (IMPORT) ->
                        QUIT GAME: d9c0be36b17d8f33 (highlighted, blue, 2048x512 RGBA8,
                        import_style_banner) and 9932d94b4940e717 (plain, silver, 1024x512 BC3,
                        measured_banner), and ee49331f9529b9a9 (a page title, 1024x128 BC3).
                        More banners: <out dir>/banners.txt, one per line
                        `KEY WxH DXGI_FORMAT STYLE TEXT` (style measured draws the text like the
                        original, which then must be in <user>/textures/dump: UC_TEX_DUMP=1).

The originals the pictures are drawn from come straight from the player's game files
(tools/dw8_game_textures.py finds them in LINKDATA and checks the port's texture key of each), so
no dump run is needed. A texture that is not where it is expected (another version of the game)
only leaves its picture out; the text is built all the same.

The pictures need numpy and Pillow: the release has them in pylibs/ next to tools/ (official PyPI
wheels); from a source checkout, any Python that has both. Without them only the text is built.
"""
import hashlib
import json
import os
import shutil
import struct
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
# The release's numpy and Pillow (packaging/windows/package.sh unpacks the wheels there).
PYLIBS = os.path.join(HERE, '..', 'pylibs')
if os.path.isdir(PYLIBS):
    sys.path.insert(1, os.path.abspath(PYLIBS))
import dw8_game_textures  # noqa: E402
import linkdata_mod  # noqa: E402

ARCHIVE = 'LINKDATA'
ENTRY = 1
# ((string table, string id), new text per language): 0 English, 1 French, 2 German (the game's
# three tables).  The tables are Windows-1252 (the French/German accents, the (R) of
# PlayStation(R)), not UTF-8.
ENCODING = 'cp1252'
LABELS = {
    (4, 452): ('Graphics', 'Graphismes', 'Grafik'),
    (4, 813): ('Close the game and return to the desktop.',
               'Fermer le jeu et revenir au bureau.',
               'Spiel beenden und zum Desktop zurückkehren.'),
    # Table 0 #12 "Network" (#13 "Local"): the only "Network" string.  Its one user found in the
    # code is the data-sharing screen's column title (0x872b65, PSN upload / download, dead on
    # PC), so the relabel is harmless there; the main menu's Options list is relabelled as well
    # if it draws this string.
    (0, 12): ('Graphics', 'Graphismes', 'Grafik'),
}
EXPECTED = {(4, 452): 'Matching Settings',
            (4, 813): 'Use the DYNASTY WARRIORS 8 disc to add additional game play modes.',
            (0, 12): 'Network'}

# Banners: (texture key, game width, height, DXGI format, format name in the dump file name,
# the text, the style).
GRAPHICS_BANNER = ('ee49331f9529b9a9', 1024, 128, 'BC3_UNORM', 'Bc3UnormBlock', 'Graphics', 'options')
QUIT_BANNER = (None, 512, 128, 'R8G8B8A8_UNORM', 'R8G8B8A8Unorm', 'QUIT GAME', 'main')
# The hidden main-menu item's own banner (found 2026-11-06 with UC_TEX_DUMP=1: "IMPORT", slanted
# blue chrome, 2048x512 RGBA8). Keys are content hashes, the same for every copy of this version.
QUIT_IMPORT_KEY = 'd9c0be36b17d8f33'
QUIT_IMPORT = (QUIT_IMPORT_KEY, 2048, 512, 'R8G8B8A8_UNORM', 'R8G8B8A8Unorm', 'QUIT GAME', 'import')
# The IMPORT banner's measured layout: letters 94 px high along a baseline rising 14.2 degrees
# from (43, 356); chrome fill per height band (bottom to top) and the glow colour.
IMPORT_ANGLE, IMPORT_ORIGIN, IMPORT_CAP = 14.2, (43, 356), 94
IMPORT_BANDS = [(132, 167, 220), (116, 171, 229), (107, 167, 233), (120, 177, 239), (123, 181, 240),
                (106, 163, 228), (111, 165, 223), (118, 164, 218), (116, 153, 210), (119, 150, 207)]
IMPORT_GLOW = (19, 67, 192)


def import_style_banner(text, original=None):
    """QUIT GAME drawn like the game's IMPORT banner (same canvas, slant, size, chrome and glow).
    With the original (a Pillow image of the stored pixels) its chrome band is reused as the fill.
    Returned in the stored channel order (no swap: the stored pixels show it as the game does)."""
    from PIL import Image, ImageDraw, ImageFilter, ImageFont
    W, H = 2048, 512
    import numpy as np
    font = ImageFont.truetype(find_font(['timesbd.ttf', 'georgiab.ttf', 'cambriab.ttf']), 400)
    # Font size whose capital height is IMPORT's letter height (measured across the slant).
    cap = IMPORT_CAP * 0.97
    size = round(400 * cap / (font.getbbox('I')[3] - font.getbbox('I')[1]))
    font = ImageFont.truetype(font.path, size)
    left, top, right, bottom = font.getbbox(text, anchor='ls')
    tw, pad = right - left, 40
    level = Image.new('L', (tw + 2 * pad, IMPORT_CAP + 2 * pad), 0)
    ImageDraw.Draw(level).text((pad - left, pad + IMPORT_CAP), text, font=font, fill=255, anchor='ls')
    # Chrome fill: the original's band levelled out and stretched, or the measured gradient.
    fill = None
    if original is not None:
        orig = original.convert('RGBA')
        flat = orig.rotate(-IMPORT_ANGLE, resample=Image.BICUBIC, center=IMPORT_ORIGIN)
        x0, y0 = IMPORT_ORIGIN
        band = np.asarray(flat.crop((x0, y0 - IMPORT_CAP, x0 + 580, y0)), np.float32)
        # Each row: only the letters' own (opaque) pixels, strung together and stretched to the
        # new text's width, so the gaps between IMPORT's letters do not show up as holes.
        rows = np.zeros((IMPORT_CAP, tw, 4), np.float32)
        ok = 0
        for y in range(IMPORT_CAP):
            px = band[y][band[y, :, 3] > 200]
            if len(px) < 8:
                continue
            src = np.linspace(0, len(px) - 1, tw)
            for c in range(3):
                rows[y, :, c] = np.interp(src, np.arange(len(px)), px[:, c])
            rows[y, :, 3] = 255
            ok += 1
        if ok > IMPORT_CAP // 2:
            for y in range(IMPORT_CAP):  # rows without letters: the nearest filled row
                if rows[y, 0, 3] == 0:
                    near = min((abs(y - k), k) for k in range(IMPORT_CAP) if rows[k, 0, 3])[1]
                    rows[y] = rows[near]
            fill = Image.fromarray(rows.astype(np.uint8))
    if fill is None:
        fill = Image.new('RGBA', (tw, IMPORT_CAP))
        d = ImageDraw.Draw(fill)
        for y in range(IMPORT_CAP):
            c = IMPORT_BANDS[min(9, int((IMPORT_CAP - 1 - y) / IMPORT_CAP * 10))]
            d.line([(0, y), (tw, y)], fill=c + (255,))
    # The fill covers the whole text box (edge rows / columns repeated), so descenders such as
    # the Q's tail and anything past the band get chrome too.
    full = np.pad(np.asarray(fill.convert('RGBA')), ((pad, pad), (pad, pad), (0, 0)), mode='edge')
    letters = Image.fromarray(full)
    letters.putalpha(level)
    # A soft blue glow and a thin bright rim around the letters, as on IMPORT.
    glow_mask = level.filter(ImageFilter.GaussianBlur(6)).point(lambda v: min(255, int(v * 1.1)))
    out = Image.new('RGBA', level.size, IMPORT_GLOW + (0,))
    out.putalpha(glow_mask)
    rim = Image.new('RGBA', level.size, (190, 220, 255, 0))
    rim.putalpha(level.filter(ImageFilter.MaxFilter(3)))
    out = Image.alpha_composite(out, rim)
    out = Image.alpha_composite(out, letters)
    # Back onto the canvas: the text's baseline start at IMPORT's, rotated by its angle.
    canvas = Image.new('RGBA', (W, H), (0, 0, 0, 0))
    canvas.paste(out, (IMPORT_ORIGIN[0] - pad, IMPORT_ORIGIN[1] - IMPORT_CAP - pad))
    return canvas.rotate(IMPORT_ANGLE, resample=Image.BICUBIC, center=IMPORT_ORIGIN)


# ---- Banners measured from the game's own ------------------------------------------------------
# The main menu draws two textures per item: the plain one (1024x512 BC3, silver chrome, e.g.
# IMPORT 9932d94b4940e717) and the highlighted one (2048x512 RGBA8, blue chrome, drawn by
# import_style_banner above with its measured constants).  measured_banner draws the text like
# ANY such banner: the slant, the baseline origin and the capital height come from the
# original's alpha, the chrome from its own letter pixels, the edge and halo colours from its
# edge pixels.
# The blue one keeps import_style_banner (its output stays as it was).
QUIT_SILVER_KEY = '9932d94b4940e717'
QUIT_SILVER = (QUIT_SILVER_KEY, 1024, 512, 'BC3_UNORM', 'Bc3UnormBlock', 'QUIT GAME', 'measured')


def original_texture(game, out, key, w, h, fmt):
    """The game's own texture with this key (dw8_game_textures.Texture): from the game files when
    its place is known, else from the player's dump of it (UC_TEX_DUMP=1); None when neither."""
    try:
        if key in dw8_game_textures.SOURCES:
            return dw8_game_textures.load(game, key)
        dump = os.path.join(out, '..', '..', 'user', 'textures', 'dump', f'{key}_{w}x{h}_{fmt}.dds')
        if os.path.isfile(dump):
            return dw8_game_textures.load_dump(dump)
        print(f'graphics_tab: {key}_{w}x{h}_{fmt} is not a known texture and has no dump')
    except (ValueError, OSError, struct.error) as error:
        print(f'graphics_tab: {error}')
    return None


def measure_layout(a):
    """A banner's layout from its pixels (numpy RGBA): the baseline angle (degrees, positive =
    rising to the right), the baseline's start (x, y), the capital height across the slant, the
    colours of the halo (semi-transparent pixels), of the letters' edge and of the chrome."""
    import math
    import numpy as np
    opaque = a[..., 3] > 250
    cols = np.nonzero(opaque.any(0))[0]
    if len(cols) < 20:
        raise ValueError('no letters in the dump')
    xs = cols.astype(float)
    bottom = np.array([opaque[:, x].nonzero()[0].max() for x in cols], float)
    top = np.array([opaque[:, x].nonzero()[0].min() for x in cols], float)

    def envelope(ys, lower):
        m, b = np.polyfit(xs, ys, 1)
        for _ in range(3):
            r = ys - (m * xs + b)
            keep = ((r > -4) if lower else (r < 4)) & (np.abs(r) < 25)
            if keep.sum() > 10:
                m, b = np.polyfit(xs[keep], ys[keep], 1)
        return m, b

    mb, bb = envelope(bottom, True)
    mt, bt = envelope(top, False)
    slope = (mb + mt) / 2
    angle = -math.degrees(math.atan(slope))
    x0 = int(cols[0])
    origin = (x0, int(round(mb * x0 + bb)))
    cap = abs(bb - bt) * math.cos(math.atan(slope))
    halo = a[(a[..., 3] > 40) & (a[..., 3] < 200)][:, :3]
    halo = tuple(int(v) for v in halo.mean(0)) if len(halo) else (0, 0, 0)
    # The edge: opaque pixels next to a translucent one.
    inner = opaque.copy()
    inner[1:-1, 1:-1] = (opaque[1:-1, 1:-1] & opaque[:-2, 1:-1] & opaque[2:, 1:-1] &
                         opaque[1:-1, :-2] & opaque[1:-1, 2:])
    edge = a[opaque & ~inner][:, :3]
    rim = tuple(int(v) for v in edge.mean(0)) if len(edge) else halo
    chrome = a[inner][:, :3]
    chrome = tuple(int(v) for v in chrome.mean(0)) if len(chrome) else (160, 160, 160)
    return {'angle': angle, 'origin': origin, 'cap': cap, 'halo': halo, 'rim': rim,
            'chrome': chrome, 'size': (a.shape[1], a.shape[0])}


def measured_banner(text, original):
    """`text` drawn like the banner `original` (a Pillow image; see measure_layout), in its stored
    channel order and canvas size."""
    from PIL import Image, ImageDraw, ImageFilter, ImageFont
    import numpy as np
    orig = original.convert('RGBA')
    a = np.asarray(orig)
    lay = measure_layout(a)
    W, H = lay['size']
    angle, (x0, y0), cap = lay['angle'], lay['origin'], lay['cap']
    # A dark edge (the silver banners' black outline) is drawn as an outline, a bright one as the
    # thin rim of the blue banners.
    dark_edge = sum(lay['rim']) < 3 * 90
    cap_letters = cap - (6 if dark_edge else 2)       # the letters inside the edge
    font = ImageFont.truetype(find_font(['timesbd.ttf', 'georgiab.ttf', 'cambriab.ttf']), 400)
    size = round(400 * cap_letters / (font.getbbox('I')[3] - font.getbbox('I')[1]))
    font = ImageFont.truetype(font.path, size)
    left, top, right, bottom = font.getbbox(text, anchor='ls')
    tw, pad = right - left, 40
    cap_i = int(round(cap_letters))
    level = Image.new('L', (tw + 2 * pad, cap_i + 2 * pad), 0)
    ImageDraw.Draw(level).text((pad - left, pad + cap_i), text, font=font, fill=255, anchor='ls')
    # Chrome fill: the original levelled out, its letters' own pixels (not the edge) per row, strung
    # together and stretched to the new text's width.
    flat = orig.rotate(-angle, resample=Image.BICUBIC, center=(x0, y0))
    band = np.asarray(flat.crop((x0, y0 - cap_i, x0 + W - x0, y0)), np.float32)
    lum = band[..., :3].mean(2)
    rows = np.zeros((cap_i, tw, 4), np.float32)
    filled = []
    for y in range(cap_i):
        sel = (band[y, :, 3] > 250) & ((lum[y] > 70) if dark_edge else (band[y, :, 3] > 250))
        px = band[y][sel]
        if len(px) < 8:
            continue
        if dark_edge:
            # The silver banners' chrome is a smooth gradient: the row's median colour (stretching
            # the pixels sideways drew it as scratches).
            rows[y, :, :3] = np.percentile(px[:, :3], 70, axis=0)
        else:
            src = np.linspace(0, len(px) - 1, tw)
            for c in range(3):
                rows[y, :, c] = np.interp(src, np.arange(len(px)), px[:, c])
        rows[y, :, 3] = 255
        filled.append(y)
    if len(filled) < cap_i // 2:
        raise ValueError('too few chrome rows in the dump')
    for y in range(cap_i):
        if rows[y, 0, 3] == 0:
            near = min(filled, key=lambda k: abs(k - y))
            rows[y] = rows[near]
    full = np.pad(rows.astype(np.uint8), ((pad, pad), (pad, pad), (0, 0)), mode='edge')
    letters = Image.fromarray(full)
    letters.putalpha(level)
    out = Image.new('RGBA', level.size, (0, 0, 0, 0))
    if dark_edge:
        # Soft shadow, then the outline, then the chrome letters.
        # (Black and wide, as on the game's own silver banners.)
        shadow = Image.new('RGBA', level.size, (0, 0, 0, 0))
        shadow.putalpha(level.filter(ImageFilter.MaxFilter(9)).filter(ImageFilter.GaussianBlur(6))
                        .point(lambda v: min(255, int(v * 1.5))))
        out = Image.alpha_composite(out, shadow)
        outline = Image.new('RGBA', level.size, lay['rim'] + (0,))
        outline.putalpha(level.filter(ImageFilter.MaxFilter(7)))
        out = Image.alpha_composite(out, outline)
    else:
        glow = Image.new('RGBA', level.size, lay['halo'] + (0,))
        glow.putalpha(level.filter(ImageFilter.GaussianBlur(6)).point(lambda v: min(255, int(v * 1.1))))
        out = Image.alpha_composite(out, glow)
        rim = Image.new('RGBA', level.size, lay['rim'] + (0,))
        rim.putalpha(level.filter(ImageFilter.MaxFilter(3)))
        out = Image.alpha_composite(out, rim)
    out = Image.alpha_composite(out, letters)
    canvas = Image.new('RGBA', (W, H), (0, 0, 0, 0))
    canvas.paste(out, (x0 - pad, y0 - cap_i - pad))
    return canvas.rotate(angle, resample=Image.BICUBIC, center=(x0, y0))


def extra_banners(out):
    """<out>/banners.txt: one banner per line, `KEY WxH DXGI_FORMAT STYLE TEXT...` (style: options,
    main, import, measured; `#` comments), for textures found later (e.g. the main menu's own
    Options labels once dumped). The dump-file format name is derived from the DXGI name."""
    names = {'BC3_UNORM': 'Bc3UnormBlock', 'BC1_UNORM': 'Bc1RgbaUnormBlock', 'BC7_UNORM': 'Bc7UnormBlock',
             'R8G8B8A8_UNORM': 'R8G8B8A8Unorm', 'B8G8R8A8_UNORM': 'B8G8R8A8Unorm'}
    path = os.path.join(out, 'banners.txt')
    result = []
    if not os.path.isfile(path):
        return result
    for line in open(path, encoding='utf-8'):
        parts = line.split()
        if len(parts) < 5 or parts[0].startswith('#'):
            continue
        key, size, dxgi, style = parts[:4]
        w, h = (int(v) for v in size.lower().split('x'))
        result.append((key.lower(), w, h, dxgi.upper(), names.get(dxgi.upper(), dxgi), ' '.join(parts[4:]), style))
    return result


# ---- The string tables --------------------------------------------------------------------
def container(b):
    """A KT container: u32 count, then (offset, size) pairs."""
    n = struct.unpack_from('<I', b, 0)[0]
    return [struct.unpack_from('<II', b, 4 + 8 * i) for i in range(n)]


def build_container(parts):
    head = 4 + 8 * len(parts)
    offs, body = [], bytearray()
    for p in parts:
        offs.append((head + len(body), len(p)))
        body += p
        body += b'\0' * (-len(body) % 4)
    return struct.pack('<I', len(parts)) + b''.join(struct.pack('<II', o, s) for o, s in offs) + bytes(body)


def xl_strings(t):
    """An "XL" string table: XL, u16 version, u32 size, u16 count, u16 entry size (4), u16 header
    size (0x14), ...; count u32 offsets relative to the header's end; NUL-terminated cp1252."""
    magic, version, size, count, esz, hsz = struct.unpack_from('<2sHIHHH', t, 0)
    if magic != b'XL' or esz != 4 or hsz != 0x14:
        raise ValueError('not a string table')
    offs = [struct.unpack_from('<I', t, hsz + 4 * i)[0] for i in range(count)]
    out = []
    for o in offs:
        o += hsz
        out.append(t[o:t.index(b'\0', o)])
    return out, t[:hsz]


def build_xl(strings, head):
    hsz = 0x14
    offs, body = [], bytearray(4 * len(strings))
    for s in strings:
        offs.append(len(body))
        body += s + b'\0'
    for i, o in enumerate(offs):
        struct.pack_into('<I', body, 4 * i, o)
    head = bytearray(head)
    struct.pack_into('<I', head, 4, hsz + len(body))
    struct.pack_into('<H', head, 8, len(strings))
    return bytes(head) + bytes(body)


def relabel_entry(data):
    langs = container(data)
    parts = []
    for li, (o, s) in enumerate(langs):
        sub = data[o:o + s]
        tables = container(sub)
        subparts = []
        for ti, (a, b) in enumerate(tables):
            t = sub[a:a + b]
            ids = {sid: texts for (table, sid), texts in LABELS.items() if table == ti}
            if ids:
                strings, head = xl_strings(t)
                for sid, texts in ids.items():
                    if li == 0 and strings[sid].decode(ENCODING, 'replace') != EXPECTED[(ti, sid)]:
                        raise ValueError(f'table {ti} string {sid}: expected {EXPECTED[(ti, sid)]!r}, found {strings[sid]!r}')
                    strings[sid] = texts[li if li < len(texts) else 0].encode(ENCODING)
                t = build_xl(strings, head)
                check, _ = xl_strings(t)
                for sid, texts in ids.items():
                    assert check[sid] == texts[li if li < len(texts) else 0].encode(ENCODING)
            subparts.append(t)
        parts.append(build_container(subparts))
    return build_container(parts)


def build_overlay(game, out, entry_path):
    """<out>/linkdata: the game index with entry 1 pointing past the end of LINKDATA.BIN, and the
    appended entry (tools/linkdata_mod.py build, replicated so this runs without a shell)."""
    mods = os.path.join(out, 'linkdata')
    os.makedirs(mods, exist_ok=True)
    idx = bytearray(open(os.path.join(game, ARCHIVE + '.IDX'), 'rb').read())
    base = os.path.getsize(os.path.join(game, ARCHIVE + '.BIN'))
    data = open(entry_path, 'rb').read()
    struct.pack_into('<QQQQ', idx, ENTRY * 32, base, len(data), len(data), 0)
    open(os.path.join(mods, ARCHIVE + '.IDX'), 'wb').write(idx)
    open(os.path.join(mods, ARCHIVE + '.BIN.append'), 'wb').write(data)


# ---- The banners ----------------------------------------------------------------------------
FONT_DIRS = [os.path.join(os.environ.get('WINDIR', r'C:\Windows'), 'Fonts'), '/usr/share/fonts']


def find_font(names):
    for d in FONT_DIRS:
        for n in names:
            p = os.path.join(d, n)
            if os.path.isfile(p):
                return p
    return None


def render_banner(width, height, text, style):
    """The game's banners: a serif face, white with a dark outline and a blue glow (Options) or
    bold capitals in a blue gradient (main menu). Rendered at 2x and reduced."""
    from PIL import Image, ImageDraw, ImageFilter, ImageFont
    scale = 2
    W, H = width * scale, height * scale
    img = Image.new('RGBA', (W, H), (0, 0, 0, 0))
    if style == 'options':
        font_path = find_font(['constanb.ttf', 'georgiab.ttf', 'timesbd.ttf'])
        big = ImageFont.truetype(font_path, int(H * 0.62))
        small = ImageFont.truetype(font_path, int(H * 0.47))
        # Small capitals: the first letter large, the rest smaller capitals, on one baseline.
        parts = [(text[0].upper(), big)] + [(c.upper(), small) for c in text[1:]]
        x = int(W * 0.018)
        base_y = int(H * 0.74)
        layer = Image.new('L', (W, H), 0)
        d = ImageDraw.Draw(layer)
        for ch, f in parts:
            d.text((x, base_y), ch, font=f, fill=255, anchor='ls')
            x += int(f.getlength(ch) * 0.96)
        text_w = x
        glow = layer.filter(ImageFilter.GaussianBlur(7 * scale))
        out = Image.new('RGBA', (W, H), (0, 0, 0, 0))
        out.paste((60, 110, 230, 255), mask=glow.point(lambda v: min(255, v * 2)))
        outline = layer.filter(ImageFilter.MaxFilter(2 * scale + 1))
        out.paste((8, 14, 30, 255), mask=outline)
        # White to pale grey, top to bottom.
        grad = Image.new('RGBA', (W, H))
        gd = ImageDraw.Draw(grad)
        for y in range(H):
            t = y / H
            v = int(255 - 70 * max(0.0, (t - 0.45) / 0.55))
            gd.line([(0, y), (W, y)], fill=(v, v, v, 255))
        out.paste(grad, mask=layer)
        img = out
    else:
        font_path = find_font(['timesbd.ttf', 'georgiab.ttf', 'cambriab.ttf'])
        font = ImageFont.truetype(font_path, int(H * 0.56))
        layer = Image.new('L', (W, H), 0)
        d = ImageDraw.Draw(layer)
        d.text((int(W * 0.025), int(H * 0.72)), text, font=font, fill=255, anchor='ls')
        shadow = layer.filter(ImageFilter.GaussianBlur(3 * scale))
        out = Image.new('RGBA', (W, H), (0, 0, 0, 0))
        out.paste((5, 10, 25, 255), mask=shadow.point(lambda v: min(255, v * 2)))
        outline = layer.filter(ImageFilter.MaxFilter(2 * scale + 1))
        out.paste((10, 20, 50, 255), mask=outline)
        grad = Image.new('RGBA', (W, H))
        gd = ImageDraw.Draw(grad)
        for y in range(H):
            t = y / H
            # light steel blue at the top to a deeper blue at the bottom, a bright band mid-way
            r = int(205 - 120 * t)
            g = int(220 - 120 * t)
            b = int(250 - 60 * t)
            if 0.40 < t < 0.47:
                r, g, b = min(255, r + 40), min(255, g + 40), 255
            gd.line([(0, y), (W, y)], fill=(r, g, b, 255))
        out.paste(grad, mask=layer)
        img = out
    img = img.resize((width, height), Image.LANCZOS)
    # DW8's UI textures are stored BGRA (the game's view swaps the channels back): replacement
    # files hold the stored order, like the dumps (STATUS.md, tools/make_glyphs.py).
    r, g, b, a = img.split()
    return Image.merge('RGBA', (b, g, r, a))


def write_dds(img, path, dxgi):
    """A DX10-header DDS (as the port's dumps), one level: the image's bytes as they are for
    R8G8B8A8, dw8_game_textures.encode_bc for BC3."""
    code = {'R8G8B8A8_UNORM': 28, 'BC3_UNORM': 77}.get(dxgi)
    if code is None:
        print(f'graphics_tab: {os.path.basename(path)}: format {dxgi} cannot be written (skipped)')
        return False
    img = img.convert('RGBA')
    payload = img.tobytes() if code == 28 else dw8_game_textures.encode_bc(img, code)
    dw8_game_textures.write_dds(path, img.width, img.height, code, payload)
    return True


def build_textures(game, out, quit_key):
    folder = os.path.join(out, 'textures')
    shutil.rmtree(folder, ignore_errors=True)
    os.makedirs(folder, exist_ok=True)
    try:
        import numpy  # noqa: F401
        import PIL  # noqa: F401
    except ImportError as error:
        print(f'graphics_tab: no pictures, the labels stay text only ({error})')
        return
    banners = []
    if quit_key and quit_key != QUIT_IMPORT_KEY:
        banners.append((quit_key,) + QUIT_BANNER[1:])
    else:
        banners.append(QUIT_IMPORT)
    banners.append(QUIT_SILVER)         # the item's plain (not highlighted) banner
    banners += extra_banners(out)       # <out>/banners.txt
    # One picture failing (a texture of another game version, a missing font) leaves the others
    # and the text alone.
    for key, w, h, dxgi, fmt, text, style in banners:
        path = os.path.join(folder, f'{key}_{w}x{h}_{fmt}.dds')
        try:
            if style == 'import':
                # The original lends its chrome; without it the measured gradient is used.
                orig = original_texture(game, out, key, w, h, fmt)
                img = import_style_banner(text, orig.image() if orig else None)
            elif style == 'measured':
                orig = original_texture(game, out, key, w, h, fmt)   # drawn like the original
                if not orig:
                    print(f'graphics_tab: {text}: skipped')
                    continue
                img = measured_banner(text, orig.image())
            else:
                img = render_banner(w, h, text, style)
            if write_dds(img, path, dxgi):
                print(f'graphics_tab: {os.path.basename(path)} ({text})')
        except Exception as error:  # noqa: BLE001
            print(f'graphics_tab: {key} ({text}) skipped: {type(error).__name__}: {error}')
    for step in (build_label_atlas, build_page_title):
        try:
            step(game, folder)
        except Exception as error:  # noqa: BLE001
            print(f'graphics_tab: {step.__name__} skipped: {type(error).__name__}: {error}')


# The list labels of every menu (Options list, pause list, ...): one atlas, a 356x60 grid, silver
# (normal) and orange (highlighted) copies of each word. NETWORK becomes GRAPHICS in both, built
# from the game's own letters: (word, left cut, right cut, left slope, right slope, extra advance),
# cuts in cell pixels at the baseline, sloped to follow the italics.
LABEL_ATLAS = ('399800c9f80b59ef', 4096, 2048, 'BC3_UNORM', 'Bc3UnormBlock')
LABEL_CELL, LABEL_BASE, LABEL_SLOPE = (356, 60), 47, 0.23
LABEL_WORDS = {'silver': {'CHARACTERS': (5, 1), 'OPTIONS': (4, 5), 'GLOSSARY': (9, 6), 'NETWORK': (3, 10)},
               'orange': {'CHARACTERS': (0, 12), 'OPTIONS': (10, 15), 'GLOSSARY': (4, 17), 'NETWORK': (9, 20)}}
LABEL_CAP, LABEL_SMALL, LABEL_SQUEEZE = 37, 31, 0.82


def small_caps_mask(text, cap, small, base, w, h, x0, squeeze=1.0):
    """text as small caps in Times New Roman Bold Italic (the game's menu lettering), an 'L' image."""
    from PIL import Image, ImageDraw, ImageFont
    path = find_font(['timesbi.ttf', 'georgiaz.ttf', 'cambriaz.ttf'])
    ss = 4
    probe = ImageFont.truetype(path, 800)
    box = probe.getbbox('H')
    ratio = box[3] - box[1]
    big = ImageFont.truetype(path, round(800 * cap / ratio * ss))
    low = ImageFont.truetype(path, round(800 * small / ratio * ss))
    wide = int(w / squeeze) + 8
    im = Image.new('L', (wide * ss, h * ss), 0)
    d = ImageDraw.Draw(im)
    x = float(x0 / squeeze * ss)
    for i, ch in enumerate(text):
        font = big if i == 0 else low
        d.text((x, base * ss), ch, font=font, fill=255, anchor='ls')
        x += font.getlength(ch)
    return im.resize((int(wide * squeeze), h), Image.LANCZOS).crop((0, 0, w, h))


def row_colours(cell, pick, default):
    """The real label's colour per row (its letters' median); missing rows from their neighbours."""
    import numpy as np
    rows = []
    for y in range(cell.shape[0]):
        px = cell[y][pick(cell[y])]
        rows.append(np.median(px[:, :3], axis=0) if len(px) >= 4 else None)
    known = [i for i, v in enumerate(rows) if v is not None]
    if not known:
        return np.tile(np.array(default, np.float32), (cell.shape[0], 1))
    return np.array([rows[min(known, key=lambda k: abs(k - i))] for i in range(cell.shape[0])], np.float32)


def compose_label(atlas, words, silver):
    """GRAPHICS for a label cell, coloured from the NETWORK cell it replaces."""
    import numpy as np
    from PIL import ImageFilter
    cw, ch = LABEL_CELL
    c, r = words['NETWORK']
    old = atlas[r * ch:r * ch + ch, c * cw:c * cw + cw].astype(np.float32)
    m = small_caps_mask('GRAPHICS', LABEL_CAP, LABEL_SMALL, LABEL_BASE, cw, ch, 3, LABEL_SQUEEZE)
    a = np.asarray(m, np.float32)[..., None] / 255
    if silver:
        fill = row_colours(old, lambda p: (p[:, 3] > 230) & (p[:, :3].mean(1) > 90), (200, 200, 200))
        rgb = np.tile(fill[:, None, :], (1, cw, 1))
        shadow = np.asarray(m.filter(ImageFilter.MaxFilter(3)).filter(ImageFilter.GaussianBlur(2.2))
                            .point(lambda v: min(255, int(v * 1.6))), np.float32) / 255
        shadow = np.roll(np.roll(shadow, 1, 0), 1, 1) * 0.9
        out = np.dstack([rgb * a, np.maximum(shadow, a[..., 0]) * 255])
    else:
        fill = row_colours(old, lambda p: (p[:, 3] > 230) & (p[:, 0] - p[:, 2] > 50), (130, 50, 10))
        rim = np.asarray(m.filter(ImageFilter.MaxFilter(5)).filter(ImageFilter.GaussianBlur(0.5)), np.float32) / 255
        rgb = np.full((ch, cw, 3), 255.0, np.float32) * (1 - a) + np.tile(fill[:, None, :], (1, cw, 1)) * a
        out = np.dstack([rgb, np.maximum(rim, a[..., 0]) * 255])
    return np.clip(out, 0, 255).astype(np.uint8)


def build_label_atlas(game, folder):
    """The label atlas with NETWORK -> GRAPHICS, from the game's own atlas. Only the two cells are
    encoded again (a cell is 89 x 15 whole blocks); every other block stays as the game has it.
    One level, as the game's texture."""
    key, w, h, dxgi, fmt = LABEL_ATLAS
    import numpy as np
    orig = dw8_game_textures.load(game, key)
    atlas = np.array(orig.image())
    blocks = orig.linear.copy()
    cw, ch = LABEL_CELL
    for kind, words in LABEL_WORDS.items():
        c, r = words['NETWORK']
        cell = compose_label(atlas, words, kind == 'silver')
        packed = dw8_game_textures.encode_bc(cell, orig.dxgi)
        blocks[r * ch // 4:(r + 1) * ch // 4, c * cw // 4:(c + 1) * cw // 4] = (
            np.frombuffer(packed, np.uint8).reshape(ch // 4, cw // 4, 16))
    name = f'{key}_{w}x{h}_{fmt}.dds'
    dw8_game_textures.write_dds(os.path.join(folder, name), w, h, orig.dxgi, blocks.tobytes())
    print(f'graphics_tab: {name} (NETWORK -> GRAPHICS)')


# The GRAPHICS page's title banner (ee49331f, the 1024x128 slot of the game's page titles): the
# game's lettering, Times New Roman Bold Italic small caps, with its gradient, dark rim and red glow.
def build_page_title(game, folder):
    import numpy as np
    from PIL import Image, ImageFilter
    m = small_caps_mask('GRAPHICS', 58, 39, 76, 1024, 128, 12, 0.97)
    a = np.asarray(m, np.float32)[..., None] / 255
    rim = np.asarray(m.filter(ImageFilter.MaxFilter(3)), np.float32)[..., None] / 255
    glow = np.asarray(m.filter(ImageFilter.MaxFilter(5)).filter(ImageFilter.GaussianBlur(4)), np.float32) / 255 * 0.85
    y = np.arange(128, dtype=np.float32)[:, None]
    t = np.clip((y - 18) / 58, 0, 1)
    g = 235 - 55 * np.sin(np.pi * t * 0.95) ** 2
    rgb = np.stack([g, g, g * 0.98], 2) * np.ones((128, 1024, 3), np.float32)
    colour = np.array([150, 70, 40], np.float32) * (1 - rim) + np.array([25, 14, 10], np.float32) * rim
    colour = colour * (1 - a) + rgb * a
    alpha = np.maximum(np.maximum(glow, rim[..., 0]), a[..., 0]) * 255
    img = Image.fromarray(np.dstack([np.clip(colour, 0, 255), alpha]).astype(np.uint8))
    key, w, h, dxgi, fmt = GRAPHICS_BANNER[:5]
    if write_dds(img, os.path.join(folder, f'{key}_{w}x{h}_{fmt}.dds'), dxgi):
        print('graphics_tab: page title GRAPHICS')


def main():
    args = [a for a in sys.argv[1:] if not a.startswith('--')]
    if len(args) < 2:
        sys.exit(__doc__)
    game, out = os.path.abspath(args[0]), os.path.abspath(args[1])
    quit_key = None
    for a in sys.argv[1:]:
        if a.startswith('--quit-key='):
            quit_key = a.split('=', 1)[1]
    if '--quit-key' in sys.argv[1:]:
        quit_key = sys.argv[sys.argv.index('--quit-key') + 1]
    key_file = os.path.join(out, 'quit_key.txt')
    if not quit_key and os.path.isfile(key_file):
        quit_key = open(key_file).read().strip()
    if quit_key and (len(quit_key) != 16 or any(c not in '0123456789abcdef' for c in quit_key.lower())):
        sys.exit(f'quit key {quit_key!r}: 16 hex digits expected (the dump file name)')
    os.makedirs(out, exist_ok=True)
    entry_path = os.path.join(out, f'{ARCHIVE}_{ENTRY}.bin')
    textures = '--no-textures' not in sys.argv
    # Everything is made again when what it is made from changed: these tools, the game's
    # archive, the options. (File times do not tell: a release's files all carry one date.)
    stamp_path = os.path.join(out, 'made.txt')
    stamp = build_stamp(game, out, quit_key, textures)
    if (os.path.isfile(stamp_path) and open(stamp_path).read().strip() == stamp and os.path.isfile(entry_path)
            and os.path.isfile(os.path.join(out, 'linkdata', ARCHIVE + '.IDX'))):
        print(f'graphics_tab: up to date in {out}')
        return
    if os.path.isfile(stamp_path):
        os.remove(stamp_path)
    data = linkdata_mod.entry(game, ARCHIVE, ENTRY)
    new = relabel_entry(data)
    open(entry_path, 'wb').write(new)
    print(f'graphics_tab: {ARCHIVE}:{ENTRY} relabelled ({len(data)} -> {len(new)} bytes)')
    build_overlay(game, out, entry_path)
    with open(os.path.join(out, 'mod.json'), 'w', encoding='utf-8') as f:
        json.dump({'name': 'Native menu entries (Graphics, Quit Game)',
                   'description': 'Options > GRAPHICS opens the port menu; main menu > QUIT GAME.',
                   'requires': 'dw8_patches.py graphicstab',
                   'entries': {ARCHIVE: {str(ENTRY): os.path.basename(entry_path)}},
                   'textures': 'textures'}, f, indent=1)
    if textures:
        # The pictures never stop the text: without them the entries work with the game's labels.
        try:
            build_textures(game, out, quit_key)
        except Exception as error:  # noqa: BLE001
            print(f'graphics_tab: pictures skipped: {type(error).__name__}: {error}')
    with open(stamp_path, 'w') as f:
        f.write(stamp + '\n')
    print(f'graphics_tab: ready in {out}')


def build_stamp(game, out, quit_key, textures):
    h = hashlib.sha256()
    for name in ('graphics_tab.py', 'dw8_game_textures.py', 'linkdata_mod.py'):
        h.update(open(os.path.join(HERE, name), 'rb').read())
    for name in (ARCHIVE + '.IDX', ARCHIVE + '.BIN'):
        st = os.stat(os.path.join(game, name))
        h.update(f'{name} {st.st_size} {st.st_mtime_ns}\n'.encode())
    banners = os.path.join(out, 'banners.txt')
    h.update(open(banners, 'rb').read() if os.path.isfile(banners) else b'')
    h.update(f'{quit_key} {textures} {os.path.isdir(PYLIBS)}'.encode())
    return h.hexdigest()


if __name__ == '__main__':
    main()
