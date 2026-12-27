/* ucport: after dw8xl-pc-port 7f63c1e, c4b74c7 and 8f854dd (src/probe.c, which carries no licence
 * header; the project is under the GNU GPL v2 like this one: dump_threads,
 * sample_guest_threads, hang_watch_thread, dump_request_thread), in a file of its own. Left out:
 * their scan of the game's sound stream objects (offsets of their eboot) and the F10 key (their
 * overlay); the request file does the same.
 *
 * Diagnostics, off by default:
 *   UC_HANG_WATCH=1     when the game has shown no new frame for 10 s (UC_HANG_SECONDS), the log
 *                       gets every thread's place and the game return addresses on its stack, the
 *                       event flag waiters, the runtime counters and 3 s of samples of the threads
 *                       that run game code; again after frames resume, at most 3 times. The game
 *                       goes on. The game flips on menus and loading screens too.
 *   UC_DUMP_FILE=<file> whenever that file appears, the same report is written and the file is
 *                       deleted (a hang that still flips; a look at a healthy game).
 * Frames are counted at the game's own flip call (sceVideoOutSubmitFlip), through a stand-in that
 * only counts and jumps on; without the two variables the import is bound as before and no thread
 * is started. The 10 s are wall-clock time: the frame rate (60 or 120 FPS patches) does not matter. */
#define _GNU_SOURCE
#include "runtime.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

volatile uint64_t runtime_hangwatch_flips;
uintptr_t runtime_hangwatch_real_flip;
void runtime_hangwatch_flip_entry(void);
__asm__(".text\n.globl runtime_hangwatch_flip_entry\nruntime_hangwatch_flip_entry:\n"
        " lock incq runtime_hangwatch_flips(%rip)\n jmp *runtime_hangwatch_real_flip(%rip)\n");

static int watch_enabled(void) {
    static int value=-1;
    if (value<0) {
        const char *watch=getenv("UC_HANG_WATCH"), *file=getenv("UC_DUMP_FILE");
        value=(watch && watch[0]=='1') || (file && file[0]);
    }
    return value;
}
uintptr_t runtime_hangwatch_wrap(const char *name, uintptr_t address) {
    if (!address || !watch_enabled() || !runtime_same_nid(name,"U46NwOiJpys") /* sceVideoOutSubmitFlip */) return address;
    runtime_hangwatch_real_flip=address;
    return (uintptr_t)runtime_hangwatch_flip_entry;
}

#ifdef _WIN32
#include <windows.h>
#include <tlhelp32.h>

static void describe(char *out, size_t size, uintptr_t address) {
    const uintptr_t image=(uintptr_t)runtime_image_base();
    HMODULE module=NULL;
    char name[MAX_PATH]="?";
    if (image && address-image<runtime_image_size()) { snprintf(out,size,"guest offset 0x%" PRIxPTR,address-image); return; }
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,(LPCSTR)address,&module) && module) {
        GetModuleFileNameA(module,name,sizeof(name));
        const char *base=strrchr(name,'\\');
        snprintf(out,size,"%s+0x%" PRIxPTR,base ? base+1 : name,address-(uintptr_t)module);
        return;
    }
    snprintf(out,size,"%p",(void *)address);
}
static void thread_name(HANDLE thread, char *out, size_t size) {
    typedef HRESULT (WINAPI *GetDescription)(HANDLE,PWSTR *);
    static GetDescription get_description;
    static int looked_up;
    if (!looked_up) { get_description=(GetDescription)(void (*)(void))GetProcAddress(GetModuleHandleA("kernel32.dll"),"GetThreadDescription"); looked_up=1; }
    out[0]=0;
    PWSTR wide=NULL;
    if (!get_description || FAILED(get_description(thread,&wide)) || !wide) return;
    size_t i=0;
    for (; wide[i] && i+1<size; ++i) out[i]=wide[i]<128 ? (char)wide[i] : '?';
    out[i]=0;
    LocalFree(wide);
}
static void dump_threads(void) {
    const uintptr_t image=(uintptr_t)runtime_image_base();
    const uint64_t image_size=runtime_image_size();
    HANDLE snap=CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD,0);
    if (snap==INVALID_HANDLE_VALUE) return;
    THREADENTRY32 entry={.dwSize=sizeof(entry)};
    const DWORD pid=GetCurrentProcessId(), self=GetCurrentThreadId();
    for (BOOL ok=Thread32First(snap,&entry); ok; ok=Thread32Next(snap,&entry)) {
        if (entry.th32OwnerProcessID!=pid || entry.th32ThreadID==self) continue;
        HANDLE thread=OpenThread(THREAD_SUSPEND_RESUME|THREAD_GET_CONTEXT|THREAD_QUERY_LIMITED_INFORMATION,FALSE,entry.th32ThreadID);
        if (!thread) continue;
        char name[64];
        thread_name(thread,name,sizeof(name));
        CONTEXT c={.ContextFlags=CONTEXT_CONTROL|CONTEXT_INTEGER};
        static uintptr_t stack[4096];
        SIZE_T got=0;
        BOOL have=FALSE;
        /* Only system calls while it is stopped: it may hold the heap, loader or stdio lock. */
        if (SuspendThread(thread)!=(DWORD)-1) {
            if ((have=GetThreadContext(thread,&c)))
                ReadProcessMemory(GetCurrentProcess(),(void *)(uintptr_t)c.Rsp,stack,sizeof(stack),&got);
            ResumeThread(thread);
        }
        if (have) {
            char where[MAX_PATH+96];
            describe(where,sizeof(where),(uintptr_t)c.Rip);
            fprintf(stderr,"thread %lu '%s' at %s rdi=0x%llx rbx=0x%llx r14=0x%llx\n",entry.th32ThreadID,name,where,
                    (unsigned long long)c.Rdi,(unsigned long long)c.Rbx,(unsigned long long)c.R14);
            for (size_t i=0, shown=0; i<got/sizeof(*stack) && shown<10; ++i)
                if (image && stack[i]-image<image_size) {
                    fprintf(stderr,"  guest return 0x%" PRIxPTR "\n",stack[i]-image); ++shown;
                }
        }
        CloseHandle(thread);
    }
    CloseHandle(snap);
    fflush(stderr);
}
/* Where the threads that run game code are, 30 times over 3 s. A thread that stays in one small
 * range of game code is looping; one that moves around is working. */
static void sample_guest_threads(void) {
    enum { THREADS=512, SAMPLES=30 };
    static struct { DWORD id; HANDLE thread; uint32_t rip[SAMPLES]; unsigned n; } t[THREADS];
    const uintptr_t image=(uintptr_t)runtime_image_base();
    const uint64_t image_size=runtime_image_size();
    unsigned count=0;
    HANDLE snap=CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD,0);
    if (snap==INVALID_HANDLE_VALUE) return;
    THREADENTRY32 entry={.dwSize=sizeof(entry)};
    const DWORD pid=GetCurrentProcessId(), self=GetCurrentThreadId();
    for (BOOL ok=Thread32First(snap,&entry); ok && count<THREADS; ok=Thread32Next(snap,&entry)) {
        if (entry.th32OwnerProcessID!=pid || entry.th32ThreadID==self) continue;
        HANDLE thread=OpenThread(THREAD_SUSPEND_RESUME|THREAD_GET_CONTEXT|THREAD_QUERY_LIMITED_INFORMATION,FALSE,entry.th32ThreadID);
        if (!thread) continue;
        t[count].id=entry.th32ThreadID; t[count].thread=thread; t[count].n=0; ++count;
    }
    CloseHandle(snap);
    for (unsigned sample=0; sample<SAMPLES; ++sample, Sleep(100))
        for (unsigned i=0;i<count;++i) {
            CONTEXT c={.ContextFlags=CONTEXT_CONTROL};
            BOOL have=FALSE;
            if (SuspendThread(t[i].thread)!=(DWORD)-1) { have=GetThreadContext(t[i].thread,&c); ResumeThread(t[i].thread); }
            if (have && image && (uintptr_t)c.Rip-image<image_size) t[i].rip[t[i].n++]=(uint32_t)((uintptr_t)c.Rip-image);
        }
    fprintf(stderr,"Hang: threads in game code, %d samples over 3 s:\n",SAMPLES);
    for (unsigned i=0;i<count;++i) {
        if (t[i].n) {
            uint32_t low=t[i].rip[0], high=low, most=low;
            unsigned best=0;
            for (unsigned a=0;a<t[i].n;++a) {
                unsigned same=0;
                for (unsigned b=0;b<t[i].n;++b) same+=t[i].rip[b]==t[i].rip[a];
                if (same>best) { best=same; most=t[i].rip[a]; }
                if (t[i].rip[a]<low) low=t[i].rip[a];
                if (t[i].rip[a]>high) high=t[i].rip[a];
            }
            char name[64];
            thread_name(t[i].thread,name,sizeof(name));
            fprintf(stderr,"  thread %lu '%s': %u/%d in game code, 0x%x..0x%x, most at 0x%x (%u)\n",
                    t[i].id,name,t[i].n,SAMPLES,low,high,most,best);
        }
        CloseHandle(t[i].thread);
    }
    fflush(stderr);
}
static void report(void) {
    dump_threads();
    runtime_eventflag_dump(stderr);
    runtime_report(); fflush(stdout); fflush(stderr);
    sample_guest_threads();
}
static DWORD WINAPI dump_request_thread(LPVOID path) {
    for (unsigned n=1;;Sleep(500)) {
        if (GetFileAttributesA((const char *)path)==INVALID_FILE_ATTRIBUTES) continue;
        fprintf(stderr,"DUMP %u: thread stacks on request (%" PRIu64 " frames so far):\n",n++,
                (uint64_t)runtime_hangwatch_flips);
        report();
        DeleteFileA((const char *)path);
    }
    return 0;
}
static DWORD WINAPI hang_watch_thread(LPVOID unused) {
    (void)unused;
    const char *env=getenv("UC_HANG_SECONDS");
    unsigned limit=env ? (unsigned)strtoul(env,NULL,10) : 0;
    if (limit<2 || limit>3600) limit=10;
    while (!runtime_hangwatch_flips) Sleep(1000); /* the start is not a hang */
    uint64_t last=runtime_hangwatch_flips;
    for (unsigned still=0, reports=0; reports<3; Sleep(1000)) {
        const uint64_t flips=runtime_hangwatch_flips;
        if (flips!=last) { last=flips; still=0; continue; }
        if (++still!=limit) continue;
        fprintf(stderr,"Hang: the game has not shown a new frame for %u s (frozen?); thread stacks for the report:\n",limit);
        report();
        ++reports;
    }
    return 0;
}
void runtime_hangwatch_start(void) {
    if (!watch_enabled()) return;
    const char *watch=getenv("UC_HANG_WATCH"), *file=getenv("UC_DUMP_FILE");
    if (!runtime_hangwatch_real_flip) puts("Hang watch: the game does not import sceVideoOutSubmitFlip; no frames to count");
    else if (watch && watch[0]=='1') {
        puts("Hang watch: on (UC_HANG_WATCH=1)");
        CloseHandle(CreateThread(NULL,0,hang_watch_thread,NULL,0,NULL));
    }
    if (file && file[0]) {
        printf("Hang watch: a report is written whenever %s appears\n",file);
        CloseHandle(CreateThread(NULL,0,dump_request_thread,(LPVOID)_strdup(file),0,NULL));
    }
}
#else
void runtime_hangwatch_start(void) {}
#endif
