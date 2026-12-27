/* Offline test of the job-queue rescue (src/runtime_jobqueue.c) with the real event flags
 * (src/runtime_eventflag.c). No game code runs: the converted image is only read for its bytes
 * (the code signatures must match the real eboot), and the per-job function is replaced in the
 * test's copy by a stub. The queue, its buffers and the worker object are built by hand as the
 * game lays them out.
 * Usage: jobqueue-test <boot-linked.bin>     (exit status 0 when every check passed) */
#define _GNU_SOURCE
#include "runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <windows.h>

static unsigned char *image;
static uint64_t image_size;
void *runtime_image_base(void) { return image; }
uint64_t runtime_image_size(void) { return image_size; }
static void *finished_thread;
int runtime_thread_finished(void *handle) { return handle && handle==finished_thread; }

ABI int32_t runtime_jobqueue_yield(const unsigned char *queue, const uint32_t *count, uintptr_t ret);
typedef ABI int32_t (*Create)(void **out,const char *name,uint32_t attr,uint64_t pattern,const void *options);
typedef ABI int32_t (*Wait)(void *flag,uint64_t pattern,uint32_t mode,uint64_t *result,uint32_t *timeout);
typedef ABI int32_t (*Poll)(void *flag,uint64_t pattern,uint32_t mode,uint64_t *result);
typedef ABI int32_t (*Set)(void *flag,uint64_t pattern);
static Create evf_create; static Wait evf_wait; static Poll evf_poll; static Set evf_set;

enum { WAIT_RETURN=0xaba465, FLUSH_RETURN=0xaba395, VTABLE=0x118d900, LOOP=0xab9770, RUN=0xab9950 };
typedef struct { uint64_t vtable; int32_t references, pad; void *thread, *flag; uint64_t loop; const unsigned char *queue; } JobWorker;
static struct { unsigned char queue[0x40]; unsigned char buffers[0x40]; JobWorker worker; } q;
static uint32_t *count_of(unsigned index) { return (uint32_t *)(q.buffers+0x20+index*0x18); }

static int failures;
static void check(int ok,const char *what) { printf("%s: %s\n",ok ? "ok  " : "FAIL",what); failures+=!ok; }

static volatile long wakes;
static void *sleeper(void *flag) {
    /* As the worker loop: wait for bit 1, all bits cleared on wake (mode 0x11), no timeout. */
    uint64_t bits=0;
    if (!evf_wait(flag,1,0x11,&bits,NULL)) InterlockedIncrement(&wakes);
    return NULL;
}
static void spin(uintptr_t ret,unsigned ms) {
    const ULONGLONG end=GetTickCount64()+ms;
    while (GetTickCount64()<end) runtime_jobqueue_yield(q.queue,count_of(*(uint32_t *)(q.buffers+4)),(uintptr_t)image+ret);
}
static void setup(void *flag,unsigned index,uint32_t jobs) {
    memset(&q,0,sizeof(q));
    *(const unsigned char **)(q.queue+0x18)=q.buffers;
    *(uint32_t *)(q.buffers+4)=index;
    *(JobWorker **)(q.buffers+8)=&q.worker;
    *(const void **)(q.buffers+0x10+index*0x18)=(const void *)(uintptr_t)0x1000; /* first job */
    *count_of(index)=jobs;
    q.worker=(JobWorker){.vtable=(uint64_t)(uintptr_t)(image+VTABLE),.references=1,.thread=(void *)&q,.flag=flag,
                         .loop=(uint64_t)(uintptr_t)(image+LOOP),.queue=q.queue};
}
int main(int argc,char **argv) {
    if (argc<2) { fprintf(stderr,"Usage: %s <boot-linked.bin>\n",argv[0]); return 2; }
    FILE *f=fopen(argv[1],"rb");
    if (!f) { perror(argv[1]); return 2; }
    /* BBPROBE5 as src/probe.c reads it: the image is the end of the file. */
    uint64_t header[7];
    if (fread(header,8,7,f)!=7 || memcmp(header,"BBPROBE5",8)) { fputs("expected a BBPROBE5 boot file\n",stderr); return 2; }
    image_size=header[1];
    image=VirtualAlloc(NULL,image_size,MEM_RESERVE|MEM_COMMIT,PAGE_EXECUTE_READWRITE);
    fseek(f,-(long)image_size,SEEK_END);
    if (!image || fread(image,1,image_size,f)!=image_size) { fputs("cannot read the image\n",stderr); return 2; }
    fclose(f);
    setvbuf(stdout,NULL,_IONBF,0);
    _putenv("UC_JOB_RESCUE=1"); /* opt-in */
    _putenv("UC_JOB_RESCUE_MS=200");

    evf_create=(Create)runtime_eventflag_resolve("BpFoboUJoZU#p#J"); evf_wait=(Wait)runtime_eventflag_resolve("JTvBflhYazQ#p#J");
    evf_poll=(Poll)runtime_eventflag_resolve("9lvj5DjHZiA#p#J"); evf_set=(Set)runtime_eventflag_resolve("IOnSvHzqu6A#p#J");

    /* 1. The real image holds the known code: the hook arms. */
    check(runtime_jobqueue_yield_hook()!=0,"the eboot's job queue code is recognized (signatures at 0xaba465, 0xaba395, 0xab9770, 0xab9950)");

    /* From here the per-job function is a stub in this copy: mov rax,rsi; add rax,0x10; incl counter(%rip); ret */
    static const unsigned char stub[]={0x48,0x89,0xf0,0x48,0x83,0xc0,0x10,0xff,0x05,0x01,0x00,0x00,0x00,0xc3, 0,0,0,0};
    memcpy(image+RUN,stub,sizeof(stub));
    volatile uint32_t *ran=(volatile uint32_t *)(image+RUN+14);

    void *flag=NULL;
    evf_create(&flag,"KTGLSysUsrThEvf",1,0,NULL);
    pthread_t worker;

    /* 2. The bug's state: jobs in the current buffer, the worker asleep on its flag. */
    setup(flag,1,5); wakes=0;
    pthread_create(&worker,NULL,sleeper,flag);
    Sleep(100); /* the sleeper is queued */
    spin(WAIT_RETURN,100);
    check(wakes==0,"no wake before the wait has lasted the rescue time (100 of 200 ms)");
    spin(WAIT_RETURN,250);
    pthread_join(worker,NULL);
    check(wakes==1,"a sleeping worker with jobs pending is woken after the rescue time");
    uint64_t bits=0;
    check(evf_poll(flag,1,0x01,&bits)!=0,"the flag is clear again after the woken wait (set once, consumed)");

    /* 3. Same through the flush function's wait loop. */
    setup(flag,0,3); wakes=0;
    pthread_create(&worker,NULL,sleeper,flag);
    Sleep(100);
    spin(FLUSH_RETURN,450);
    pthread_join(worker,NULL);
    check(wakes==1,"the flush wait loop (0xaba395) rescues the same way");

    /* 4. An empty buffer: never woken (a worker woken with nothing to do ends). */
    setup(flag,1,0); wakes=0;
    pthread_create(&worker,NULL,sleeper,flag);
    Sleep(100);
    spin(WAIT_RETURN,500);
    check(wakes==0 && evf_poll(flag,1,0x01,&bits)!=0,"an empty buffer: the sleeping worker is left asleep, flag untouched");
    /* 5. Another caller of scePthreadYield with the same registers: nothing. */
    *count_of(1)=4;
    { const ULONGLONG end=GetTickCount64()+500;
      while (GetTickCount64()<end) runtime_jobqueue_yield(q.queue,count_of(1),(uintptr_t)image+0xaba3a5); }
    check(wakes==0,"another yield call site (0xaba3a5) with a pending buffer: nothing happens");
    /* 6. A worker object that is not this queue's: nothing. */
    q.worker.queue=q.buffers;
    spin(WAIT_RETURN,500);
    check(wakes==0,"a worker object of another queue is not woken");
    q.worker.queue=q.queue;
    evf_set(flag,1); pthread_join(worker,NULL); /* let the sleeper go */

    /* 7. A busy worker (nobody queued on the flag): the flag is not set. */
    setup(flag,1,7);
    Sleep(150); /* a new wait */
    spin(WAIT_RETURN,500);
    check(evf_poll(flag,1,0x01,&bits)!=0,"a busy worker (not waiting): the flag is not set behind its back");

    /* 7b. A wait that ended long ago does not count towards the next one on the same buffer. */
    Sleep(400);
    setup(flag,1,5); wakes=0;
    pthread_create(&worker,NULL,sleeper,flag);
    Sleep(100);
    spin(WAIT_RETURN,100);
    check(wakes==0,"a new wait on the same buffer starts its own time (no wake after 100 ms)");
    spin(WAIT_RETURN,250);
    pthread_join(worker,NULL);
    check(wakes==1,"and is rescued after the rescue time");
    /* 8. The worker thread has ended: the jobs run on the waiting thread, the count is cleared. */
    Sleep(150);
    setup(flag,1,6); *ran=0; finished_thread=&q;
    *(uint32_t *)(q.buffers+0x1c+0x18)=6;
    spin(WAIT_RETURN,100);
    check(*ran==0,"an ended worker: nothing before the rescue time");
    spin(WAIT_RETURN,300);
    check(*ran==6 && *count_of(1)==0 && *(uint32_t *)(q.buffers+0x1c+0x18)==0,"an ended worker: its 6 jobs ran here and the buffer is cleared");
    /* 9. Next time for that queue at once (it is known to be orphaned). */
    *count_of(1)=2; *ran=0;
    runtime_jobqueue_yield(q.queue,count_of(1),(uintptr_t)image+WAIT_RETURN);
    check(*ran==2 && *count_of(1)==0,"the same queue later: its jobs run at the first yield");
    /* 10. A live worker again (a new thread for the queue): back to waiting. */
    finished_thread=NULL; *count_of(1)=2; *ran=0;
    spin(WAIT_RETURN,100);
    check(*ran==0 && *count_of(1)==2,"an orphaned queue whose worker lives again is left to it");

    printf("%s\n",failures ? "FAILED" : "All checks passed");
    return failures!=0;
}
