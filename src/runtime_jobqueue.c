/* ucport: from dw8xl-pc-port c4b74c7 and daa76bf (src/runtime_thread.c, GitHub #34 / #40; that file
 * carries no licence header, the project is under the GNU GPL v2 like this one), adapted:
 * the places are those of CUSA00365 1.00, found by structure in our eboot, and the wake is decided
 * under the event flag lock (runtime_eventflag_set_if_waited).
 *
 * The KTGLSysUsrTh job queues are double buffered. Each frame the main thread (0xaba430) yields
 * until the worker has emptied the current buffer, swaps buffers and wakes the worker only if the
 * new one already holds jobs. A job added after that check sits in a buffer nobody woke the worker
 * for, and the next frame the main thread yields forever while the worker sleeps (a freeze on
 * loading screens). When the main thread has yielded there for a second on the same non-empty
 * buffer and the worker sleeps on its flag, it is woken here, as the swap would have done. When
 * the worker thread has ended instead (its loop returns when it is woken with nothing to do), the
 * buffer's jobs run on the waiting thread, as the worker loop runs them.
 *
 * runtime_jobqueue_yield_entry stands in for scePthreadYield: it passes the queue (r14), the count
 * the caller waits on (rbx) and the return address; every other caller only pays for the compare.
 * The code is matched on its bytes, so another eboot leaves the rescue idle. UC_JOB_RESCUE=1 arms it (opt-in until tested); otherwise
 * the plain scePthreadYield.
 *
 * Layout (tools/disasm.py, CUSA00365 1.00):
 *   queue:   +0x18 buffers, +0x28 writers busy, +0x30 the buffer being filled
 *   buffers: +4 index of the buffer the worker runs, +8 worker object,
 *            +0x10+i*0x18 first job, +0x1c+i*0x18, +0x20+i*0x18 job count (i = 0, 1)
 *   worker (made by 0xc437f0): +0 vtable, +8 references, +0x10 thread, +0x18 event flag
 *            ("KTGLSysUsrThEvf"), +0x20 loop, +0x28 the loop's argument (the queue)
 * The time is wall-clock: it does not depend on the frame rate (60 or 120 FPS patches). */
#define _GNU_SOURCE
#include "runtime.h"
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sched.h>
#include <time.h>

typedef struct { uint64_t vtable; int32_t references, pad; void *thread, *flag; uint64_t loop; const unsigned char *queue; } JobWorker;
/* The code's places: the return addresses of the two wait loops (the per-frame swap 0xaba430 and
 * the flush before a queue is destroyed 0xaba350; the reference port hooks the first only), the
 * worker's vtable, its loop and the per-job function. In the reference port's eboots (CUSA00159)
 * these are 1.04 {0xabd5b5, 0x119a9e0, 0xabc8c0, 0xabcaa0} and 1.00 {0xa9d9b5, 0x1174240, 0xa9ccc0,
 * 0xa9cea0}: ours are 0x3150 below their 1.04 code. */
typedef struct { uintptr_t wait_return[2], vtable, loop, run; } JobQueueCode;
static const JobQueueCode job_code={{0xaba465,0xaba395},0x118d900,0xab9770,0xab9950};
static const unsigned char wait_loop[5]={0x83,0x3b,0x00,0x75,0xf6};  /* cmpl $0,(%rbx); jne <yield> */
typedef ABI const void *(*JobRun)(const unsigned char *queue, const void *job);

static int rescue_ms(void) {
    static int value=-1;
    if (value<0) {
        const char *env=getenv("UC_JOB_RESCUE_MS");
        const long ms=env ? strtol(env,NULL,10) : 0;
        value=ms>=50 && ms<=60000 ? (int)ms : 1000;
    }
    return value;
}
/* Whether the image holds the code this file knows (checked once, before the game runs). */
static int code_known(const unsigned char *image) {
    /* The worker loop's first bytes and its first call of the per-job function; that function's
     * entry (push rbp; mov rbp,rsp; push r15, r14, r13, r12, rbx; sub rsp,0x1948). */
    static const unsigned char loop_entry[17]={0x55,0x48,0x89,0xe5,0x41,0x57,0x41,0x56,0x41,0x55,0x41,0x54,0x53,
                                               0x48,0x83,0xec,0x28};
    static const unsigned char run_entry[20]={0x55,0x48,0x89,0xe5,0x41,0x57,0x41,0x56,0x41,0x55,0x41,0x54,0x53,
                                              0x48,0x81,0xec,0x48,0x19,0x00,0x00};
    const unsigned char *call=image+job_code.loop+0xc6; /* 0xab9836: call 0xab9950 */
    int32_t rel;
    memcpy(&rel,call+1,4);
    return !memcmp(image+job_code.wait_return[0],wait_loop,5) && !memcmp(image+job_code.wait_return[1],wait_loop,5) &&
           !memcmp(image+job_code.loop,loop_entry,sizeof(loop_entry)) && !memcmp(image+job_code.run,run_entry,sizeof(run_entry)) &&
           call[0]==0xe8 && call+5+rel==image+job_code.run;
}
/* Queues whose worker was seen ended: later waits on them check it at once, not after a second. */
static const unsigned char *orphan_queues[32];
static int job_queue_orphaned(const unsigned char *queue) {
    for (size_t i=0;i<sizeof(orphan_queues)/sizeof(*orphan_queues);++i)
        if (__atomic_load_n(&orphan_queues[i],__ATOMIC_RELAXED)==queue) return 1;
    return 0;
}
/* Runs a queue's pending jobs on this thread as the worker loop 0xab9770 would, then clears it
 * as the loop does (0xab97b0: +0x1c, mfence, the count). */
static void job_queue_run(const unsigned char *image, const unsigned char *queue, const unsigned char *buffers, uint32_t index) {
    static volatile long rescued;
    uint32_t *count=(uint32_t *)(buffers+0x20+index*0x18);
    const uint32_t jobs=*count;
    const void *job=*(const void *const *)(buffers+0x10+index*0x18);
    const JobRun run=(JobRun)(uintptr_t)(image+job_code.run);
    for (uint32_t i=0;i<jobs;++i) job=run(queue,job);
    *(volatile uint32_t *)(buffers+0x1c+index*0x18)=0;
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    *(volatile uint32_t *)count=0;
    if (!job_queue_orphaned(queue))
        for (size_t i=0;i<sizeof(orphan_queues)/sizeof(*orphan_queues);++i) {
            const unsigned char *none=NULL;
            if (__atomic_compare_exchange_n(&orphan_queues[i],&none,queue,0,__ATOMIC_RELAXED,__ATOMIC_RELAXED)) break;
        }
    if (__atomic_fetch_add(&rescued,1,__ATOMIC_RELAXED)<8)
        printf("Runtime: job queue %p: its worker thread had ended; %u jobs run on the waiting thread (job-queue rescue)\n",
               (const void *)queue,jobs);
}
static void job_queue_spin(const unsigned char *image, const unsigned char *queue, const uint32_t *count) {
    static _Thread_local const uint32_t *spin_count;
    static _Thread_local struct timespec spin_since, spin_last;
    static _Thread_local unsigned spin_periods;
    static volatile long reported;
    const unsigned char *buffers=*(const unsigned char *const *)(queue+0x18);
    uint32_t index=*(const volatile uint32_t *)(buffers+4);
    if (index>1 || count!=(const uint32_t *)(buffers+0x20+index*0x18) || !*(const volatile uint32_t *)count) {
        spin_count=NULL;
        return;
    }
    const JobWorker *worker=*(const JobWorker *const *)(buffers+8);
    /* Only this queue's own worker is woken: a stale pointer could name another queue's, which
     * woken with nothing to do would end. */
    const int ours=worker && worker->vtable==(uint64_t)(uintptr_t)(image+job_code.vtable) && worker->queue==queue;
    const int runnable=ours && worker->loop==(uint64_t)(uintptr_t)(image+job_code.loop);
    /* Once a queue's worker is seen ended (after a full wait), later waits on it check at once. */
    if (runnable && job_queue_orphaned(queue) && runtime_thread_finished(worker->thread)) {
        job_queue_run(image,queue,buffers,index); spin_count=NULL; return;
    }
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC,&now);
    /* One wait: yields on the same count that follow each other. The loop is left without a last
     * call here when the count reaches 0, so a gap between calls starts a new wait. */
    const long long gap=(long long)(now.tv_sec-spin_last.tv_sec)*1000+(now.tv_nsec-spin_last.tv_nsec)/1000000;
    spin_last=now;
    if (spin_count!=count || gap>100) { spin_count=count; spin_since=now; spin_periods=0; return; }
    const long long waited=(long long)(now.tv_sec-spin_since.tv_sec)*1000+(now.tv_nsec-spin_since.tv_nsec)/1000000;
    if (waited<rescue_ms()) return;
    spin_since=now;
    ++spin_periods;
    if (runnable && runtime_thread_finished(worker->thread)) { job_queue_run(image,queue,buffers,index); spin_count=NULL; return; }
    /* The flag is set only while the worker is queued on it, its bit is clear and the count is
     * still not zero, all seen under the flag's lock: a worker that sleeps cannot be emptying
     * the buffer, so it wakes to jobs (woken with none it would end). */
    const int state=ours ? runtime_eventflag_set_if_waited(worker->flag,1,count) : -2;
    /* The first period of every wait, then every tenth of a long one. */
    if ((spin_periods==1 || spin_periods%10==0) && __atomic_fetch_add(&reported,1,__ATOMIC_RELAXED)<60)
        printf("Runtime: job queue %p: waited %u x %d ms for %u jobs (other buffer %u, busy %u); "
               "worker %p flag %p '%s': %s (job-queue rescue)\n",
               (const void *)queue,spin_periods,rescue_ms(),*count,*(const uint32_t *)(buffers+0x20+(index^1)*0x18),
               *(const uint32_t *)(queue+0x28),(const void *)worker,ours ? worker->flag : NULL,
               state>=0 ? runtime_eventflag_name(worker->flag) : "?",
               state==1 ? "it was asleep, woke it" : state==2 ? "already set, the worker is about to run"
               : state==0 ? "nobody waits on it, the worker is running a job"
               : state==3 ? "the buffer emptied meanwhile"
               : state==-1 ? "not a live event flag" : "the worker object is not this queue's");
}
ABI int32_t runtime_jobqueue_yield(const unsigned char *queue, const uint32_t *count, uintptr_t ret) {
    const unsigned char *image=runtime_image_base();
    const uintptr_t offset=ret-(uintptr_t)image;
    if (image && (offset==job_code.wait_return[0] || offset==job_code.wait_return[1]) && !memcmp((const void *)ret,wait_loop,5))
        job_queue_spin(image,queue,count);
    sched_yield();
    return 0;
}
ABI int32_t runtime_jobqueue_yield_entry(void);
__asm__(".text\n.globl runtime_jobqueue_yield_entry\nruntime_jobqueue_yield_entry:\n"
        " mov %r14,%rdi\n mov %rbx,%rsi\n mov (%rsp),%rdx\n jmp runtime_jobqueue_yield\n");
/* The function scePthreadYield resolves to, or 0 for the plain one (UC_JOB_RESCUE=0, or an image
 * that does not hold this code). Called while the loader binds the imports. */
uintptr_t runtime_jobqueue_yield_hook(void) {
    static int state=-1;
    if (state<0) {
        const char *env=getenv("UC_JOB_RESCUE");
        const unsigned char *image=runtime_image_base();
        /* ucport: opt-in until tested in game (UC_JOB_RESCUE=1). */
        if (!env || env[0]!='1') { state=0; }
        else if (!image || runtime_image_size()<job_code.vtable+8 || !code_known(image)) {
            state=0; puts("Runtime: job-queue rescue idle: this eboot's job queue code is not the known one");
        } else {
            state=1;
            printf("Runtime: job-queue rescue armed (wait loops at 0x%" PRIxPTR " and 0x%" PRIxPTR ", after %d ms)\n",
                   job_code.wait_return[0],job_code.wait_return[1],rescue_ms());
        }
    }
    return state ? (uintptr_t)runtime_jobqueue_yield_entry : 0;
}
