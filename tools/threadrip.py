"""threadrip.py [process] [thread name prefix] [samples] [interval s] - samples the instruction
pointer of every matching thread (SuspendThread / GetThreadContext / ResumeThread) and prints
the hottest addresses as guest offsets (image base 0x400000) with their module when outside
the game image. Windows, ctypes only; a find-the-idle-loop tool.
"""
import ctypes
from ctypes import wintypes
import collections
import sys
import time

name = sys.argv[1] if len(sys.argv) > 1 else 'DynastyWarriors8.exe'
prefix = sys.argv[2] if len(sys.argv) > 2 else 'NdJobWorker'
samples = int(sys.argv[3]) if len(sys.argv) > 3 else 300
interval = float(sys.argv[4]) if len(sys.argv) > 4 else 0.01
IMAGE_BASE = 0x400000
k32 = ctypes.windll.kernel32
psapi = ctypes.windll.psapi
for fn in (k32.OpenProcess, k32.OpenThread):
    fn.restype = wintypes.HANDLE
k32.SuspendThread.argtypes = k32.ResumeThread.argtypes = [wintypes.HANDLE]
k32.GetThreadContext.argtypes = [wintypes.HANDLE, ctypes.c_void_p]
k32.CloseHandle.argtypes = [wintypes.HANDLE]
psapi.EnumProcessModulesEx.argtypes = [wintypes.HANDLE, ctypes.c_void_p, wintypes.DWORD, ctypes.POINTER(wintypes.DWORD), wintypes.DWORD]
psapi.GetModuleInformation.argtypes = [wintypes.HANDLE, wintypes.HMODULE, ctypes.c_void_p, wintypes.DWORD]
psapi.GetModuleBaseNameW.argtypes = [wintypes.HANDLE, wintypes.HMODULE, ctypes.c_wchar_p, wintypes.DWORD]
TH32CS_SNAPPROCESS, TH32CS_SNAPTHREAD = 0x2, 0x4
THREAD_ALL = 0x40 | 0x2 | 0x8  # QUERY_INFORMATION | SUSPEND_RESUME | GET_CONTEXT
PROCESS_QUERY = 0x0400 | 0x0010
CONTEXT_CONTROL = 0x100001


class PROCESSENTRY32W(ctypes.Structure):
    _fields_ = [('dwSize', wintypes.DWORD), ('cntUsage', wintypes.DWORD), ('th32ProcessID', wintypes.DWORD),
                ('th32DefaultHeapID', ctypes.POINTER(ctypes.c_ulong)), ('th32ModuleID', wintypes.DWORD),
                ('cntThreads', wintypes.DWORD), ('th32ParentProcessID', wintypes.DWORD),
                ('pcPriClassBase', ctypes.c_long), ('dwFlags', wintypes.DWORD), ('szExeFile', ctypes.c_wchar * 260)]


class THREADENTRY32(ctypes.Structure):
    _fields_ = [('dwSize', wintypes.DWORD), ('cntUsage', wintypes.DWORD), ('th32ThreadID', wintypes.DWORD),
                ('th32OwnerProcessID', wintypes.DWORD), ('tpBasePri', ctypes.c_long), ('tpDeltaPri', ctypes.c_long),
                ('dwFlags', wintypes.DWORD)]


class CONTEXT(ctypes.Structure):  # x64, 16-byte aligned
    _align_ = 16
    _fields_ = [('P1Home', ctypes.c_ulonglong * 6), ('ContextFlags', wintypes.DWORD), ('MxCsr', wintypes.DWORD),
                ('SegCs', wintypes.WORD), ('SegDs', wintypes.WORD), ('SegEs', wintypes.WORD), ('SegFs', wintypes.WORD),
                ('SegGs', wintypes.WORD), ('SegSs', wintypes.WORD), ('EFlags', wintypes.DWORD),
                ('Dr', ctypes.c_ulonglong * 6), ('Rax', ctypes.c_ulonglong), ('Rcx', ctypes.c_ulonglong),
                ('Rdx', ctypes.c_ulonglong), ('Rbx', ctypes.c_ulonglong), ('Rsp', ctypes.c_ulonglong),
                ('Rbp', ctypes.c_ulonglong), ('Rsi', ctypes.c_ulonglong), ('Rdi', ctypes.c_ulonglong),
                ('R8', ctypes.c_ulonglong), ('R9', ctypes.c_ulonglong), ('R10', ctypes.c_ulonglong),
                ('R11', ctypes.c_ulonglong), ('R12', ctypes.c_ulonglong), ('R13', ctypes.c_ulonglong),
                ('R14', ctypes.c_ulonglong), ('R15', ctypes.c_ulonglong), ('Rip', ctypes.c_ulonglong),
                ('Rest', ctypes.c_byte * 1024)]


def find_process(exe):
    snap = k32.CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0)
    entry = PROCESSENTRY32W(dwSize=ctypes.sizeof(PROCESSENTRY32W))
    pid = None
    if k32.Process32FirstW(snap, ctypes.byref(entry)):
        while True:
            if entry.szExeFile.lower() == exe.lower():
                pid = entry.th32ProcessID
                break
            if not k32.Process32NextW(snap, ctypes.byref(entry)):
                break
    k32.CloseHandle(snap)
    return pid


def threads_of(pid):
    snap = k32.CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0)
    entry = THREADENTRY32(dwSize=ctypes.sizeof(THREADENTRY32))
    ids = []
    if k32.Thread32First(snap, ctypes.byref(entry)):
        while True:
            if entry.th32OwnerProcessID == pid:
                ids.append(entry.th32ThreadID)
            if not k32.Thread32Next(snap, ctypes.byref(entry)):
                break
    k32.CloseHandle(snap)
    return ids


def thread_name(handle):
    try:
        k32.GetThreadDescription.argtypes = [wintypes.HANDLE, ctypes.POINTER(ctypes.c_wchar_p)]
        p = ctypes.c_wchar_p()
        if k32.GetThreadDescription(handle, ctypes.byref(p)) >= 0 and p.value:
            text = p.value
            k32.LocalFree(p)
            return text
    except AttributeError:
        pass
    return ''


def modules(process):
    """(base, size, name) of the loaded modules, for naming addresses outside the game image."""
    out = []
    count = wintypes.DWORD()
    arr = (wintypes.HMODULE * 1024)()
    if psapi.EnumProcessModulesEx(process, arr, ctypes.sizeof(arr), ctypes.byref(count), 0x3):
        class MODULEINFO(ctypes.Structure):
            _fields_ = [('lpBaseOfDll', ctypes.c_void_p), ('SizeOfImage', wintypes.DWORD), ('EntryPoint', ctypes.c_void_p)]
        for i in range(count.value // ctypes.sizeof(wintypes.HMODULE)):
            info = MODULEINFO()
            buf = ctypes.create_unicode_buffer(260)
            if psapi.GetModuleInformation(process, arr[i], ctypes.byref(info), ctypes.sizeof(info)):
                psapi.GetModuleBaseNameW(process, arr[i], buf, 260)
                out.append((info.lpBaseOfDll, info.SizeOfImage, buf.value))
    return out


def main():
    pid = find_process(name)
    if not pid:
        sys.exit(f'{name} is not running')
    process = k32.OpenProcess(PROCESS_QUERY, False, pid)
    mods = modules(process)
    handles = {}
    for tid in threads_of(pid):
        h = k32.OpenThread(THREAD_ALL, False, tid)
        if h:
            if thread_name(h).startswith(prefix):
                handles[tid] = h
            else:
                k32.CloseHandle(h)
    print(f'{len(handles)} threads named {prefix}* in {name} (pid {pid}); {samples} samples each')
    hist = collections.Counter()
    context = CONTEXT()
    for _ in range(samples):
        for tid, h in handles.items():
            if k32.SuspendThread(h) == 0xFFFFFFFF:
                continue
            context.ContextFlags = CONTEXT_CONTROL
            if k32.GetThreadContext(h, ctypes.byref(context)):
                hist[context.Rip] += 1
            k32.ResumeThread(h)
        time.sleep(interval)


    def describe(rip):
        for base, size, mname in mods:
            if base <= rip < base + size:
                return f'{mname}+{rip - base:#x}'
        return f'guest {rip - IMAGE_BASE:#x}' if rip >= IMAGE_BASE else f'{rip:#x}'


    total = sum(hist.values())
    for rip, n in hist.most_common(25):
        print(f'{n / total * 100:5.1f}%  {describe(rip)}')



if __name__ == '__main__':
    main()
