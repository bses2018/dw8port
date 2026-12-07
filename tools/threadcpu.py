"""threadcpu.py [process name] [seconds] - CPU time per thread of a running process over an
interval, with thread names (Windows; ctypes only). Prints threads sorted by CPU share:
  percent of one core, user/kernel split, name (SetThreadDescription) and start address module.
"""
import ctypes
from ctypes import wintypes
import sys
import time

name = sys.argv[1] if len(sys.argv) > 1 else 'DynastyWarriors8.exe'
seconds = float(sys.argv[2]) if len(sys.argv) > 2 else 20.0
k32 = ctypes.windll.kernel32
TH32CS_SNAPPROCESS, TH32CS_SNAPTHREAD = 0x2, 0x4
THREAD_QUERY_INFORMATION = 0x40


class PROCESSENTRY32W(ctypes.Structure):
    _fields_ = [('dwSize', wintypes.DWORD), ('cntUsage', wintypes.DWORD), ('th32ProcessID', wintypes.DWORD),
                ('th32DefaultHeapID', ctypes.POINTER(ctypes.c_ulong)), ('th32ModuleID', wintypes.DWORD),
                ('cntThreads', wintypes.DWORD), ('th32ParentProcessID', wintypes.DWORD),
                ('pcPriClassBase', ctypes.c_long), ('dwFlags', wintypes.DWORD), ('szExeFile', ctypes.c_wchar * 260)]


class THREADENTRY32(ctypes.Structure):
    _fields_ = [('dwSize', wintypes.DWORD), ('cntUsage', wintypes.DWORD), ('th32ThreadID', wintypes.DWORD),
                ('th32OwnerProcessID', wintypes.DWORD), ('tpBasePri', ctypes.c_long), ('tpDeltaPri', ctypes.c_long),
                ('dwFlags', wintypes.DWORD)]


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


def thread_times(handle):
    c, e, kt, ut = (ctypes.c_ulonglong() for _ in range(4))
    if not k32.GetThreadTimes(handle, ctypes.byref(c), ctypes.byref(e), ctypes.byref(kt), ctypes.byref(ut)):
        return None
    return kt.value / 1e7, ut.value / 1e7  # 100 ns units -> seconds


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


pid = find_process(name)
if not pid:
    sys.exit(f'{name} is not running')
handles = {}
for tid in threads_of(pid):
    h = k32.OpenThread(THREAD_QUERY_INFORMATION, False, tid)
    if h:
        handles[tid] = h
before = {tid: thread_times(h) for tid, h in handles.items()}
time.sleep(seconds)
rows = []
total = 0.0
for tid, h in handles.items():
    a, b = before[tid], thread_times(h)
    if not a or not b:
        continue
    kernel, user = b[0] - a[0], b[1] - a[1]
    cpu = kernel + user
    total += cpu
    rows.append((cpu, user, kernel, tid, thread_name(h)))
rows.sort(reverse=True)
print(f'{name} pid {pid}: {len(rows)} threads, {total / seconds * 100:.0f}% of one core in total over {seconds:.0f} s '
      f'({total / seconds / 16 * 100:.0f}% of 16 threads)')
for cpu, user, kernel, tid, tname in rows[:28]:
    if cpu / seconds < 0.005:
        break
    print(f'{cpu / seconds * 100:6.1f}%  user {user / seconds * 100:5.1f}%  kernel {kernel / seconds * 100:5.1f}%  tid {tid:<6} {tname}')
