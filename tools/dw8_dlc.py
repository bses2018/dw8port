#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Imports the player's own Steam DLC (outfits, Japanese voices) for the launcher's DLC tab.

  python tools/dw8_dlc.py status --data <data dir> [--game <PS4 game dir>] [--pc <Steam game dir>]
  python tools/dw8_dlc.py import --data <data dir> --game <PS4 game dir> --pc <Steam game dir>
                                 [--packs 316442,...] [--cancel FILE] [--workers N] [--cpu]

Supported: the four Old Costume Packs of the Steam version of DYNASTY WARRIORS 8: Xtreme Legends
Complete Edition (the DYNASTY WARRIORS 3, 4, 5 and 6 outfits) and its free Japanese voice pack
(316869). Nothing of the game or its DLC is distributed with the port: everything is made on the
player's PC from the files Steam installed there and from the player's own PS4 game. The PC and PS4 folders are only read.

Written to <data>/user/dlc/ (the game gets the folder as DW8_DLC_DIR):
  S<app id>/USRDIR/DLC/{INFO,DATA}   a finished pack, moved there in one step
  dw8-dlc-set.txt                    the manifest the launcher reads
  .build/                            work in progress: a cancelled import goes on from there

Output, one line each:
  @pcgame PATH             the Steam game folder in use (found or given)
  @pack ID STATE N         STATE: ready (can be imported) | missing | damaged; N outfits (voices: files)
  @installed ID N          a finished pack in the port
  @disk NEED FREE          bytes the import takes, bytes free on the data drive
  @gpu NAME                what the converter runs on
  @outfit DONE TOTAL       after each outfit
  @voice DONE TOTAL        after each voice file, in MB of the Steam files
  @eta SECONDS             estimated time left
  @complete ID             the pack is in the port
  @note TEXT / @error TEXT / @done
"""
import argparse
import os
import queue
import shutil
import struct
import subprocess
import sys
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path[:0] = [HERE, os.path.join(HERE, 'dlc')]
PACKS = {316442: 'DYNASTY WARRIORS 3', 316443: 'DYNASTY WARRIORS 4', 316444: 'DYNASTY WARRIORS 5', 316445: 'DYNASTY WARRIORS 6'}
VOICES, VOICE_ITEMS = 316869, range(0x1841, 0x185a)   # the game wants all 25 items
VOICE_TABLES, VOICE_STREAMS = 24954, range(23150, 23171)   # a copy of the line tables of the long streams
VOICE_BYTES = 3050000000  # the converted voice pack
STEAM_APP, STEAM_FOLDER = 278080, 'Dynasty Warriors 8'
CONVERTER, VOICE_CONVERTER = 1, 1   # raised when the result comes out differently: unfinished work is made again
OUTFIT_BYTES = 13600000  # one converted outfit
FIRST, LAST = 3, 6       # slots of the DW3 .. DW6 outfits: slot = (item id - 250) % 16
MANIFEST = 'dw8-dlc-set.txt'
NO_WINDOW = getattr(subprocess, 'CREATE_NO_WINDOW', 0) | getattr(subprocess, 'BELOW_NORMAL_PRIORITY_CLASS', 0)


class Stop(Exception):
    """An error for the player: one line."""


def say(*words):
    print(*words, flush=True)


def read(path):
    with open(path, 'rb') as f:
        return f.read()


# ---- The item lists (the same container format in the Steam and the PS4 files) -----------------
def cont(b):
    n, = struct.unpack_from('<I', b, 0)
    if not 0 < n < 4096: raise ValueError('not a container')
    out = []
    for k in range(n):
        o, s = struct.unpack_from('<II', b, 4 + 8 * k)
        if o + s > len(b): raise ValueError('a part lies outside the file')
        out.append(b[o:o + s])
    return out


def pack(parts):
    head = struct.pack('<I', len(parts)); o = 4 + 8 * len(parts)
    for p in parts:
        head += struct.pack('<II', o, len(p)); o += len(p)
    return head + b''.join(parts)


def files_of(item):
    """(item id, [(file number, size)])"""
    p0 = cont(item)[0]; iid, n = struct.unpack_from('<iI', p0, 0)
    return iid, [struct.unpack_from('<II', p0, 8 + 8 * k) for k in range(n)]


def fix_names(p1):
    """The Steam western lists hold the English / French / German name tables in language slot 0; the PS4
    build reads one table per slot (slot 0 = English). Spread them out."""
    els = cont(p1)
    if els and len(els[0]) >= 8 and els[0][:2] != b'XL':
        sub = cont(els[0])
        if sub and all(x[:2] == b'XL' for x in sub): return pack([sub[k] if k < len(sub) else els[k] for k in range(len(els))])
    return p1


def ps4_info(items, data_dir):
    """The pack's item list for the port: the converted files' sizes, one name table per language, and the
    ids mirrored inside DW3..DW6: the game lists an officer's outfits by id, so the newest come first."""
    out = []
    for it in items:
        parts = cont(it); p0 = bytearray(parts[0]); iid, fl = files_of(it)
        for k, (n, _) in enumerate(fl): struct.pack_into('<I', p0, 12 + 8 * k, os.path.getsize(os.path.join(data_dir, '%05d.bin' % n)))
        if iid in VOICE_ITEMS: out.append(pack([bytes(p0)] + parts[1:])); continue
        s = (iid - 250) % 16; struct.pack_into('<i', p0, 0, iid - s + FIRST + LAST - s)
        out.append(pack([bytes(p0), fix_names(parts[1])] + parts[2:]))
    return pack(out)


# ---- The Steam game ----------------------------------------------------------------------------
def is_pc_game(d):
    return all(os.path.isfile(os.path.join(d, f)) for f in ('LINKDATA.IDX', 'LINKDATA0.BIN', 'LINKDATA1.BIN', 'LINKDATA2.BIN')) and os.path.isdir(os.path.join(d, 'RES'))


def resolve_pc(path):
    """The game folder for whatever the player picked: the folder itself, one inside it, or the library."""
    path = os.path.abspath(path)
    for d in (path, os.path.dirname(path), *(os.path.join(path, *p, STEAM_FOLDER) for p in ((), ('common',), ('steamapps', 'common')))):
        if is_pc_game(d): return d
    return None


def find_pc():
    """The game folder from Steam's own records, or None."""
    roots = []
    try:
        import winreg
        for hive, key, name in ((winreg.HKEY_CURRENT_USER, r'Software\Valve\Steam', 'SteamPath'), (winreg.HKEY_LOCAL_MACHINE, r'SOFTWARE\WOW6432Node\Valve\Steam', 'InstallPath')):
            try:
                with winreg.OpenKey(hive, key) as k: roots.append(winreg.QueryValueEx(k, name)[0])
            except OSError: pass
    except ImportError: pass
    import re
    for r in list(roots):
        try: roots += [m.replace('\\\\', '\\') for m in re.findall(r'"path"\s+"([^"]+)"', open(os.path.join(r, 'steamapps', 'libraryfolders.vdf'), encoding='utf-8', errors='replace').read())]
        except OSError: pass
    for r in roots:
        d = resolve_pc(r)
        if d: return os.path.normpath(d)
    return None


def check_pack(pc, appid):
    """(state, items): every file the pack's list names must be there at its listed size."""
    path = os.path.join(pc, 'RES', '%dE.bin' % appid)
    if not os.path.isfile(path): return 'missing', []
    try:
        items = cont(read(path)); want = None if appid == VOICES else FIRST + list(PACKS).index(appid)
        if appid == VOICES and [files_of(it)[0] for it in items] != list(VOICE_ITEMS): return 'damaged', []
        for it in items:
            iid, fl = files_of(it)
            if appid != VOICES and (not 250 <= iid <= 1481 or (iid - 250) % 16 != want or not fl): return 'damaged', []
            for n, size in fl:
                if os.path.getsize(os.path.join(pc, 'RES', 'D%05dE.bin' % n)) != size: return 'damaged', []
        return 'ready', items
    except (OSError, ValueError, struct.error): return 'damaged', []


def count(appid, items): return sum(len(files_of(it)[1]) for it in items) if appid == VOICES else len(items)


def check_games(ps4, pc):
    """The converter takes the officers' faces and the metal's grain from fixed places in both games."""
    import dlc_convert, face_transplant, metal_grain
    src = face_transplant.Source(ps4, pc)
    def model(b): return [p[:4] for p in dlc_convert.cont(b)[:2]] == [b'_M1G', b'GT1G']
    for what, name, get in ([('Steam', i, lambda i=i: src.pc_entry(i)) for i in sorted(face_transplant.OFFICER_PC.values())[::9]] +
                            [('PS4', '%s/%d' % e, lambda e=e: src.ps4_entry(*e)) for e in metal_grain.SOURCES[::3]]):
        try: ok = model(get())
        except Exception: ok = False
        if not ok: raise Stop('the %s game files are not the version this import knows (entry %s): nothing was changed' % (what, name))


# ---- What is in the port -----------------------------------------------------------------------
def dlc_dir(data): return os.path.join(data, 'user', 'dlc')


def installed(data):
    """{app id: outfits} of the finished packs, from the manifest, when their files are there."""
    out = {}
    try: lines = open(os.path.join(dlc_dir(data), MANIFEST), encoding='utf-8').read().split('\n')
    except OSError: return out
    if not lines[0].startswith('dw8-dlc-set 1'): return out
    for l in lines[1:]:
        w = l.split()
        if len(w) == 4 and w[0] == 'pack' and w[3] == 'complete' and os.path.isfile(os.path.join(dlc_dir(data), 'S' + w[1], 'USRDIR', 'DLC', 'INFO', w[1] + '.bin')): out[int(w[1])] = int(w[2])
    return out


def write_manifest(data, packs):
    p = os.path.join(dlc_dir(data), MANIFEST)
    with open(p + '.part', 'w', encoding='utf-8', newline='\n') as f:
        f.write('dw8-dlc-set 1\nconverter %d\n' % CONVERTER + ''.join('pack %d %d complete\n' % kv for kv in sorted(packs.items())))
    os.replace(p + '.part', p)


# ---- Workers: this script again, one outfit file per line ---------------------------------------
def load_ncnn(data):
    pylibs = os.path.join(HERE, '..', 'pylibs')
    for d in (pylibs, os.path.join(data, 'hdtools', 'ncnn-py%d%d' % sys.version_info[:2])):
        if os.path.isdir(d) and d not in sys.path: sys.path.append(d)
    import ncnn
    return ncnn


def voice_worker(a):
    sys.path.insert(0, os.path.join(HERE, 'voice')); import jp_voice
    for line in sys.stdin:
        _, src, dst = line.rstrip('\n').split('\t')
        try: jp_voice.convert_file(src, dst + '.part'); os.replace(dst + '.part', dst); say('ok')
        except OSError as e: say('full' if e.errno == 28 else 'bad %r' % (e,))
        except Exception as e: say('bad %r' % (e,))


def worker(a):
    if a.voices: return voice_worker(a)
    load_ncnn(a.data); import ncnn, nets, dlc_convert, face_transplant
    nets.start(ncnn, a.cpu); dlc_convert.FACE = face_transplant.Source(a.game, a.pc); say('@gpu', nets.device_name)
    for line in sys.stdin:
        iid, src, dst = line.rstrip('\n').split('\t')
        try:
            dlc_convert.FACE.item = int(iid); data, rep, _ = dlc_convert.convert_file(src)
            for r in rep:
                if r.startswith('face: ERROR'): say('@note outfit %s: %s' % (iid, r))
            with open(dst + '.part', 'wb') as f: f.write(data)
            os.replace(dst + '.part', dst); say('ok')
        except OSError as e: say('full' if e.errno == 28 else 'bad %r' % (e,))
        except Exception as e: say('bad %r' % (e,))
    nets.stop()


class Pool:
    def __init__(self, a, jobs, on_done):
        self.a, self.on_done = a, on_done; self.jobs = queue.Queue(); self.dead = False; self.fatal = None; self.procs = []; self.lock = threading.Lock()
        for j in jobs: self.jobs.put(j)
        self.threads = [threading.Thread(target=self.serve, daemon=True) for _ in range(min(a.workers, max(1, len(jobs))))]
        for t in self.threads: t.start()

    def spawn(self, cpu):
        cmd = [sys.executable] + (['-I'] if sys.flags.isolated else []) + [os.path.abspath(__file__), 'worker', '--data', self.a.data, '--game', self.a.game, '--pc', self.a.pc] + (['--cpu'] if cpu else []) + (['--voices'] if self.a.voices else [])
        env = dict(os.environ, OPENBLAS_NUM_THREADS='1', DW8_DLC_THREADS=str(max(1, min(2, (os.cpu_count() or 4) // self.a.workers))), PYTHONIOENCODING='utf-8')
        p = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, encoding='utf-8', errors='replace', creationflags=NO_WINDOW, env=env)
        with self.lock:
            self.procs.append(p)
            if self.dead: p.kill()
        return p

    def ask(self, p, job):
        """'ok', 'full', 'bad ...' or 'gone ...' (the process ended: a graphics driver can take it down)."""
        last = ''
        try: p.stdin.write('%d\t%s\t%s\n' % job[:3]); p.stdin.flush()
        except OSError: pass
        for line in p.stdout:
            line = line.strip()
            if line == 'ok' or line == 'full' or line.startswith('bad '): return line
            if line.startswith('@'): say(line)
            elif line and not line.startswith('['): last = line
        return 'gone ' + last

    def serve(self):
        p = None; cpu = self.a.cpu
        try:
            while not self.dead:
                try: job = self.jobs.get_nowait()
                except queue.Empty: break
                for attempt in range(2):
                    p = p or self.spawn(cpu); r = self.ask(p, job)
                    if r == 'ok' or r == 'full' or self.dead: break
                    if r.startswith('gone'):
                        p.wait(); p = None
                        if not cpu and not self.a.voices: say('@note the converter stopped on the graphics card: going on with the processor'); cpu = True
                if self.dead: break
                if r == 'full': self.fatal = 'the drive is full'; break
                self.on_done(job, None if r == 'ok' else r)
        except Exception as e: self.fatal = 'the converter did not start: %r' % (e,)
        finally:
            if p and not self.dead:
                try: p.stdin.close(); p.wait(20)
                except Exception: p.kill()

    def stop(self):
        with self.lock:
            self.dead = True
            for p in self.procs:
                if p.poll() is None: p.kill()
        for t in self.threads: t.join(10)


def default_workers(voices=False):
    """What the processor and the memory allow (a worker takes up to about 1.5 GB, for voices 0.5 GB)."""
    n = (os.cpu_count() or 4) * (3 if voices else 2) // 5
    try:
        import ctypes
        class M(ctypes.Structure): _fields_ = [('len', ctypes.c_uint32), ('load', ctypes.c_uint32)] + [(k, ctypes.c_uint64) for k in 'abcdefg']
        m = M(len=ctypes.sizeof(M)); ctypes.windll.kernel32.GlobalMemoryStatusEx(ctypes.byref(m)); n = min(n, int((m.b / 2 ** 30 - 2) // (.7 if voices else 2)))
    except Exception: pass
    return max(1, min(12 if voices else 6, n))


# ---- Commands ----------------------------------------------------------------------------------
def pc_of(a):
    pc = resolve_pc(a.pc) if a.pc else find_pc()
    if a.pc and not pc: raise Stop('this folder does not hold the Steam version of DYNASTY WARRIORS 8 (no LINKDATA.IDX and RES folder)')
    return pc


def free_bytes(data):
    d = os.path.abspath(data)
    while not os.path.isdir(d): d = os.path.dirname(d)
    return shutil.disk_usage(d).free


def status(a):
    have = installed(a.data)
    for appid, n in sorted(have.items()): say('@installed', appid, n)
    pc = pc_of(a)
    if not pc: say('@done'); return
    say('@pcgame', pc); need = 0
    for appid in (*PACKS, VOICES):
        state, items = check_pack(pc, appid); say('@pack', appid, state, count(appid, items))
        if state == 'ready' and appid not in have: need += VOICE_BYTES if appid == VOICES else len(items) * OUTFIT_BYTES
    say('@disk', need, free_bytes(a.data)); say('@done')


def import_packs(a):
    pc = a.pc = pc_of(a)
    if not pc: raise Stop('the Steam version of DYNASTY WARRIORS 8 was not found: choose its folder')
    say('@pcgame', pc); todo = {}
    for appid in ([int(x) for x in a.packs.split(',')] if a.packs else (*PACKS, VOICES)):
        if appid not in PACKS and appid != VOICES: raise Stop('only the DW3, DW4, DW5 and DW6 outfit packs and the Japanese voices are supported (not %d)' % appid)
        state, items = check_pack(pc, appid); say('@pack', appid, state, count(appid, items))
        if state == 'damaged': say('@note the %s are not complete in the Steam folder: let Steam verify the game files' % ('Japanese voices' if appid == VOICES else PACKS[appid] + ' outfits'))
        if state == 'ready': todo[appid] = items
    if not todo: raise Stop('no supported DLC (DW3, DW4, DW5 or DW6 outfits, Japanese voices) is installed in the Steam folder')
    voices = todo.pop(VOICES, None)
    if todo: check_games(a.game, pc)
    root = dlc_dir(a.data); build = os.path.join(root, '.build'); os.makedirs(build, exist_ok=True); mark = os.path.join(build, 'converter.txt'); made_by = '%d %d' % (CONVERTER, VOICE_CONVERTER)
    if not os.path.isfile(mark) or read(mark).decode().strip() != made_by:
        for appid in (*PACKS, VOICES): shutil.rmtree(os.path.join(build, str(appid)), ignore_errors=True)
        with open(mark, 'w') as f: f.write(made_by)
    jobs = []; stage = os.path.join(build, str(VOICES)); vjobs = []
    for appid, items in todo.items():
        d = os.path.join(build, str(appid), 'DATA'); os.makedirs(d, exist_ok=True)
        for it in items:
            iid, fl = files_of(it)
            for n, size in fl:
                src, dst = os.path.join(pc, 'RES', 'D%05dE.bin' % n), os.path.join(d, '%05d.bin' % n)
                if n == fl[0][0]:  # the model; the others are small and stay as they are
                    if not os.path.isfile(dst): jobs.append((iid, src, dst, appid))
                else: shutil.copyfile(src, dst)
    if voices:
        d = os.path.join(stage, 'DATA'); os.makedirs(d, exist_ok=True)
        fl = [f for it in voices for f in files_of(it)[1]]; all_mb = sum(s for _, s in fl) / 1e6
        for n, size in sorted(fl, key=lambda f: -f[1]):  # the long ones first: they end together
            dst = os.path.join(d, '%05d.bin' % n)
            if n != VOICE_TABLES and not os.path.isfile(dst): vjobs.append((n, os.path.join(pc, 'RES', 'D%05dE.bin' % n), dst, size / 1e6))
    need = len(jobs) * OUTFIT_BYTES + (int(VOICE_BYTES * sum(j[3] for j in vjobs) / all_mb) if voices else 0); free = free_bytes(a.data); say('@disk', need, free)
    if need + 200000000 > free: raise Stop('not enough free space: %.1f GB needed, %.1f GB free' % ((need + 2e8) / 1e9, free / 1e9))
    if todo: outfits(a, todo, jobs, build)
    if voices: import_voices(a, voices, vjobs, all_mb, stage)
    os.remove(mark)
    try: os.rmdir(build)
    except OSError: pass
    say('@done')


def outfits(a, todo, jobs, build):
    left = {p: sum(j[3] == p for j in jobs) for p in todo}; bad = {p: {} for p in todo}; total = sum(map(len, todo.values())); done = [total - len(jobs)]
    say('@outfit', done[0], total); t0 = time.monotonic(); start = done[0]; lock = threading.Lock(); finished = []

    def on_done(job, error):
        with lock:
            iid, _, _, appid = job
            if error: bad[appid][iid] = error; say('@note outfit %d could not be converted: %s' % (iid, error))
            else:
                done[0] += 1; say('@outfit', done[0], total); n = done[0] - start
                if n >= a.workers: say('@eta', int((time.monotonic() - t0) / n * (total - done[0])))
            left[appid] -= 1
            if left[appid] == 0: finished.append(appid)
    pool = Pool(a, jobs, on_done); finished += [p for p in todo if left[p] == 0 and p not in finished]; handled = set()
    try:
        while True:
            alive = any(t.is_alive() for t in pool.threads)
            if a.cancel and os.path.exists(a.cancel): raise Stop('cancelled')
            if pool.fatal: raise Stop(pool.fatal)
            if sum(map(len, bad.values())) > 5: raise Stop('too many outfits could not be converted: ' + next(e for b in bad.values() for e in b.values()))
            for appid in [p for p in finished if p not in handled]:
                handled.add(appid); finish(a, appid, todo[appid], bad[appid], os.path.join(build, str(appid)))
            if not alive and len(handled) == len(todo): break
            if not alive and len(finished) < len(todo): raise Stop(pool.fatal or 'the converter stopped')
            time.sleep(.2)
    finally: pool.stop()


def import_voices(a, items, jobs, all_mb, stage):
    """The voice files; the game wants the pack complete, so one that fails ends the import."""
    import copy
    a = copy.copy(a); a.voices = True; a.workers = a.voice_workers; done = [all_mb - sum(j[3] for j in jobs)]; start = done[0]; left = [len(jobs)]; bad = []; lock = threading.Lock(); t0 = time.monotonic(); say('@eta -1'); say('@voice', int(done[0]), int(all_mb))

    def on_done(job, error):
        with lock:
            left[0] -= 1
            if error: bad.append('voice file %d could not be converted: %s' % (job[0], error)); return
            done[0] += job[3]; say('@voice', int(done[0]), int(all_mb)); t = time.monotonic() - t0
            if t > 20: say('@eta', int(t / (done[0] - start) * (all_mb - done[0])))
    pool = Pool(a, jobs, on_done)
    try:
        while True:
            alive = any(t.is_alive() for t in pool.threads)
            if a.cancel and os.path.exists(a.cancel): raise Stop('cancelled')
            if pool.fatal: raise Stop(pool.fatal)
            if bad: raise Stop(bad[0])
            if not alive:
                if left[0]: raise Stop('the converter stopped')
                break
            time.sleep(.2)
    finally: pool.stop()
    d = os.path.join(stage, 'DATA'); tables = []
    for n in VOICE_STREAMS:
        with open(os.path.join(d, '%05d.bin' % n), 'rb') as f: h = f.read(4); tables.append(h + f.read(8 * struct.unpack('<I', h)[0]))
    with open(os.path.join(d, '%05d.bin' % VOICE_TABLES), 'wb') as f: f.write(pack(tables))
    finish(a, VOICES, items, {}, stage)


def finish(a, appid, items, bad, stage):
    """The pack's list, then the whole folder into place in one move."""
    items = [it for it in items if files_of(it)[0] not in bad]; data = os.path.join(stage, 'DATA'); dst = os.path.join(dlc_dir(a.data), 'S%d' % appid)
    if not items: raise Stop('no outfit of the pack could be converted')
    keep = {'%05d.bin' % n for it in items for n, _ in files_of(it)[1]}
    for f in os.listdir(data):
        if f not in keep: os.remove(os.path.join(data, f))
    info = ps4_info(items, data); new = os.path.join(stage, 'new'); shutil.rmtree(new, ignore_errors=True); root = os.path.join(new, 'USRDIR', 'DLC'); os.makedirs(os.path.join(root, 'INFO'))
    with open(os.path.join(root, 'INFO', '%d.bin' % appid), 'wb') as f: f.write(info)
    have = installed(a.data); have.pop(appid, None); write_manifest(a.data, have)  # not offered while it is replaced
    old = os.path.join(stage, 'old')
    if os.path.isdir(dst): shutil.rmtree(old, ignore_errors=True); os.replace(dst, old)
    os.replace(data, os.path.join(root, 'DATA')); os.replace(new, dst); have[appid] = count(appid, items); write_manifest(a.data, have)
    shutil.rmtree(stage, ignore_errors=True); say('@complete', appid)


def main():
    ap = argparse.ArgumentParser(description='Imports the Steam DW3-DW6 outfit packs and Japanese voices (see the text at the top of this file).')
    ap.add_argument('command', choices=['status', 'import', 'worker']); ap.add_argument('--data', required=True); ap.add_argument('--game', default=''); ap.add_argument('--pc', default='')
    ap.add_argument('--packs', default=''); ap.add_argument('--cancel', default=''); ap.add_argument('--workers', type=int, default=0); ap.add_argument('--cpu', action='store_true'); ap.add_argument('--voices', action='store_true', help=argparse.SUPPRESS)
    a = ap.parse_args(); a.voice_workers = a.workers or default_workers(True); a.workers = a.workers or default_workers()
    for s in (sys.stdout, sys.stdin):
        try: s.reconfigure(encoding='utf-8')
        except Exception: pass
    pylibs = os.path.join(HERE, '..', 'pylibs')
    if os.path.isdir(pylibs): sys.path.append(pylibs)
    try: {'status': status, 'import': import_packs, 'worker': worker}[a.command](a)
    except Stop as e: say('@error', e); return 1
    except OSError as e: say('@error', 'the drive is full' if e.errno == 28 else '%s: %s' % (e.strerror, e.filename)); return 1
    return 0


if __name__ == '__main__': sys.exit(main())
