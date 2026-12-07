"""memscan.py <pattern hex> [process] [max hits] - finds a byte pattern in the running game's
committed memory (guest heap, image data). Read only. Prints the addresses."""
import ctypes, os, sys
from ctypes import wintypes
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import threadrip as tr  # noqa: E402

pattern = bytes.fromhex(sys.argv[1].replace(' ', ''))
exe = sys.argv[2] if len(sys.argv) > 2 else 'DynastyWarriors8.exe'
limit = int(sys.argv[3]) if len(sys.argv) > 3 else 50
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


pid = tr.find_process(exe)
if not pid:
    sys.exit(f'{exe} is not running')
process = k32.OpenProcess(0x0400 | 0x0010, False, pid)
mbi = MBI()
address, hits = 0, 0
while hits < limit and k32.VirtualQueryEx(process, ctypes.c_void_p(address), ctypes.byref(mbi), ctypes.sizeof(mbi)):
    base, size = mbi.BaseAddress or 0, mbi.RegionSize
    readable = mbi.State == 0x1000 and mbi.Protect in (0x02, 0x04, 0x20, 0x40) and size < (1 << 31)
    if readable and base < (1 << 40):
        for off in range(0, size, 1 << 24):
            n = min(1 << 24, size - off)
            buf = ctypes.create_string_buffer(n)
            got = ctypes.c_size_t()
            if not k32.ReadProcessMemory(process, ctypes.c_void_p(base + off), buf, n, ctypes.byref(got)):
                continue
            data = buf.raw[:got.value]
            at = data.find(pattern)
            while at >= 0 and hits < limit:
                print(f'{base + off + at:#014x}')
                hits += 1
                at = data.find(pattern, at + 1)
    address = base + size
    if address >= 1 << 47:
        break
print(f'{hits} hits')
