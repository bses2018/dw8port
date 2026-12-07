"""dw8_live.py [players|units N|find VALUE [size]|filter ADDRFILE VALUE [size]|read ADDR N] -
reads the running DynastyWarriors8.exe (read only) for the cheat menu's addresses.

  players            the battle players (0x1191588 -> stride 0x2d8): unit, HP, musou, awakening
  units N            the first N battle units (0x1191580 -> +0xa5f20, stride 0x30)
  find VALUE [4|2|1] every aligned integer equal to VALUE in the game's writable memory -> hits.txt
  filter FILE VALUE  the addresses in FILE that now hold VALUE -> hits.txt (Cheat Engine style)
  read ADDR N        N bytes at a host address
Offsets are image offsets (as in tools/disasm.py); the image base is found by its code bytes.
"""
import ctypes
import os
import struct
import sys
from ctypes import wintypes

k32 = ctypes.windll.kernel32
k32.ReadProcessMemory.argtypes = [wintypes.HANDLE, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_size_t,
                                  ctypes.POINTER(ctypes.c_size_t)]
k32.VirtualQueryEx.argtypes = [wintypes.HANDLE, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_size_t]
k32.VirtualQueryEx.restype = ctypes.c_size_t


class MBI(ctypes.Structure):
    _fields_ = [('BaseAddress', ctypes.c_void_p), ('AllocationBase', ctypes.c_void_p),
                ('AllocationProtect', wintypes.DWORD), ('PartitionId', wintypes.WORD),
                ('RegionSize', ctypes.c_size_t), ('State', wintypes.DWORD), ('Protect', wintypes.DWORD),
                ('Type', wintypes.DWORD)]


STATE = 0x1191580      # -> battle state: units at +0xa5f20 (0x30 each, 200)
PLAYERS = 0x1191588    # -> battle players (0x2d8 each), count at +0x5b0
SIGNATURE = (0x54A940, bytes.fromhex('554889e541565331c081ffc7000000771c488d05'))

def find_process(exe):
    import subprocess
    out = subprocess.run(['tasklist', '/FI', f'IMAGENAME eq {exe}', '/FO', 'CSV', '/NH'],
                         capture_output=True, text=True).stdout
    for line in out.splitlines():
        cells = line.strip('"').split('","')
        if len(cells) > 1 and cells[0].lower() == exe.lower():
            return int(cells[1])
    return None


pid = find_process('DynastyWarriors8.exe')
if not pid:
    sys.exit('DynastyWarriors8.exe is not running')
process = k32.OpenProcess(0x0400 | 0x0010, False, pid)


def read(address, size):
    buf = ctypes.create_string_buffer(size)
    got = ctypes.c_size_t()
    if not k32.ReadProcessMemory(process, ctypes.c_void_p(address), buf, size, ctypes.byref(got)):
        return None
    return buf.raw[:got.value]


def regions(writable_only=True):
    mbi = MBI()
    address = 0
    while address < 1 << 47:
        if not k32.VirtualQueryEx(process, ctypes.c_void_p(address), ctypes.byref(mbi), ctypes.sizeof(mbi)):
            break
        base, size = mbi.BaseAddress or 0, mbi.RegionSize
        ok = mbi.State == 0x1000 and not (mbi.Protect & 0x100) and mbi.Protect & 0xEE
        if ok and (not writable_only or mbi.Protect & 0xCC):
            yield base, size
        address = base + size


def image_base():
    at, sig = SIGNATURE
    for base, size in regions(False):
        if size > 64 << 20:
            continue
        data = read(base, size)
        if data:
            i = data.find(sig)
            if i >= 0:
                return base + i - at
    sys.exit('image not found')


def q(address):
    d = read(address, 8)
    return struct.unpack('<Q', d)[0] if d else None


def main():
    cmd = sys.argv[1] if len(sys.argv) > 1 else 'players'
    if cmd in ('players', 'units'):
        image = image_base()
        print(f'image {image:#x}')
        state, players = q(image + STATE), q(image + PLAYERS)
        print(f'state {state:#x}  players {players:#x}')
        if not state or not players:
            sys.exit('not in a battle')
        units = state + 0xA5F20
        if cmd == 'units':
            for i in range(int(sys.argv[2]) if len(sys.argv) > 2 else 20):
                u = read(units + i * 0x30, 0x30)
                f = struct.unpack('<12I', u)
                hp, hp2, mx = struct.unpack_from('<fff', u, 0x14)
                print(f'unit {i:3}: {" ".join(f"{x:08x}" for x in f[:5])} hp {hp:9.1f} {hp2:9.1f} max {mx:9.1f} flags {u[0x2c]:02x}')
            return
        count = struct.unpack('<I', read(players + 0x5B0, 4))[0]
        print('players', count)
        for p in range(min(count, 2)):
            b = players + p * 0x2D8
            d = read(b, 0x2D8)
            unit = struct.unpack_from('<I', d, 0x11C)[0]
            u = read(units + unit * 0x30, 0x30) if unit < 200 else None
            hp = struct.unpack_from('<fff', u, 0x14) if u else None
            print(f'P{p + 1} @ {b:#x}: unit {unit} hp {hp} gold(+0x160) {struct.unpack_from("<I", d, 0x160)[0]}')
            print(f'   musou bars {d[0x2B4]}/{d[0x2B5]} points {struct.unpack_from("<I", d, 0x2AC)[0]}'
                  f'/{struct.unpack_from("<I", d, 0x2B0)[0]}  +0x2b8.. {d[0x2B8:0x2D8].hex(" ")}')
            for off in range(0x100, 0x2D8, 16):
                print(f'   +{off:03x}: {d[off:off + 16].hex(" ")}')
        return
    if cmd in ('snap', 'diff'):
        # The save data: the sections the table at 0x11cd060..0x11cd148 points to, as one range.
        image = image_base()
        ptrs = [q(image + g) for g in range(0x11CD068, 0x11CD150, 8)]
        ptrs = [p for p in ptrs if p and p > 1 << 32]
        lo, hi = min(ptrs) & ~0xFFF, (max(ptrs) + 0x10000) & ~0xFFF
        path = sys.argv[2]
        if cmd == 'snap':
            with open(path, 'wb') as f:
                f.write(struct.pack('<QQ', lo, hi) + read(lo, hi - lo))
            print(f'saved {lo:#x}-{hi:#x}')
            return
        old = open(path, 'rb').read()
        olo, ohi = struct.unpack_from('<QQ', old)
        new = read(olo, ohi - olo)
        old = old[16:]
        gold = q(image + 0x11CD0B8)
        for o in range(0, min(len(old), len(new)) - 3, 2):
            if old[o:o + 2] != new[o:o + 2]:
                a = olo + o
                u32o, u32n = struct.unpack_from('<I', old, o & ~3)[0], struct.unpack_from('<I', new, o & ~3)[0]
                print(f'{a:#x} (gold block {a - gold:+#x}): u16 {struct.unpack_from("<H", old, o)[0]} -> '
                      f'{struct.unpack_from("<H", new, o)[0]}   u32@{(a & ~3):#x} {u32o} -> {u32n}')
        return
    if cmd == 'read':
        address, n = int(sys.argv[2], 16), int(sys.argv[3], 0)
        d = read(address, n)
        for off in range(0, len(d), 16):
            print(f'{address + off:#014x}: {d[off:off + 16].hex(" ")}')
        return
    if cmd in ('find', 'filter'):
        size = int(sys.argv[4 if cmd == 'filter' else 3]) if len(sys.argv) > (4 if cmd == 'filter' else 3) else 4
        value = int(sys.argv[3 if cmd == 'filter' else 2], 0)
        want = value.to_bytes(size, 'little', signed=value < 0)
        hits = []
        if cmd == 'find':
            for base, rsize in regions():
                if rsize > 1 << 30:
                    continue
                data = read(base, rsize)
                if not data:
                    continue
                i = data.find(want)
                while i >= 0:
                    if i % size == 0:
                        hits.append(base + i)
                    i = data.find(want, i + 1)
        else:
            for line in open(sys.argv[2]):
                a = int(line, 16)
                if read(a, size) == want:
                    hits.append(a)
        with open('hits.txt', 'w') as f:
            f.writelines(f'{a:x}\n' for a in hits)
        print(len(hits), 'hits', ' '.join(f'{a:#x}' for a in hits[:20]))
        return
    sys.exit(__doc__)


main()
