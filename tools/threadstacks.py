"""threadstacks.py <out dir with boot.bin> [process] [depth] - where every thread of the running
game is waiting: each thread is suspended for a moment, its stack read (up to 256 KiB from RSP) and the
values that are return addresses into the game image (right after a call instruction) printed
as guest offsets, innermost first, with the import the nearest call goes to. Only reads memory.
Windows, ctypes and capstone; for frozen-game diagnosis (which wait, called from where).
"""
import ctypes
import os
import struct
import sys
from ctypes import wintypes

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import disasm  # noqa: E402
import threadrip as tr  # noqa: E402  (process/thread helpers, CONTEXT)

out = sys.argv[1]
exe = sys.argv[2] if len(sys.argv) > 2 else 'DynastyWarriors8.exe'
depth = int(sys.argv[3]) if len(sys.argv) > 3 else 6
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


def read(process, address, size):
    buf = ctypes.create_string_buffer(size)
    got = ctypes.c_size_t()
    if not k32.ReadProcessMemory(process, ctypes.c_void_p(address), buf, size, ctypes.byref(got)):
        return b''
    return buf.raw[:got.value]


image, entry, segs, names, relocs = disasm.load(out)
text = [(a, s) for a, s, f in segs if f & 1]
probe_at = text[0][0] + 0x1000
probe = bytes(image[probe_at:probe_at + 64])
pid = tr.find_process(exe)
if not pid:
    sys.exit(f'{exe} is not running')
process = k32.OpenProcess(0x0400 | 0x0010, False, pid)
# The image base: the allocation whose bytes at the text segment match the converted eboot.
base = None
mbi = MBI()
address = 0
while k32.VirtualQueryEx(process, ctypes.c_void_p(address), ctypes.byref(mbi), ctypes.sizeof(mbi)):
    if mbi.State == 0x1000 and mbi.AllocationBase == mbi.BaseAddress and mbi.RegionSize >= 0x1000:
        candidate = mbi.BaseAddress
        if read(process, candidate + probe_at, 64) == probe:
            base = candidate
            break
    address = (mbi.BaseAddress or 0) + mbi.RegionSize
    if address >= 1 << 47:
        break
if base is None:
    sys.exit('game image not found in the process')
print(f'{exe} pid {pid}, game image at {base:#x}')

# Call sites: a return address r is accepted when r-5 is `call rel32` or r-2..r-6 an indirect call.
stub_names = {}
sym = disasm.symbols()
api = [sym.get(n.split('#')[0], n) for n in names]
got = {t: api[v] for t, k, v, ad in relocs if k == 1}
for a, s in text:
    seg = image[a:a + s]
    pos = seg.find(b'\xff\x25')
    while pos >= 0:
        slot = a + pos + 6 + struct.unpack_from('<i', seg, pos + 2)[0]
        if slot in got:
            stub_names[a + pos] = got[slot]
        pos = seg.find(b'\xff\x25', pos + 1)


def in_text(off):
    return any(a <= off < a + s for a, s in text)


def describe(ret):
    off = ret - base
    if not in_text(off) or off < 5:
        return None
    if image[off - 5] == 0xe8:
        dest = off + struct.unpack_from('<i', image, off - 4)[0]
        return f'{off:#x} (call {dest:#x}{" " + stub_names[dest] if dest in stub_names else ""})'
    for n in (2, 3, 6, 7):
        if off >= n and image[off - n] == 0xff and (image[off - n + 1] & 0x38) == 0x10:
            return f'{off:#x} (indirect call)'
    return None


for tid in tr.threads_of(pid):
    thread = k32.OpenThread(tr.THREAD_ALL, False, tid)
    if not thread:
        continue
    name = tr.thread_name(thread) or ''
    ctx = tr.CONTEXT()
    ctx.ContextFlags = tr.CONTEXT_CONTROL | 0x100002  # + CONTEXT_INTEGER (rbx, rdi)
    if k32.SuspendThread(thread) == 0xFFFFFFFF:
        k32.CloseHandle(thread)
        continue
    ok = k32.GetThreadContext(thread, ctypes.byref(ctx))
    stack = b''
    if ok:  # page by page: a read across the end of the stack fails as a whole
        at = ctx.Rsp
        while len(stack) < 0x40000:
            chunk = read(process, at, 0x1000 - (at & 0xfff))
            if not chunk:
                break
            stack += chunk
            at += len(chunk)
    k32.ResumeThread(thread)
    k32.CloseHandle(thread)
    frames = []
    for i in range(0, len(stack) - 7, 8):
        d = describe(struct.unpack_from('<Q', stack, i)[0])
        if d:
            frames.append(d)
            if len(frames) >= depth:
                break
    if frames:
        print(f'\n{tid} {name}  rbx={ctx.Rbx:#x} rdi={ctx.Rdi:#x}')
        # DUMP_FIELD=<hex offset>: 16 bytes at rbx/rdi + offset (an object field the wait polls).
        for reg in (ctx.Rbx, ctx.Rdi):
            if os.environ.get('DUMP_FIELD') and reg > 0x10000:
                off = int(os.environ['DUMP_FIELD'], 16)
                data = read(process, reg + off, 16)
                if len(data) == 16:
                    print(f'    [{reg:#x}+{off:#x}] = ' + ' '.join(f'{v:08x}' for v in struct.unpack('<4I', data)))
        for f in frames:
            print('   ', f)
