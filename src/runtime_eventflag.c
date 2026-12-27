/* Kernel event flags (DW8: KTGL's worker hand-offs, KTGLSysUsrThEvf and the physics flags).
 * A 64-bit pattern; waiters wait for all (AND) or any (OR) of their bits and may clear them.
 * Handles are host pointers checked against a registry. Waiters are served FIFO. */
#define _GNU_SOURCE
#include "runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <errno.h>
#include <time.h>
#ifdef _WIN32
#include <windows.h>
#endif
#define ERR(n) ((int32_t)(UINT32_C(0x80020000)|(n)))
enum { ATTR_SINGLE=0x10, ATTR_MULTI=0x20,
       WAIT_AND=0x01, WAIT_OR=0x02, CLEAR_ALL=0x10, CLEAR_PAT=0x20 };
typedef struct Waiter {
    uint64_t pattern, result_bits;
    uint32_t mode;
    int32_t result;
    int done;
    unsigned long thread;   /* for runtime_eventflag_dump (hang reports) */
    uint64_t since_ms;
    pthread_cond_t event;
    struct Waiter *next;
} Waiter;
typedef struct Flag {
    uint64_t bits;
    uint32_t attr;
    unsigned active;
    int deleted;
    char name[32];
    Waiter *first;
    struct Flag *next;
} Flag;
static pthread_mutex_t lock=PTHREAD_MUTEX_INITIALIZER;
static Flag *registry;
static size_t created, deleted, sets, waits, satisfied, timed_out;
static Flag *find(Flag *handle) {
    for (Flag *f=registry;f;f=f->next) if (f==handle) return f;
    return NULL;
}
static void host_check(int e) {
    if (e) { fprintf(stderr,"STOP: event flag host error %d\n",e); exit(21); }
}
#ifdef _WIN32
#define WAIT_CLOCK CLOCK_REALTIME
#else
#define WAIT_CLOCK CLOCK_MONOTONIC
#endif
static uint64_t now_ns(void) {
    struct timespec t;
    if (clock_gettime(WAIT_CLOCK,&t)) { perror("clock_gettime"); exit(1); }
    return (uint64_t)t.tv_sec*1000000000+(uint64_t)t.tv_nsec;
}
static int matches(uint64_t bits,uint64_t pattern,uint32_t mode) {
    return (mode&WAIT_AND) ? (bits&pattern)==pattern : (bits&pattern)!=0;
}
static void consume(Flag *f,uint64_t pattern,uint32_t mode) {
    if (mode&CLEAR_ALL) f->bits=0;
    else if (mode&CLEAR_PAT) f->bits&=~pattern;
}
static int valid_mode(uint32_t mode) {
    const uint32_t wait=mode&3, clear=mode&0x30;
    return (wait==WAIT_AND || wait==WAIT_OR) && clear!=0x30 && !(mode&~UINT32_C(0x33));
}
static ABI int32_t evf_create(Flag **out,const char *name,uint32_t attr,uint64_t pattern,const void *options) {
    (void)options;
    if (!out || !name || (attr&~UINT32_C(0x33)) || (attr&0x30)==0x30) return ERR(22);
    Flag *f=calloc(1,sizeof(*f));
    if (!f) return ERR(12);
    f->bits=pattern; f->attr=attr;
    snprintf(f->name,sizeof(f->name),"%s",name);
    pthread_mutex_lock(&lock);
    f->next=registry; registry=f; ++created;
    pthread_mutex_unlock(&lock);
    *out=f;
    return 0;
}
static int32_t wait_flag(Flag *handle,uint64_t pattern,uint32_t mode,uint64_t *result_bits,uint32_t *timeout,int block) {
    if (!pattern || !valid_mode(mode)) return ERR(22);
    pthread_mutex_lock(&lock);
    Flag *f=find(handle);
    int32_t result=0;
    if (!f) result=ERR(3);
    else if (matches(f->bits,pattern,mode)) {
        if (result_bits) *result_bits=f->bits;
        consume(f,pattern,mode); ++satisfied;
    }
    else if (!block) { result=ERR(16); if (result_bits) *result_bits=f->bits; }
    else if (!(f->attr&ATTR_MULTI) && f->first) result=ERR(1); /* single-waiter flag in use */
    else if (timeout && !*timeout) { result=ERR(60); ++timed_out; if (result_bits) *result_bits=f->bits; }
    else {
        Waiter w={.pattern=pattern,.mode=mode};
#ifdef _WIN32
        w.thread=GetCurrentThreadId(); w.since_ms=GetTickCount64();
#endif
        pthread_condattr_t attr;
        host_check(pthread_condattr_init(&attr));
        host_check(pthread_condattr_setclock(&attr,WAIT_CLOCK));
        host_check(pthread_cond_init(&w.event,&attr));
        host_check(pthread_condattr_destroy(&attr));
        Waiter **tail=&f->first;
        while (*tail) tail=&(*tail)->next;
        *tail=&w; ++f->active; ++waits;
        uint64_t deadline=timeout ? now_ns()+(uint64_t)*timeout*1000 : 0;
        struct timespec end={.tv_sec=(time_t)(deadline/1000000000),.tv_nsec=(long)(deadline%1000000000)};
        while (!w.done) {
            int e=timeout ? pthread_cond_timedwait(&w.event,&lock,&end) : pthread_cond_wait(&w.event,&lock);
            if (e==ETIMEDOUT && !w.done) {
                Waiter **p=&f->first;
                while (*p!=&w) p=&(*p)->next;
                *p=w.next; w.result=ERR(60); w.result_bits=f->bits; w.done=1; ++timed_out;
            } else if (e!=ETIMEDOUT) host_check(e);
        }
        result=w.result;
        if (result_bits) *result_bits=w.result_bits;
        if (timeout) {
            uint64_t now=now_ns();
            *timeout=result ? 0 : (uint32_t)(now>=deadline ? 0 : (deadline-now)/1000);
        }
        host_check(pthread_cond_destroy(&w.event));
        if (!--f->active && f->deleted) free(f);
    }
    pthread_mutex_unlock(&lock);
    return result;
}
static ABI int32_t evf_wait(Flag *f,uint64_t pattern,uint32_t mode,uint64_t *result_bits,uint32_t *timeout) {
    return wait_flag(f,pattern,mode,result_bits,timeout,1);
}
static ABI int32_t evf_poll(Flag *f,uint64_t pattern,uint32_t mode,uint64_t *result_bits) {
    return wait_flag(f,pattern,mode,result_bits,NULL,0);
}
/* Wakes waiters in FIFO order; each satisfied waiter's clear mode applies before the next is
 * checked, as on the PS4 kernel. */
static void release(Flag *f) {
    Waiter **p=&f->first;
    while (*p) {
        Waiter *w=*p;
        if (!matches(f->bits,w->pattern,w->mode)) { p=&w->next; continue; }
        w->result_bits=f->bits; w->result=0; w->done=1; ++satisfied;
        consume(f,w->pattern,w->mode);
        *p=w->next;
        host_check(pthread_cond_signal(&w->event));
    }
}
static ABI int32_t evf_set(Flag *handle,uint64_t pattern) {
    pthread_mutex_lock(&lock);
    Flag *f=find(handle);
    int32_t result=0;
    if (!f) result=ERR(3);
    else { f->bits|=pattern; ++sets; release(f); }
    pthread_mutex_unlock(&lock);
    return result;
}
/* ucport: after dw8xl-pc-port c4b74c7 (runtime_extra.c). Sets bits only when a thread is queued
 * on the flag, none of them is set and *nonzero (when given) is not 0: wakes a sleeping worker
 * the game forgot to wake (runtime_jobqueue.c), never one that is busy. One lock covers the
 * checks and the set. Returns 1 when it woke one; 0 nobody waits; 2 the bits are already set;
 * 3 *nonzero is 0; -1 not a live flag. */
int runtime_eventflag_set_if_waited(void *handle,uint64_t bits,const uint32_t *nonzero) {
    pthread_mutex_lock(&lock);
    Flag *f=find(handle);
    int state=-1;
    if (f) {
        state=!f->first ? 0 : (f->bits&bits) ? 2 : (nonzero && !*(const volatile uint32_t *)nonzero) ? 3 : 1;
        if (state==1) { f->bits|=bits; ++sets; release(f); }
    }
    pthread_mutex_unlock(&lock);
    return state;
}
/* The flag's name, for the log ("?" when it is not a live flag). The text is copied. */
const char *runtime_eventflag_name(void *handle) {
    static _Thread_local char name[32];
    pthread_mutex_lock(&lock);
    Flag *f=find(handle);
    snprintf(name,sizeof(name),"%s",f ? f->name : "?");
    pthread_mutex_unlock(&lock);
    return name;
}
static ABI int32_t evf_clear(Flag *handle,uint64_t pattern) {
    pthread_mutex_lock(&lock);
    Flag *f=find(handle);
    int32_t result=0;
    if (!f) result=ERR(3);
    else f->bits&=pattern; /* the pattern names the bits to keep */
    pthread_mutex_unlock(&lock);
    return result;
}
static int32_t wake_all(Flag *f,int32_t result) {
    int32_t count=0;
    while (f->first) {
        Waiter *w=f->first; f->first=w->next;
        w->result=result; w->result_bits=f->bits; w->done=1; ++count;
        host_check(pthread_cond_signal(&w->event));
    }
    return count;
}
static ABI int32_t evf_cancel(Flag *handle,uint64_t pattern,int32_t *waiters) {
    pthread_mutex_lock(&lock);
    Flag *f=find(handle);
    int32_t result=0;
    if (!f) result=ERR(3);
    else {
        f->bits=pattern;
        int32_t n=wake_all(f,ERR(85));
        if (waiters) *waiters=n;
    }
    pthread_mutex_unlock(&lock);
    return result;
}
static ABI int32_t evf_delete(Flag *handle) {
    pthread_mutex_lock(&lock);
    Flag **p=&registry;
    while (*p && *p!=handle) p=&(*p)->next;
    if (!*p) { pthread_mutex_unlock(&lock); return ERR(3); }
    Flag *f=*p; *p=f->next; f->deleted=1; ++deleted;
    wake_all(f,ERR(13));
    if (!f->active) free(f);
    pthread_mutex_unlock(&lock);
    return 0;
}
uintptr_t runtime_eventflag_resolve(const char *name) {
    if (!strcmp(name,"BpFoboUJoZU#p#J")) return (uintptr_t)evf_create;
    if (!strcmp(name,"8mql9OcQnd4#p#J")) return (uintptr_t)evf_delete;
    if (!strcmp(name,"IOnSvHzqu6A#p#J")) return (uintptr_t)evf_set;
    if (!strcmp(name,"7uhBFWRAS60#p#J")) return (uintptr_t)evf_clear;
    if (!strcmp(name,"JTvBflhYazQ#p#J")) return (uintptr_t)evf_wait;
    if (!strcmp(name,"9lvj5DjHZiA#p#J")) return (uintptr_t)evf_poll;
    if (!strcmp(name,"PZku4ZrXJqg#p#J")) return (uintptr_t)evf_cancel;
    return 0;
}
/* ucport: after dw8xl-pc-port 8f854dd (runtime_extra.c runtime_eventflag_dump). Who waits on which
 * flag right now, for hang reports (runtime_hangwatch.c). */
void runtime_eventflag_dump(FILE *out) {
    uint64_t now=0;
#ifdef _WIN32
    now=GetTickCount64();
#endif
    fprintf(out,"Event flag waiters:\n");
    pthread_mutex_lock(&lock);
    for (const Flag *f=registry;f;f=f->next)
        for (const Waiter *w=f->first;w;w=w->next)
            fprintf(out,"  thread %lu waits %llu ms on '%s' (%p attr 0x%x) for 0x%llx mode 0x%x; bits now 0x%llx, waiters %u\n",
                    w->thread,(unsigned long long)(now-w->since_ms),f->name,(const void *)f,f->attr,
                    (unsigned long long)w->pattern,w->mode,(unsigned long long)f->bits,f->active);
    pthread_mutex_unlock(&lock);
    fflush(out);
}
void runtime_eventflag_report(void) {
    pthread_mutex_lock(&lock);
    printf("Runtime: event flags created=%zu, deleted=%zu, sets=%zu, blocking waits=%zu, satisfied=%zu, timeouts=%zu\n",
           created,deleted,sets,waits,satisfied,timed_out);
    pthread_mutex_unlock(&lock);
}
