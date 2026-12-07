"""guestmem.py <address hex> [bytes] [process] - reads guest memory of the running game (guest
addresses are host addresses in the port) and prints it as bytes, u32 and floats. Read only.
For checking what a texture or buffer holds in memory against what the GPU sampled.
"""
import ctypes
import struct
import sys
from ctypes import wintypes
import os

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import threadrip as tr  # noqa: E402

address = int(sys.argv[1], 16)
size = int(sys.argv[2], 0) if len(sys.argv) > 2 else 64
exe = sys.argv[3] if len(sys.argv) > 3 else 'DynastyWarriors8.exe'
k32 = ctypes.windll.kernel32
k32.ReadProcessMemory.argtypes = [wintypes.HANDLE, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_size_t,
                                  ctypes.POINTER(ctypes.c_size_t)]
pid = tr.find_process(exe)
if not pid:
    sys.exit(f'{exe} is not running')
process = k32.OpenProcess(0x0010, False, pid)
buf = ctypes.create_string_buffer(size)
got = ctypes.c_size_t()
if not k32.ReadProcessMemory(process, ctypes.c_void_p(address), buf, size, ctypes.byref(got)):
    sys.exit(f'cannot read {address:#x}')
data = buf.raw[:got.value]
for off in range(0, len(data), 16):
    row = data[off:off + 16]
    words = struct.unpack('<%dI' % (len(row) // 4), row[:len(row) // 4 * 4])
    floats = struct.unpack('<%df' % (len(row) // 4), row[:len(row) // 4 * 4])
    print(f'{address + off:#014x}  {row.hex(" ")}  ' + ' '.join(f'{w:08x}' for w in words) +
          '  ' + ' '.join(f'{f:.4g}' for f in floats))
