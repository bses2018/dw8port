/* libSceUlt user-level threads, as Dynasty Warriors 8 uses them: one "OneShotRuntime" (32
 * ulthreads, 3 worker threads) runs KTGL's collision jobs. DW8 imports no Ult yield, wait or
 * synchronization calls, so an ulthread always runs its entry to the end once started: a pool of
 * guest worker threads taking ulthreads in FIFO order gives the same behaviour, including the
 * mutual exclusion of a one-worker runtime. Ulthread stacks/contexts from the guest are unused.
 * The runtime and ulthread objects are guest memory; their first 8 bytes hold the host object. */
#define _GNU_SOURCE
#include "runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
enum { ULT_ERROR_NULL=(int32_t)0x80810001, ULT_ERROR_INVALID=(int32_t)0x80810004,
       ULT_ERROR_STATE=(int32_t)0x80810006, ULT_ERROR_BUSY=(int32_t)0x80810007,
       ULT_ERROR_AGAIN=(int32_t)0x80810008 };
enum { MAX_WORKERS=16, WORKER_STACK=1024*1024 };
#define RUNTIME_MAGIC UINT64_C(0x52544c55636e7572) /* "runcULTR" */
#define JOB_MAGIC UINT64_C(0x424f4a55636e7572)     /* "runcUJOB" */
typedef int32_t (ABI *UltEntry)(uint64_t);
typedef struct Job {
    uint64_t magic;
    UltEntry entry;
    uint64_t argument;
    int32_t status;
    int done;
    struct Runtime *runtime;
    struct Job *next;
    char name[32];
} Job;
typedef struct Runtime {
    uint64_t magic;
    pthread_mutex_t lock;
    pthread_cond_t work, finished;
    Job *head, *tail;
    void *workers[MAX_WORKERS];
    uint32_t worker_count, max_ulthreads, live;
    int stopping;
    char name[32];
} Runtime;
static size_t runtimes_created, ulthreads_created, ulthreads_run, joins;
static pthread_mutex_t stats_lock=PTHREAD_MUTEX_INITIALIZER;

static Runtime *runtime_of(void *object) {
    if (!object) return NULL;
    Runtime *r; memcpy(&r,object,sizeof(r));
    return r && r->magic==RUNTIME_MAGIC ? r : NULL;
}
static Job *job_of(void *object) {
    if (!object) return NULL;
    Job *j; memcpy(&j,object,sizeof(j));
    return j && j->magic==JOB_MAGIC ? j : NULL;
}

static ABI void *worker(void *argument) {
    Runtime *r=argument;
    pthread_mutex_lock(&r->lock);
    for (;;) {
        while (!r->head && !r->stopping) pthread_cond_wait(&r->work,&r->lock);
        if (!r->head) break; /* stopping, queue drained */
        Job *j=r->head;
        r->head=j->next;
        if (!r->head) r->tail=NULL;
        pthread_mutex_unlock(&r->lock);
        const int32_t status=j->entry(j->argument);
        pthread_mutex_lock(&r->lock);
        j->status=status; j->done=1;
        pthread_cond_broadcast(&r->finished);
        pthread_mutex_lock(&stats_lock); ++ulthreads_run; pthread_mutex_unlock(&stats_lock);
    }
    pthread_mutex_unlock(&r->lock);
    return NULL;
}

static ABI int32_t ult_initialize(void) { return 0; }
static ABI int32_t ult_finalize(void) { return 0; }
/* Guest-side defaults; the game sets stack size, CPU mask and priority itself, which the host
 * workers do not use. */
static ABI int32_t ult_runtime_opt_init(void *param,uint32_t sdk) {
    (void)sdk;
    return param ? 0 : ULT_ERROR_NULL;
}
static ABI uint64_t ult_runtime_work_area_size(uint32_t max_ulthreads,uint32_t workers) {
    return 4096+256*(uint64_t)max_ulthreads+256*(uint64_t)workers;
}
static ABI int32_t ult_runtime_create(void *object,const char *name,uint32_t max_ulthreads,uint32_t workers,
                                      void *work_area,const void *param,uint32_t sdk) {
    (void)work_area; (void)param; (void)sdk;
    if (!object) return ULT_ERROR_NULL;
    if (!workers || workers>MAX_WORKERS || !max_ulthreads) return ULT_ERROR_INVALID;
    Runtime *r=calloc(1,sizeof(*r));
    if (!r) return ULT_ERROR_AGAIN;
    r->magic=RUNTIME_MAGIC; r->max_ulthreads=max_ulthreads;
    snprintf(r->name,sizeof(r->name),"%s",name ? name : "ult");
    pthread_mutex_init(&r->lock,NULL);
    pthread_cond_init(&r->work,NULL);
    pthread_cond_init(&r->finished,NULL);
    for (uint32_t i=0;i<workers;++i) {
        char thread_name[48];
        snprintf(thread_name,sizeof(thread_name),"%s.%u",r->name,i);
        if (runtime_thread_spawn(&r->workers[i],worker,r,WORKER_STACK,thread_name)) {
            fprintf(stderr,"Runtime: Ult runtime %s: worker %u not started\n",r->name,i);
            break;
        }
        r->worker_count=i+1;
    }
    if (!r->worker_count) { free(r); return ULT_ERROR_AGAIN; }
    memcpy(object,&r,sizeof(r));
    pthread_mutex_lock(&stats_lock); ++runtimes_created; pthread_mutex_unlock(&stats_lock);
    printf("Runtime: Ult runtime \"%s\": %u ulthreads, %u workers\n",r->name,max_ulthreads,r->worker_count);
    return 0;
}
static ABI int32_t ult_runtime_destroy(void *object) {
    Runtime *r=runtime_of(object);
    if (!r) return ULT_ERROR_INVALID;
    pthread_mutex_lock(&r->lock);
    if (r->live) { pthread_mutex_unlock(&r->lock); return ULT_ERROR_BUSY; }
    r->stopping=1;
    pthread_cond_broadcast(&r->work);
    pthread_mutex_unlock(&r->lock);
    for (uint32_t i=0;i<r->worker_count;++i) runtime_thread_join_spawned(r->workers[i],NULL);
    pthread_cond_destroy(&r->work); pthread_cond_destroy(&r->finished);
    pthread_mutex_destroy(&r->lock);
    r->magic=0;
    free(r);
    memset(object,0,sizeof(r));
    return 0;
}
static ABI int32_t ult_create(void *object,const char *name,UltEntry entry,uint64_t argument,
                              void *context,uint64_t context_size,void *runtime,const void *param,uint32_t sdk) {
    (void)context; (void)context_size; (void)param; (void)sdk;
    Runtime *r=runtime_of(runtime);
    if (!object || !entry) return ULT_ERROR_NULL;
    if (!r) return ULT_ERROR_INVALID;
    Job *j=calloc(1,sizeof(*j));
    if (!j) return ULT_ERROR_AGAIN;
    j->magic=JOB_MAGIC; j->entry=entry; j->argument=argument; j->runtime=r;
    snprintf(j->name,sizeof(j->name),"%s",name ? name : "");
    pthread_mutex_lock(&r->lock);
    if (r->live>=r->max_ulthreads) { pthread_mutex_unlock(&r->lock); free(j); return ULT_ERROR_AGAIN; }
    ++r->live;
    if (r->tail) r->tail->next=j; else r->head=j;
    r->tail=j;
    memcpy(object,&j,sizeof(j));
    pthread_cond_signal(&r->work);
    pthread_mutex_unlock(&r->lock);
    pthread_mutex_lock(&stats_lock); ++ulthreads_created; pthread_mutex_unlock(&stats_lock);
    return 0;
}
static int32_t join(void *object,int32_t *status,int block) {
    Job *j=job_of(object);
    if (!j) return object ? ULT_ERROR_STATE : ULT_ERROR_NULL;
    Runtime *r=j->runtime;
    pthread_mutex_lock(&r->lock);
    if (!j->done && !block) { pthread_mutex_unlock(&r->lock); return ULT_ERROR_BUSY; }
    while (!j->done) pthread_cond_wait(&r->finished,&r->lock);
    if (status) *status=j->status;
    --r->live;
    pthread_mutex_unlock(&r->lock);
    j->magic=0;
    free(j);
    memset(object,0,sizeof(j));
    pthread_mutex_lock(&stats_lock); ++joins; pthread_mutex_unlock(&stats_lock);
    return 0;
}
static ABI int32_t ult_join(void *object,int32_t *status) { return join(object,status,1); }
static ABI int32_t ult_try_join(void *object,int32_t *status) { return join(object,status,0); }

static const RuntimeExport exports[]={
    {"sceUltInitialize",ult_initialize}, {"sceUltFinalize",ult_finalize},
    {"_sceUltUlthreadRuntimeOptParamInitialize",ult_runtime_opt_init},
    {"sceUltUlthreadRuntimeGetWorkAreaSize",ult_runtime_work_area_size},
    {"_sceUltUlthreadRuntimeCreate",ult_runtime_create}, {"sceUltUlthreadRuntimeDestroy",ult_runtime_destroy},
    {"_sceUltUlthreadCreate",ult_create}, {"sceUltUlthreadJoin",ult_join}, {"sceUltUlthreadTryJoin",ult_try_join},
};
uintptr_t runtime_ult_resolve(const char *name) { return RUNTIME_LOOKUP(exports,name); }
void runtime_ult_report(void) {
    pthread_mutex_lock(&stats_lock);
    printf("Runtime: Ult runtimes=%zu, ulthreads created=%zu, run=%zu, joined=%zu\n",
           runtimes_created,ulthreads_created,ulthreads_run,joins);
    pthread_mutex_unlock(&stats_lock);
}
