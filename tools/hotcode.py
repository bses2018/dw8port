"""hotcode.py [process] [thread name prefix] [out.bin] - samples the matching threads' instruction
pointers briefly, then dumps 512 bytes of code around the hottest address from the live
process to out.bin (disassemble with llvm-objdump -D -b binary -m i386:x86-64 --adjust-vma).
Prints the address and the top addresses. Windows, ctypes only."""
import collections
import ctypes
from ctypes import wintypes
import sys
import time

name = sys.argv[1] if len(sys.argv) > 1 else 'DynastyWarriors8.exe'
prefix = sys.argv[2] if len(sys.argv) > 2 else 'NdJobWorker'
out = sys.argv[3] if len(sys.argv) > 3 else 'hot.bin'
k32 = ctypes.windll.kernel32
k32.OpenProcess.restype = k32.OpenThread.restype = wintypes.HANDLE
k32.SuspendThread.argtypes = k32.ResumeThread.argtypes = k32.CloseHandle.argtypes = [wintypes.HANDLE]
k32.GetThreadContext.argtypes = [wintypes.HANDLE, ctypes.c_void_p]
k32.ReadProcessMemory.argtypes = [wintypes.HANDLE, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_size_t,
                                  ctypes.POINTER(ctypes.c_size_t)]
k32.GetThreadDescription.argtypes = [wintypes.HANDLE, ctypes.POINTER(ctypes.c_wchar_p)]


class PROCESSENTRY32W(ctypes.Structure):
    _fields_ = [('dwSize', wintypes.DWORD), ('cntUsage', wintypes.DWORD), ('th32ProcessID', wintypes.DWORD),
                ('th32DefaultHeapID', ctypes.c_void_p), ('th32ModuleID', wintypes.DWORD),
                ('cntThreads', wintypes.DWORD), ('th32ParentProcessID', wintypes.DWORD),
                ('pcPriClassBase', ctypes.c_long), ('dwFlags', wintypes.DWORD), ('szExeFile', ctypes.c_wchar * 260)]


class THREADENTRY32(ctypes.Structure):
    _fields_ = [('dwSize', wintypes.DWORD), ('cntUsage', wintypes.DWORD), ('th32ThreadID', wintypes.DWORD),
                ('th32OwnerProcessID', wintypes.DWORD), ('tpBasePri', ctypes.c_long), ('tpDeltaPri', ctypes.c_long),
                ('dwFlags', wintypes.DWORD)]


class CONTEXT(ctypes.Structure):
    _align_ = 16
    _fields_ = [('P1Home', ctypes.c_ulonglong * 6), ('ContextFlags', wintypes.DWORD), ('MxCsr', wintypes.DWORD),
                ('Seg', wintypes.WORD * 6), ('EFlags', wintypes.DWORD), ('Dr', ctypes.c_ulonglong * 6),
                ('Regs', ctypes.c_ulonglong * 16), ('Rip', ctypes.c_ulonglong), ('Rest', ctypes.c_byte * 1024)]


snap = k32.CreateToolhelp32Snapshot(0x2, 0)
pe = PROCESSENTRY32W(dwSize=ctypes.sizeof(PROCESSENTRY32W))
pid = None
if k32.Process32FirstW(snap, ctypes.byref(pe)):
    while True:
        if pe.szExeFile.lower() == name.lower():
            pid = pe.th32ProcessID
            break
        if not k32.Process32NextW(snap, ctypes.byref(pe)):
            break
k32.CloseHandle(snap)
if not pid:
    sys.exit(f'{name} is not running')
snap = k32.CreateToolhelp32Snapshot(0x4, 0)
te = THREADENTRY32(dwSize=ctypes.sizeof(THREADENTRY32))
handles = []
if k32.Thread32First(snap, ctypes.byref(te)):
    while True:
        if te.th32OwnerProcessID == pid:
            h = k32.OpenThread(0x40 | 0x2 | 0x8, False, te.th32ThreadID)
            if h:
                p = ctypes.c_wchar_p()
                k32.GetThreadDescription(h, ctypes.byref(p))
                if p.value and p.value.startswith(prefix):
                    handles.append(h)
                else:
                    k32.CloseHandle(h)
        if not k32.Thread32Next(snap, ctypes.byref(te)):
            break
k32.CloseHandle(snap)
hist = collections.Counter()
ctx = CONTEXT()
for _ in range(200):
    for h in handles:
        if k32.SuspendThread(h) != 0xFFFFFFFF:
            ctx.ContextFlags = 0x100001
            if k32.GetThreadContext(h, ctypes.byref(ctx)):
                hist[ctx.Rip] += 1
            k32.ResumeThread(h)
    time.sleep(0.005)
total = sum(hist.values())
top = hist.most_common(8)
for rip, n in top:
    print(f'{n / total * 100:5.1f}%  {rip:#x}')
hot = top[0][0]
start = (hot - 0x100) & ~0xF
process = k32.OpenProcess(0x0410, False, pid)
buf = (ctypes.c_ubyte * 0x200)()
got = ctypes.c_size_t()
if k32.ReadProcessMemory(process, ctypes.c_void_p(start), buf, 0x200, ctypes.byref(got)):
    open(out, 'wb').write(bytes(buf)[:got.value])
    print(f'dumped {got.value:#x} bytes from {start:#x} to {out}')
else:
    print('ReadProcessMemory failed', ctypes.get_last_error())
