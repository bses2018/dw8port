#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Mod library layout (folder per mod, toggles + load order in mods.json, later mods win) adapted
# from OCTR's (github.com/Ryu7w7/OCTR-NitroFueled-PC, docs/MODS.md, scripts/mod_*.py, GPL-2.0-or-later).
"""DW8 mod library: LINKDATA entry replacements, merged into the port's overlay (UC_LINKDATA_MODS).

A mod is a folder in the mods folder (default <data>/user/mods):

    <Mod name>/
        mod.json                 optional manifest (see docs/DW8_MODS.md)
        LINKDATA1/960.bin        replaces entry 960 of the game's LINKDATA1 archive (the entry as
        LINKDATA3/12.bin         the game reads it: decompressed, as linkdata_mod.py extract gives)
        preview.png              optional picture for the launcher

mods.json (next to the mods folder) keeps the switches and the load order:
    {"enabled": true, "order": ["A", "B"], "disabled": ["B"]}
Folders not listed yet are added at the end (alphabetically), enabled. Later mods in the order win
when two replace the same entry (each conflict is printed).

The build merges every enabled mod into ONE overlay folder (default <data>/out/linkdata_mods):
<ARCHIVE>.IDX (the game's index with the replaced entries pointing past the end of the game's
.BIN) and <ARCHIVE>.BIN.append (the replacements, stored uncompressed, 0x80-aligned: the same
layout as tools/linkdata_mod.py build, which src/runtime_file.c joins with the game's .BIN).
Requirements of the mods are merged too: model_pool (DW8_MODEL_POOL, tools/dw8_patches.py
modelpool=) takes the largest vertex and index blocks asked for; env values: the later mod wins.

Commands (the launcher runs build at every Play; it is quick when nothing changed):
  python tools/dw8_mods.py list    [--data D] [--mods M] [--config C] [--json]
  python tools/dw8_mods.py build   [--data D] [--game G] [--mods M] [--config C] [--out O] [--json]
  python tools/dw8_mods.py create  --name NAME --entry LINKDATA1/960=<file.bin> [...]
                                   [--author A] [--version V] [--description T]
                                   [--model-pool 0x380000,0x40000] [--env KEY=VALUE] [--data D] [--mods M]
  python tools/dw8_mods.py install <folder or .zip> [--data D] [--mods M]
  python tools/dw8_mods.py set     [--enabled 0|1] [--enable NAME] [--disable NAME]
                                   [--order NAME,NAME,...] [--data D] [--mods M] [--config C]
build prints `ENV KEY=VALUE` lines: the variables the game needs (UC_LINKDATA_MODS, DW8_MODEL_POOL,
...); none when no mod is enabled. Nothing in the game folder is ever written.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import struct
import sys
import tempfile
import zipfile

TOOL_VERSION = 1
ENTRY_SIZE = 32
ALIGN = 0x80
ARCHIVE_RE = re.compile(r'LINKDATA\d*$', re.I)
ENTRY_RE = re.compile(r'(\d+)\.bin$', re.I)
# The game's own model pool blocks (tools/dw8_patches.py modelpool=): requests below are ignored.
POOL_DEFAULT = (0x69000, 0x19000)
POOL_RE = re.compile(r'\s*(0x[0-9a-fA-F]+|\d+)\s*(?:,\s*(0x[0-9a-fA-F]+|\d+)\s*)?$')
MANIFEST = 'mod.json'


# --------------------------------------------------------------------------------------------
# Paths

def default_data():
    """The port's data folder: DW8_DATA_DIR, else the work folder next to dw8_pc."""
    env = os.environ.get('DW8_DATA_DIR')
    if env:
        return Path(env)
    here = Path(__file__).resolve().parent.parent  # dw8_pc
    return here.parent / 'work'


def resolve(args):
    data = Path(args.data) if getattr(args, 'data', None) else default_data()
    mods = Path(args.mods) if getattr(args, 'mods', None) else data / 'user' / 'mods'
    config = Path(args.config) if getattr(args, 'config', None) else mods.parent / 'mods.json'
    return data, mods, config


def default_game(data):
    for candidate in (data.parent / 'CUSA00365', data / 'CUSA00365'):
        if (candidate / 'eboot.bin').is_file():
            return candidate
    return data.parent / 'CUSA00365'


# --------------------------------------------------------------------------------------------
# Manifests and the library

def parse_pool(text):
    """'0x380000,0x40000' -> (vertex, index or None); None when malformed."""
    m = POOL_RE.match(str(text))
    if not m:
        return None
    return int(m.group(1), 0), (int(m.group(2), 0) if m.group(2) else None)


def read_manifest(folder):
    path = folder / MANIFEST
    if not path.is_file():
        return {}, None
    try:
        data = json.loads(path.read_text(encoding='utf-8-sig'))
        if not isinstance(data, dict):
            raise ValueError('the manifest is not a JSON object')
        return data, None
    except (OSError, ValueError) as error:
        return {}, f'{MANIFEST}: {error}'


def scan_entries(folder):
    """{(ARCHIVE, index): path} of a mod folder, plus problems found."""
    entries, problems = {}, []
    for sub in sorted(folder.iterdir(), key=lambda p: p.name.lower()):
        if not sub.is_dir() or not ARCHIVE_RE.match(sub.name):
            continue
        archive = sub.name.upper()
        for f in sorted(sub.iterdir(), key=lambda p: p.name.lower()):
            if f.is_dir():
                problems.append(f'{archive}/{f.name}: folders inside an archive folder are ignored')
                continue
            m = ENTRY_RE.match(f.name)
            if not m:
                if f.suffix.lower() not in ('.txt', '.md', '.png', '.jpg'):
                    problems.append(f'{archive}/{f.name}: not an <entry number>.bin file, ignored')
                continue
            if f.stat().st_size == 0:
                problems.append(f'{archive}/{f.name}: empty file, ignored')
                continue
            key = (archive, int(m.group(1)))
            if key in entries:
                problems.append(f'{archive}/{f.name}: entry {key[1]} given twice, the first is used')
                continue
            entries[key] = f
    return entries, problems


def describe_mod(folder):
    manifest, problem = read_manifest(folder)
    entries, problems = scan_entries(folder)
    if problem:
        problems.insert(0, problem)
    listed = manifest.get('entries')
    if isinstance(listed, (dict, list)):
        for name in listed:
            m = re.fullmatch(r'(LINKDATA\d*)[/\\](\d+)\.bin', str(name), re.I)
            if not m:
                problems.append(f'manifest entry "{name}": expected LINKDATA<n>/<entry>.bin')
            elif (m.group(1).upper(), int(m.group(2))) not in entries:
                problems.append(f'manifest entry "{name}" is missing from the folder')
    requires = manifest.get('requires') if isinstance(manifest.get('requires'), dict) else {}
    pool = None
    if 'model_pool' in requires:
        pool = parse_pool(requires['model_pool'])
        if pool is None:
            problems.append(f'requires.model_pool "{requires["model_pool"]}": expected <vertex>[,<index>] bytes')
    env = manifest.get('env') if isinstance(manifest.get('env'), dict) else {}
    preview = next((folder / n for n in ('preview.png', 'preview.jpg') if (folder / n).is_file()), None)
    return {
        'folder': folder.name,
        'path': str(folder),
        'name': str(manifest.get('name') or folder.name),
        'author': str(manifest.get('author') or ''),
        'version': str(manifest.get('version') or ''),
        'description': str(manifest.get('description') or ''),
        'game': str(manifest.get('game') or ''),
        'model_pool': requires.get('model_pool') if pool else None,
        'pool': pool,
        'env': {str(k): str(v) for k, v in env.items()},
        'entries': [{'archive': a, 'index': i, 'file': str(p), 'size': p.stat().st_size}
                    for (a, i), p in sorted(entries.items())],
        'preview': str(preview) if preview else None,
        'problems': problems,
        '_entries': entries,
    }


def load_config(config):
    try:
        data = json.loads(Path(config).read_text(encoding='utf-8-sig'))
        if isinstance(data, dict):
            return data
    except (OSError, ValueError):
        pass
    return {}


def save_config(config, data):
    config = Path(config)
    config.parent.mkdir(parents=True, exist_ok=True)
    tmp = config.with_suffix('.json.tmp')
    tmp.write_text(json.dumps(data, indent=2, ensure_ascii=False) + '\n', encoding='utf-8')
    os.replace(tmp, config)


def library(mods, config):
    """The mods in load order with their switch: (config dict, [mod dicts with 'enabled'])."""
    cfg = load_config(config)
    folders = sorted([p for p in Path(mods).iterdir() if p.is_dir() and not p.name.startswith('.')],
                     key=lambda p: p.name.lower()) if Path(mods).is_dir() else []
    names = [p.name for p in folders]
    order = [n for n in cfg.get('order', []) if n in names]
    order += [n for n in names if n not in order]
    disabled = set(cfg.get('disabled', []))
    by_name = {p.name: p for p in folders}
    result = []
    for name in order:
        mod = describe_mod(by_name[name])
        mod['enabled'] = name not in disabled
        result.append(mod)
    cfg = {'enabled': bool(cfg.get('enabled', True)), 'order': order,
           'disabled': sorted(n for n in disabled if n in names)}
    return cfg, result


def public(mod):
    return {k: v for k, v in mod.items() if not k.startswith('_')}


# --------------------------------------------------------------------------------------------
# Build

def game_index(game, archive):
    """The game's index file for an archive name (case-insensitive) and its .BIN, or None."""
    game = Path(game)
    for name in (archive, archive.lower()):
        idx, bin_ = game / (name + '.IDX'), game / (name + '.BIN')
        if idx.is_file() and bin_.is_file():
            return idx, bin_
    try:
        for p in game.iterdir():
            if p.name.upper() == archive + '.IDX':
                b = p.with_name(p.name[:-4] + '.BIN')
                if not b.is_file():
                    b = p.with_name(p.name[:-4] + '.bin')
                if b.is_file():
                    return p, b
    except OSError:
        pass
    return None


def merge(mods, log):
    """{(archive, index): (path, mod name)}, env and model pool of the enabled mods in order."""
    chosen, env, env_from = {}, {}, {}
    vertex, index, pool_from = None, None, []
    for mod in mods:
        if not mod['enabled']:
            continue
        for key, path in mod['_entries'].items():
            if key in chosen:
                log(f'conflict: {key[0]}:{key[1]}: "{mod["name"]}" replaces "{chosen[key][1]}" (later in the load order wins)')
            chosen[key] = (path, mod['name'])
        if mod['pool']:
            v, i = mod['pool']
            vertex = max(vertex or 0, v)
            if i is not None:
                index = max(index or 0, i)
            pool_from.append(mod['name'])
        for k, v in mod['env'].items():
            if k in env and env[k] != v:
                log(f'conflict: {k}: "{mod["name"]}" sets {v}, "{env_from[k]}" set {env[k]} (later wins)')
            env[k], env_from[k] = v, mod['name']
    pool = None
    if vertex is not None:
        v = max(vertex, POOL_DEFAULT[0])
        pool = f'{v:#x}' if index is None else f'{v:#x},{max(index, POOL_DEFAULT[1]):#x}'
        if len(pool_from) > 1:
            log(f'model pool {pool}: the largest of {", ".join(pool_from)}')
    return chosen, env, pool


def stamp_of(game, chosen):
    h = hashlib.sha256(f'dw8_mods {TOOL_VERSION}\n'.encode())
    archives = sorted({a for a, _ in chosen})
    for archive in archives:
        found = game_index(game, archive)
        if found:
            for p in found:
                st = p.stat()
                h.update(f'{p.name} {st.st_size} {int(st.st_mtime)}\n'.encode())
    for (archive, i), (path, _) in sorted(chosen.items()):
        st = path.stat()
        h.update(f'{archive} {i} {path} {st.st_size} {st.st_mtime_ns}\n'.encode())
    return h.hexdigest()


def build(game, mods, out, log, also=()):
    """Writes the overlay; returns (env dict, summary dict). Raises ValueError on hard errors."""
    game, out = Path(game), Path(out)
    chosen, env, pool = merge(mods, log)
    # --also LINKDATA/1=<file>: an entry of the port's own (the native menu text), under the mods.
    for item in also:
        target, path = item.split('=', 1)
        archive, index = target.split('/')
        chosen.setdefault((archive, int(index)), (Path(path), 'native menu entries'))
    # Entries the game does not have (archive missing, index past the end) are left out.
    by_archive = {}
    for (archive, i), value in sorted(chosen.items()):
        found = game_index(game, archive)
        if not found:
            log(f'skipped {archive}:{i} ("{value[1]}"): no {archive}.IDX/.BIN in {game}')
            continue
        count = found[0].stat().st_size // ENTRY_SIZE
        if i >= count:
            log(f'skipped {archive}:{i} ("{value[1]}"): {archive} has {count} entries')
            continue
        by_archive.setdefault(archive, {})[i] = value
    chosen = {(a, i): v for a, e in by_archive.items() for i, v in e.items()}
    stamp = stamp_of(game, chosen)
    summary_path = out / 'mods_build.json'
    previous = {}
    try:
        previous = json.loads(summary_path.read_text(encoding='utf-8'))
    except (OSError, ValueError):
        pass
    wanted = {f'{a}.IDX' for a in by_archive} | {f'{a}.BIN.append' for a in by_archive}
    present = {p.name for p in out.glob('LINKDATA*')} if out.is_dir() else set()
    fresh = previous.get('stamp') == stamp and wanted <= present and not (present - wanted)
    if not fresh:
        out.mkdir(parents=True, exist_ok=True)
        for archive, entries in sorted(by_archive.items()):
            idx_path, bin_path = game_index(game, archive)
            idx = bytearray(idx_path.read_bytes())
            base = bin_path.stat().st_size
            tmp_append = out / f'{archive}.BIN.append.tmp'
            pos = 0
            with open(tmp_append, 'wb') as f:
                for i, (path, name) in sorted(entries.items()):
                    aligned = (pos + ALIGN - 1) & ~(ALIGN - 1)
                    f.write(b'\0' * (aligned - pos))
                    pos = aligned
                    with open(path, 'rb') as src:
                        shutil.copyfileobj(src, f, 1 << 20)
                    size = path.stat().st_size
                    struct.pack_into('<QQQQ', idx, i * ENTRY_SIZE, base + pos, size, size, 0)
                    log(f'{archive}:{i} <- "{name}" ({size} bytes)')
                    pos += size
            tmp_idx = out / f'{archive}.IDX.tmp'
            tmp_idx.write_bytes(idx)
            os.replace(tmp_append, out / f'{archive}.BIN.append')
            os.replace(tmp_idx, out / f'{archive}.IDX')
        for name in present - wanted:  # archives no mod replaces any more
            try:
                (out / name).unlink()
                log(f'removed {name} (no enabled mod replaces {name.split(".")[0]} now)')
            except OSError as error:
                raise ValueError(f'cannot remove {out / name}: {error}')
    else:
        log('overlay up to date')
    result_env = dict(env)
    if by_archive:
        result_env['UC_LINKDATA_MODS'] = str(out.resolve())
    if pool:
        result_env['DW8_MODEL_POOL'] = pool
    summary = {
        'stamp': stamp,
        'out': str(out.resolve()),
        'archives': {a: len(e) for a, e in sorted(by_archive.items())},
        'entries': [{'archive': a, 'index': i, 'mod': n, 'file': str(p)}
                    for (a, i), (p, n) in sorted(chosen.items())],
        'mods': [m['name'] for m in mods if m['enabled']],
        'env': result_env,
    }
    if by_archive or out.is_dir():
        out.mkdir(parents=True, exist_ok=True)
        tmp = summary_path.with_suffix('.json.tmp')
        tmp.write_text(json.dumps(summary, indent=2, ensure_ascii=False) + '\n', encoding='utf-8')
        os.replace(tmp, summary_path)
    return result_env, summary


# --------------------------------------------------------------------------------------------
# Creating and installing mods

def safe_name(name):
    name = re.sub(r'[<>:"/\\|?*\x00-\x1f]', '_', name).strip(' .')
    if not name:
        raise ValueError('empty mod name')
    return name


def create(mods, name, entries, author='', version='', description='', model_pool=None, env=()):
    folder = Path(mods) / safe_name(name)
    if folder.exists():
        raise ValueError(f'{folder} exists already')
    specs = []
    for spec in entries:
        target, _, source = spec.partition('=')
        m = re.fullmatch(r'(LINKDATA\d*)[/\\:](\d+)(?:\.bin)?', target.strip(), re.I)
        if not m or not source:
            raise ValueError(f'--entry {spec}: expected LINKDATA<n>/<entry>=<file>')
        source = Path(source)
        if not source.is_file() or source.stat().st_size == 0:
            raise ValueError(f'--entry {spec}: {source} is not a file')
        specs.append((m.group(1).upper(), int(m.group(2)), source))
    if model_pool is not None and parse_pool(model_pool) is None:
        raise ValueError(f'--model-pool {model_pool}: expected <vertex>[,<index>] bytes')
    Path(mods).mkdir(parents=True, exist_ok=True)
    tmp = Path(tempfile.mkdtemp(prefix='.new-', dir=Path(mods)))
    try:
        listed = {}
        for archive, i, source in specs:
            (tmp / archive).mkdir(exist_ok=True)
            shutil.copyfile(source, tmp / archive / f'{i}.bin')
            listed[f'{archive}/{i}.bin'] = ''
        manifest = {'format': 1, 'name': name, 'author': author, 'version': version,
                    'description': description, 'game': 'CUSA00365', 'entries': listed}
        if model_pool:
            manifest['requires'] = {'model_pool': model_pool}
        if env:
            manifest['env'] = dict(e.split('=', 1) for e in env)
        (tmp / MANIFEST).write_text(json.dumps(manifest, indent=2, ensure_ascii=False) + '\n',
                                    encoding='utf-8')
        os.replace(tmp, folder)
    except BaseException:
        shutil.rmtree(tmp, ignore_errors=True)
        raise
    return folder


def mod_root(folder):
    """The folder that holds mod.json / LINKDATA*: the given one or a single wrapper folder."""
    folder = Path(folder)
    for _ in range(3):
        if (folder / MANIFEST).is_file() or any(p.is_dir() and ARCHIVE_RE.match(p.name) for p in folder.iterdir()):
            return folder
        subs = [p for p in folder.iterdir() if p.is_dir()]
        if len(subs) != 1:
            break
        folder = subs[0]
    raise ValueError('no mod.json or LINKDATA<n>/ folder found')


def install(mods, source):
    """Copies a mod folder or unpacks a .zip into the mods folder; returns the new folder."""
    mods, source = Path(mods), Path(source)
    mods.mkdir(parents=True, exist_ok=True)
    tmp = Path(tempfile.mkdtemp(prefix='.install-', dir=mods))
    try:
        if source.is_file() and source.suffix.lower() == '.zip':
            with zipfile.ZipFile(source) as z:
                for info in z.infolist():
                    name = info.filename.replace('\\', '/')
                    parts = [p for p in name.split('/') if p]
                    if not parts or name.startswith('/') or '..' in parts or ':' in parts[0]:
                        if parts:
                            raise ValueError(f'unsafe path in the zip: {info.filename}')
                        continue
                    if info.flag_bits & 1:
                        raise ValueError('encrypted zip files are not supported')
                    target = tmp.joinpath(*parts)
                    if info.is_dir():
                        target.mkdir(parents=True, exist_ok=True)
                        continue
                    target.parent.mkdir(parents=True, exist_ok=True)
                    with z.open(info) as src, open(target, 'wb') as dst:
                        shutil.copyfileobj(src, dst, 1 << 20)
            root = mod_root(tmp)
            default = source.stem
        elif source.is_dir():
            root = mod_root(source)
            default = root.name
        else:
            raise ValueError(f'{source}: expected a mod folder or a .zip file')
        manifest, _ = read_manifest(root)
        name = safe_name(str(manifest.get('name') or default))
        dest = mods / name
        if dest.exists():
            raise ValueError(f'a mod named "{name}" is installed already ({dest})')
        if root.is_relative_to(tmp):
            os.replace(root, dest)
        else:
            shutil.copytree(root, dest)
        entries, problems = scan_entries(dest)
        if not entries:
            shutil.rmtree(dest, ignore_errors=True)
            raise ValueError('the mod replaces no LINKDATA entries (expected LINKDATA<n>/<entry>.bin)')
        return dest, problems
    finally:
        shutil.rmtree(tmp, ignore_errors=True)


# --------------------------------------------------------------------------------------------

def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__.split('\n')[0])
    sub = parser.add_subparsers(dest='command', required=True)
    common = argparse.ArgumentParser(add_help=False)
    common.add_argument('--data', help='the port data folder (default: DW8_DATA_DIR or ../work)')
    common.add_argument('--mods', help='the mods folder (default: <data>/user/mods)')
    common.add_argument('--config', help='switches and order (default: mods.json next to the mods folder)')
    p = sub.add_parser('list', parents=[common])
    p.add_argument('--json', action='store_true')
    p = sub.add_parser('build', parents=[common])
    p.add_argument('--game', help='the game folder (default: CUSA00365 next to the data folder)')
    p.add_argument('--out', help='the overlay folder (default: <data>/out/linkdata_mods)')
    p.add_argument('--also', action='append', default=[], help='LINKDATA<n>/<entry>=<file>: the port\'s own, under the mods')
    p.add_argument('--json', action='store_true')
    p = sub.add_parser('create', parents=[common])
    p.add_argument('--name', required=True)
    p.add_argument('--entry', action='append', required=True, help='LINKDATA<n>/<entry>=<file.bin>')
    p.add_argument('--author', default='')
    p.add_argument('--version', default='')
    p.add_argument('--description', default='')
    p.add_argument('--model-pool')
    p.add_argument('--env', action='append', default=[])
    p.add_argument('--disabled', action='store_true', help='add it switched off')
    p = sub.add_parser('install', parents=[common])
    p.add_argument('source')
    p = sub.add_parser('set', parents=[common])
    p.add_argument('--enabled', choices=('0', '1'))
    p.add_argument('--enable', action='append', default=[])
    p.add_argument('--disable', action='append', default=[])
    p.add_argument('--order')
    args = parser.parse_args(argv)
    for stream in (sys.stdout, sys.stderr):
        try:
            stream.reconfigure(encoding='utf-8', line_buffering=True)
        except (AttributeError, ValueError):
            pass
    data, mods, config = resolve(args)
    try:
        if args.command == 'list':
            cfg, items = library(mods, config)
            if args.json:
                print(json.dumps({'config': cfg, 'mods': [public(m) for m in items]}, indent=2,
                                 ensure_ascii=False))
                return 0
            print(f'Mods folder: {mods} ({"on" if cfg["enabled"] else "OFF"})')
            for n, m in enumerate(items, 1):
                state = 'on ' if m['enabled'] else 'off'
                entries = ', '.join(f'{e["archive"]}:{e["index"]}' for e in m['entries']) or 'no entries'
                print(f'{n:2}. [{state}] {m["name"]} {m["version"]} - {entries}'
                      + (f' (model pool {m["model_pool"]})' if m['model_pool'] else ''))
                for problem in m['problems']:
                    print(f'      ! {problem}')
            return 0
        if args.command == 'build':
            game = Path(args.game) if args.game else default_game(data)
            out = Path(args.out) if args.out else data / 'out' / 'linkdata_mods'
            cfg, items = library(mods, config)
            if not cfg['enabled']:
                for m in items:
                    m['enabled'] = False
            messages = []

            def log(text):
                messages.append(text)
                if not args.json:
                    print(f'Mods: {text}')

            for m in items:
                if m['enabled']:
                    for problem in m['problems']:
                        log(f'"{m["name"]}": {problem}')
            env, summary = build(game, items, out, log, args.also)
            if args.json:
                summary['messages'] = messages
                print(json.dumps(summary, indent=2, ensure_ascii=False))
            else:
                active = [m['name'] for m in items if m['enabled']]
                print(f'Mods: {len(active)} enabled' + (f' ({", ".join(active)})' if active else '')
                      + f', {len(summary["entries"])} entries replaced')
                for key, value in env.items():
                    print(f'ENV {key}={value}')
            return 0
        if args.command == 'create':
            folder = create(mods, args.name, args.entry, args.author, args.version, args.description,
                            args.model_pool, args.env)
            if args.disabled:
                cfg = load_config(config)
                cfg.setdefault('order', [])
                if folder.name not in cfg['order']:
                    cfg['order'].append(folder.name)
                cfg['disabled'] = sorted(set(cfg.get('disabled', [])) | {folder.name})
                cfg.setdefault('enabled', True)
                save_config(config, cfg)
            print(f'Created {folder}' + (' (disabled)' if args.disabled else ''))
            return 0
        if args.command == 'install':
            dest, problems = install(mods, args.source)
            print(f'Installed {dest}')
            for problem in problems:
                print(f'  ! {problem}')
            return 0
        if args.command == 'set':
            cfg, items = library(mods, config)
            names = [m['folder'] for m in items]
            if args.enabled is not None:
                cfg['enabled'] = args.enabled == '1'
            disabled = set(cfg['disabled'])
            for name in args.enable:
                disabled.discard(name)
            for name in args.disable:
                if name not in names:
                    raise ValueError(f'no mod folder "{name}"')
                disabled.add(name)
            if args.order:
                order = [n for n in args.order.split(',') if n in names]
                cfg['order'] = order + [n for n in names if n not in order]
            cfg['disabled'] = sorted(disabled)
            save_config(config, cfg)
            print(json.dumps(cfg, ensure_ascii=False))
            return 0
    except (OSError, ValueError) as error:
        print(f'dw8_mods: {error}', file=sys.stderr)
        return 1
    return 1


if __name__ == '__main__':
    sys.exit(main())
