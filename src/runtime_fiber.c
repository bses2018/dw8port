/* libSceFiber: cooperative fibers (Naughty Dog's job system runs its jobs on them).
 * Port of shadPS4's src/core/libraries/fiber (GPL-2.0-or-later). The current fiber context
 * lives in a host thread-local instead of the PS4 TCB; the game never reads it directly. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "runtime.h"

#define FIBER_ERROR_NULL 0x80590001
#define FIBER_ERROR_ALIGNMENT 0x80590002
#define FIBER_ERROR_RANGE 0x80590003
#define FIBER_ERROR_INVALID 0x80590004
#define FIBER_ERROR_PERMISSION 0x80590005
#define FIBER_ERROR_STATE 0x80590006

#define FIBER_MAX_NAME_LENGTH 31
#define FIBER_CONTEXT_MINIMUM_SIZE 512
#define FIBER_SIGNATURE0 0xdef1649cu
#define FIBER_SIGNATURE1 0xb37592a0u
#define FIBER_OPT_SIGNATURE 0xbb40e64du
#define FIBER_STACK_SIGNATURE 0x7149f2ca7149f2caull
#define FIBER_STACK_SIZE_CHECK 0xdeadbeefdeadbeefull
#define FW_350 0x3500000u

enum { STATE_RUN = 1, STATE_IDLE = 2, STATE_TERMINATED = 3 };
enum { FLAG_CONTEXT_SIZE_CHECK = 0x10, FLAG_SET_FPU_REGS = 0x100 };

typedef void (ABI *FiberEntry)(uint64_t arg_on_initialize, uint64_t arg_on_run);
typedef struct Fiber Fiber;

/* Offsets 0x00-0x77 are used by the assembly below. */
typedef struct {
    uint64_t rax, rcx, rdx, rbx, rsp, rbp, r8, r9, r10, r11, r12, r13, r14, r15;
    uint16_t fpucw;
    uint16_t pad;
    uint32_t mxcsr;
    Fiber *current_fiber;
    Fiber *prev_fiber;
    uint64_t arg_on_run_to;
    uint64_t arg_on_return;
    uint64_t return_val;
} FiberContext;
_Static_assert(__builtin_offsetof(FiberContext, mxcsr) == 0x74, "fiber context layout");

typedef struct {
    FiberEntry entry;
    uint64_t arg_on_initialize;
    uint64_t arg_on_run_to;
    void *stack_addr;
    uint32_t *state;
    uint16_t fpucw;
    uint8_t pad[2];
    uint32_t mxcsr;
} FiberData;
_Static_assert(__builtin_offsetof(FiberData, mxcsr) == 0x2c, "fiber data layout");

/* Guest-allocated (SceFiber is 256 bytes, 8-aligned). */
struct Fiber {
    uint32_t magic_start;
    uint32_t state;
    FiberEntry entry;
    uint64_t arg_on_initialize;
    void *addr_context;
    uint64_t size_context;
    char name[FIBER_MAX_NAME_LENGTH + 1];
    FiberContext *context;
    uint32_t flags;
    void *context_start;
    void *context_end;
    uint32_t magic_end;
};
_Static_assert(sizeof(Fiber) <= 256, "SceFiber size");

typedef struct {
    uint64_t size;
    FiberEntry entry;
    uint64_t arg_on_initialize;
    void *addr_context;
    uint64_t size_context;
    char name[FIBER_MAX_NAME_LENGTH + 1];
    uint64_t size_context_margin;
    uint8_t pad[48];
} FiberInfo;
_Static_assert(sizeof(FiberInfo) == 128, "SceFiberInfo size");

/* Fibers migrate between worker threads: a context saved on one thread can resume on
 * another, so the thread-local must be looked up again after every switch. Calls through
 * these non-inlined accessors keep the compiler from caching its address across one. */
static __thread FiberContext *thread_fiber_slot;
static __attribute__((noinline)) FiberContext *current_context(void) { return thread_fiber_slot; }
static __attribute__((noinline)) void set_current_context(FiberContext *ctx) { thread_fiber_slot = ctx; }
static uint32_t context_size_check;
static size_t fibers_initialized, runs, switches;

ABI __attribute__((returns_twice)) int32_t uc_fiber_setjmp(FiberContext *ctx);
ABI __attribute__((noreturn)) void uc_fiber_longjmp(FiberContext *ctx);
ABI __attribute__((noreturn)) void uc_fiber_switch_entry(FiberData *data, int set_fpu);
ABI __attribute__((noreturn, used)) void uc_fiber_force_quit(uint64_t ret);

__asm__(".text\n"
        ".globl uc_fiber_setjmp\n"
        ".def uc_fiber_setjmp; .scl 2; .type 32; .endef\n"
        "uc_fiber_setjmp:\n"
        "    mov %rax,0x00(%rdi)\n    mov (%rsp),%rdx\n    mov %rdx,0x10(%rdi)\n"
        "    mov %rcx,0x08(%rdi)\n    mov %rbx,0x18(%rdi)\n    mov %rsp,0x20(%rdi)\n    mov %rbp,0x28(%rdi)\n"
        "    mov %r8,0x30(%rdi)\n    mov %r9,0x38(%rdi)\n    mov %r10,0x40(%rdi)\n    mov %r11,0x48(%rdi)\n"
        "    mov %r12,0x50(%rdi)\n    mov %r13,0x58(%rdi)\n    mov %r14,0x60(%rdi)\n    mov %r15,0x68(%rdi)\n"
        "    fnstcw 0x70(%rdi)\n    stmxcsr 0x74(%rdi)\n"
        "    xor %eax,%eax\n    ret\n"
        ".globl uc_fiber_longjmp\n"
        ".def uc_fiber_longjmp; .scl 2; .type 32; .endef\n"
        "uc_fiber_longjmp:\n"
        /* MXCSR = (MXCSR & 0x3f) ^ (ctx->mxcsr & ~0x3f): keep the current exception flags. */
        "    stmxcsr -0x4(%rsp)\n    movl 0x74(%rdi),%eax\n    andl $0xffffffc0,%eax\n"
        "    movl -0x4(%rsp),%ecx\n    andl $0x3f,%ecx\n    xorl %eax,%ecx\n    movl %ecx,-0x4(%rsp)\n"
        "    ldmxcsr -0x4(%rsp)\n"
        "    mov 0x00(%rdi),%rax\n    mov 0x08(%rdi),%rcx\n    mov 0x10(%rdi),%rdx\n    mov 0x18(%rdi),%rbx\n"
        "    mov 0x20(%rdi),%rsp\n    mov 0x28(%rdi),%rbp\n"
        "    mov 0x30(%rdi),%r8\n    mov 0x38(%rdi),%r9\n    mov 0x40(%rdi),%r10\n    mov 0x48(%rdi),%r11\n"
        "    mov 0x50(%rdi),%r12\n    mov 0x58(%rdi),%r13\n    mov 0x60(%rdi),%r14\n    mov 0x68(%rdi),%r15\n"
        "    fldcw 0x70(%rdi)\n"
        /* Return 1 from uc_fiber_setjmp: its return address was saved in rdx. */
        "    mov %rdx,0x00(%rsp)\n    movl $1,%eax\n    ret\n"
        ".globl uc_fiber_switch_entry\n"
        ".def uc_fiber_switch_entry; .scl 2; .type 32; .endef\n"
        "uc_fiber_switch_entry:\n"
        "    mov %rdi,%r11\n    mov 0x18(%r11),%rsp\n    xorl %ebp,%ebp\n"
        "    mov 0x20(%r11),%r10\n    test %r10,%r10\n    jz 1f\n    movl $2,(%r10)\n"   /* previous fiber: Idle */
        "1:  test %esi,%esi\n    jz 2f\n    ldmxcsr 0x2c(%r11)\n    fldcw 0x28(%r11)\n"
        "2:  mov 0x08(%r11),%rdi\n    mov 0x10(%r11),%rsi\n    mov 0x00(%r11),%r11\n"
        "    xorl %eax,%eax\n    xorl %ebx,%ebx\n    xorl %ecx,%ecx\n    xorl %edx,%edx\n"
        "    xor %r8,%r8\n    xor %r9,%r9\n    xor %r10,%r10\n    xor %r12,%r12\n"
        "    xor %r13,%r13\n    xor %r14,%r14\n    xor %r15,%r15\n"
        "    emms\n    vzeroall\n"
        "    call *%r11\n"                                    /* entry(arg_on_initialize, arg_on_run_to) */
        "    movl $1,%edi\n    call uc_fiber_force_quit\n    ud2\n");

static int bad_fiber(const Fiber *fiber) {
    return fiber->magic_start != FIBER_SIGNATURE0 || fiber->magic_end != FIBER_SIGNATURE1;
}
static int claim_idle(Fiber *fiber) {
    uint32_t expected = STATE_IDLE;
    return __atomic_compare_exchange_n(&fiber->state, &expected, STATE_RUN, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}
static void set_idle(Fiber *fiber) { __atomic_store_n(&fiber->state, STATE_IDLE, __ATOMIC_RELEASE); }

ABI void uc_fiber_force_quit(uint64_t ret) {
    FiberContext *g = current_context();
    g->return_val = ret;
    uc_fiber_longjmp(g);
}

static void check_stack_overflow(FiberContext *ctx) {
    const uint64_t *base = ctx->current_fiber->addr_context;
    if (base && *base != FIBER_STACK_SIGNATURE) {
        fprintf(stderr, "STOP: fiber '%s' overflowed its 0x%llx-byte stack\n", ctx->current_fiber->name,
                (unsigned long long)ctx->current_fiber->size_context);
        exit(22);
    }
}

static void mark_stack(Fiber *fiber, uint32_t flags) {
    fiber->context_start = fiber->addr_context;
    fiber->context_end = (uint8_t *)fiber->addr_context + fiber->size_context;
    *(uint64_t *)fiber->addr_context = FIBER_STACK_SIGNATURE;
    if (flags & FLAG_CONTEXT_SIZE_CHECK)
        for (uint64_t *p = (uint64_t *)fiber->context_start + 1; p < (uint64_t *)fiber->context_end; ++p)
            *p = FIBER_STACK_SIZE_CHECK;
}

static int32_t attach_context(Fiber *fiber, void *addr_context, uint64_t size_context) {
    if (size_context && size_context < FIBER_CONTEXT_MINIMUM_SIZE) return (int32_t)FIBER_ERROR_RANGE;
    if ((size_context & 15) || !addr_context || !size_context || fiber->addr_context)
        return (int32_t)FIBER_ERROR_INVALID;
    fiber->addr_context = addr_context;
    fiber->size_context = size_context;
    mark_stack(fiber, fiber->flags);
    return 0;
}

static void start_entry(Fiber *fiber, uint64_t arg_on_run_to, void *stack, uint32_t *prev_state) {
    FiberData data = {fiber->entry, fiber->arg_on_initialize, arg_on_run_to, stack, prev_state, 0, {0}, 0};
    if (fiber->flags & FLAG_SET_FPU_REGS) {
        data.fpucw = 0x037f;
        data.mxcsr = 0x9fc0;
    }
    uc_fiber_switch_entry(&data, (fiber->flags & FLAG_SET_FPU_REGS) != 0);
}

static __attribute__((noreturn)) void switch_to_fiber(Fiber *fiber, uint64_t arg_on_run_to, FiberContext *ctx) {
    if (fiber->context) {
        ctx->arg_on_run_to = arg_on_run_to;
        uc_fiber_longjmp(fiber->context);
    }
    uint32_t *prev_state = NULL;
    if (ctx->prev_fiber) {
        prev_state = &ctx->prev_fiber->state;
        ctx->prev_fiber = NULL;
    }
    start_entry(fiber, arg_on_run_to, (uint8_t *)fiber->addr_context + fiber->size_context, prev_state);
    __builtin_unreachable();
}

static __attribute__((noreturn)) void switch_fiber(Fiber *cur, Fiber *fiber, uint64_t arg_on_run_to, FiberContext *ctx) {
    ctx->prev_fiber = cur;
    ctx->current_fiber = fiber;
    if (!fiber->addr_context) {
        /* A fiber without its own stack runs on the thread's stack, where sceFiberRun was called. */
        ctx->prev_fiber = NULL;
        start_entry(fiber, arg_on_run_to, (void *)(ctx->rsp & ~15ull), &cur->state);
    }
    switch_to_fiber(fiber, arg_on_run_to, ctx);
}

static ABI int32_t fiber_initialize_impl(Fiber *fiber, const char *name, FiberEntry entry, uint64_t arg_on_initialize,
                                         void *addr_context, uint64_t size_context, const uint32_t *opt_param,
                                         uint32_t flags, uint32_t build_ver) {
    if (!fiber || !name || !entry) return (int32_t)FIBER_ERROR_NULL;
    if (((uintptr_t)fiber & 7) || ((uintptr_t)addr_context & 15) || ((uintptr_t)opt_param & 7))
        return (int32_t)FIBER_ERROR_ALIGNMENT;
    if (size_context && size_context < FIBER_CONTEXT_MINIMUM_SIZE) return (int32_t)FIBER_ERROR_RANGE;
    if ((size_context & 15) || (!addr_context) != (!size_context)) return (int32_t)FIBER_ERROR_INVALID;
    if (opt_param && *opt_param != FIBER_OPT_SIGNATURE) return (int32_t)FIBER_ERROR_INVALID;
    if (build_ver >= FW_350) flags |= FLAG_SET_FPU_REGS;
    if (__atomic_load_n(&context_size_check, __ATOMIC_ACQUIRE)) flags |= FLAG_CONTEXT_SIZE_CHECK;
    strncpy(fiber->name, name, FIBER_MAX_NAME_LENGTH);
    fiber->name[FIBER_MAX_NAME_LENGTH] = 0;
    fiber->entry = entry;
    fiber->arg_on_initialize = arg_on_initialize;
    fiber->addr_context = addr_context;
    fiber->size_context = size_context;
    fiber->context = NULL;
    fiber->flags = flags;
    fiber->magic_start = FIBER_SIGNATURE0;
    fiber->magic_end = FIBER_SIGNATURE1;
    if (addr_context) mark_stack(fiber, flags);
    fiber->state = STATE_IDLE;
    __atomic_fetch_add(&fibers_initialized, 1, __ATOMIC_RELAXED);
    return 0;
}
static ABI int32_t fiber_initialize(Fiber *fiber, const char *name, FiberEntry entry, uint64_t arg_on_initialize,
                                    void *addr_context, uint64_t size_context, const uint32_t *opt_param,
                                    uint32_t build_ver) {
    return fiber_initialize_impl(fiber, name, entry, arg_on_initialize, addr_context, size_context, opt_param, 0, build_ver);
}

static ABI int32_t fiber_opt_param_initialize(uint32_t *opt_param) {
    if (!opt_param) return (int32_t)FIBER_ERROR_NULL;
    if ((uintptr_t)opt_param & 7) return (int32_t)FIBER_ERROR_ALIGNMENT;
    *opt_param = FIBER_OPT_SIGNATURE;
    return 0;
}

static ABI int32_t fiber_finalize(Fiber *fiber) {
    if (!fiber) return (int32_t)FIBER_ERROR_NULL;
    if ((uintptr_t)fiber & 7) return (int32_t)FIBER_ERROR_ALIGNMENT;
    if (bad_fiber(fiber)) return (int32_t)FIBER_ERROR_INVALID;
    uint32_t expected = STATE_IDLE;
    if (!__atomic_compare_exchange_n(&fiber->state, &expected, STATE_TERMINATED, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return (int32_t)FIBER_ERROR_STATE;
    return 0;
}

static ABI int32_t fiber_run_impl(Fiber *fiber, void *addr_context, uint64_t size_context, uint64_t arg_on_run_to,
                                  uint64_t *arg_on_return) {
    if (!fiber) return (int32_t)FIBER_ERROR_NULL;
    if (((uintptr_t)fiber & 7) || ((uintptr_t)addr_context & 15)) return (int32_t)FIBER_ERROR_ALIGNMENT;
    if (bad_fiber(fiber)) return (int32_t)FIBER_ERROR_INVALID;
    if (current_context()) return (int32_t)FIBER_ERROR_PERMISSION;
    if (addr_context || size_context) {
        int32_t e = attach_context(fiber, addr_context, size_context);
        if (e < 0) return e;
    }
    if (!claim_idle(fiber)) return (int32_t)FIBER_ERROR_STATE;
    __atomic_fetch_add(&runs, 1, __ATOMIC_RELAXED);

    FiberContext ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.current_fiber = fiber;
    set_current_context(&ctx);
    if (!uc_fiber_setjmp(&ctx)) {
        if (fiber->addr_context) switch_to_fiber(fiber, arg_on_run_to, &ctx);
        start_entry(fiber, arg_on_run_to, (void *)(ctx.rsp & ~15ull), NULL);
    }
    /* Back from sceFiberReturnToThread (or an entry function that returned). */
    Fiber *cur = ctx.current_fiber;
    ctx.current_fiber = NULL;
    set_idle(cur);
    if (ctx.return_val) {
        fprintf(stderr, "STOP: entry function of fiber '%s' returned\n", cur->name);
        exit(22);
    }
    if (arg_on_return) *arg_on_return = ctx.arg_on_return;
    set_current_context(NULL);
    return 0;
}
static ABI int32_t fiber_run(Fiber *fiber, uint64_t arg_on_run_to, uint64_t *arg_on_return) {
    return fiber_run_impl(fiber, NULL, 0, arg_on_run_to, arg_on_return);
}

static int32_t resumed(uint64_t *arg_on_run) {
    FiberContext *g = current_context();
    if (g->prev_fiber) {
        set_idle(g->prev_fiber);
        g->prev_fiber = NULL;
    }
    if (arg_on_run) *arg_on_run = g->arg_on_run_to;
    return 0;
}

static ABI int32_t fiber_switch_impl(Fiber *fiber, void *addr_context, uint64_t size_context, uint64_t arg_on_run_to,
                                     uint64_t *arg_on_run) {
    if (!fiber) return (int32_t)FIBER_ERROR_NULL;
    if (((uintptr_t)fiber & 7) || ((uintptr_t)addr_context & 15)) return (int32_t)FIBER_ERROR_ALIGNMENT;
    if (bad_fiber(fiber)) return (int32_t)FIBER_ERROR_INVALID;
    FiberContext *g = current_context();
    if (!g) return (int32_t)FIBER_ERROR_PERMISSION;
    if (addr_context || size_context) {
        int32_t e = attach_context(fiber, addr_context, size_context);
        if (e < 0) return e;
    }
    if (!claim_idle(fiber)) return (int32_t)FIBER_ERROR_STATE;
    __atomic_fetch_add(&switches, 1, __ATOMIC_RELAXED);

    Fiber *cur = g->current_fiber;
    if (!cur->addr_context) switch_fiber(cur, fiber, arg_on_run_to, g);
    FiberContext ctx;
    if (!uc_fiber_setjmp(&ctx)) {
        cur->context = &ctx;
        check_stack_overflow(g);
        switch_fiber(cur, fiber, arg_on_run_to, g);
    }
    return resumed(arg_on_run);
}
static ABI int32_t fiber_switch(Fiber *fiber, uint64_t arg_on_run_to, uint64_t *arg_on_run) {
    return fiber_switch_impl(fiber, NULL, 0, arg_on_run_to, arg_on_run);
}

static ABI int32_t fiber_get_self(Fiber **fiber) {
    if (!fiber) return (int32_t)FIBER_ERROR_NULL;
    FiberContext *g = current_context();
    if (!g) return (int32_t)FIBER_ERROR_PERMISSION;
    *fiber = g->current_fiber;
    return 0;
}

static ABI int32_t fiber_return_to_thread(uint64_t arg_on_return, uint64_t *arg_on_run) {
    FiberContext *g = current_context();
    if (!g) return (int32_t)FIBER_ERROR_PERMISSION;
    Fiber *cur = g->current_fiber;
    FiberContext ctx;
    if (cur->addr_context) {
        if (uc_fiber_setjmp(&ctx)) return resumed(arg_on_run);
        cur->context = &ctx;
        check_stack_overflow(g);
    }
    g->arg_on_return = arg_on_return;
    uc_fiber_longjmp(g);
}

static ABI int32_t fiber_get_info(Fiber *fiber, FiberInfo *info) {
    if (!fiber || !info) return (int32_t)FIBER_ERROR_NULL;
    if (((uintptr_t)fiber & 7) || ((uintptr_t)info & 7)) return (int32_t)FIBER_ERROR_ALIGNMENT;
    if (info->size != sizeof(FiberInfo) || bad_fiber(fiber)) return (int32_t)FIBER_ERROR_INVALID;
    info->entry = fiber->entry;
    info->arg_on_initialize = fiber->arg_on_initialize;
    info->addr_context = fiber->addr_context;
    info->size_context = fiber->size_context;
    memcpy(info->name, fiber->name, sizeof(info->name));
    info->size_context_margin = (uint64_t)-1;
    if ((fiber->flags & FLAG_CONTEXT_SIZE_CHECK) && fiber->addr_context) {
        const uint64_t *start = fiber->context_start, *end = fiber->context_end, *p = start + 1;
        if (*start == FIBER_STACK_SIGNATURE) {
            while (p < end && *p == FIBER_STACK_SIZE_CHECK) ++p; /* never-touched bottom of the stack */
            info->size_context_margin = (uint64_t)((const uint8_t *)p - (const uint8_t *)(start + 1));
        } else {
            info->size_context_margin = 0;
        }
    }
    return 0;
}

static ABI int32_t fiber_start_context_size_check(uint32_t flags) {
    uint32_t expected = 0;
    if (flags) return (int32_t)FIBER_ERROR_INVALID;
    if (!__atomic_compare_exchange_n(&context_size_check, &expected, 1, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return (int32_t)FIBER_ERROR_STATE;
    return 0;
}
static ABI int32_t fiber_stop_context_size_check(void) {
    uint32_t expected = 1;
    if (!__atomic_compare_exchange_n(&context_size_check, &expected, 0, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return (int32_t)FIBER_ERROR_STATE;
    return 0;
}

static ABI int32_t fiber_rename(Fiber *fiber, const char *name) {
    if (!fiber || !name) return (int32_t)FIBER_ERROR_NULL;
    if ((uintptr_t)fiber & 7) return (int32_t)FIBER_ERROR_ALIGNMENT;
    if (bad_fiber(fiber)) return (int32_t)FIBER_ERROR_INVALID;
    strncpy(fiber->name, name, FIBER_MAX_NAME_LENGTH);
    fiber->name[FIBER_MAX_NAME_LENGTH] = 0;
    return 0;
}

static ABI int32_t fiber_get_thread_frame_pointer_address(uint64_t *address) {
    if (!address) return (int32_t)FIBER_ERROR_NULL;
    FiberContext *g = current_context();
    if (!g) return (int32_t)FIBER_ERROR_PERMISSION;
    *address = g->rbp;
    return 0;
}

static const struct { const char *nid; void *function; } exports[] = {
    {"hVYD7Ou2pCQ", fiber_initialize},
    {"7+OJIpko9RY", fiber_initialize_impl}, /* _sceFiberInitializeWithInternalOptionImpl */
    {"asjUJJ+aa8s", fiber_opt_param_initialize},
    {"JeNX5F-NzQU", fiber_finalize},
    {"a0LLrZWac0M", fiber_run},
    {"PFT2S-tJ7Uk", fiber_switch},
    {"p+zLIOg27zU", fiber_get_self},
    {"B0ZX2hx9DMw", fiber_return_to_thread},
    {"avfGJ94g36Q", fiber_run_impl},    /* _sceFiberAttachContextAndRun */
    {"ZqhZFuzKT6U", fiber_switch_impl}, /* _sceFiberAttachContextAndSwitch */
    {"uq2Y5BFz0PE", fiber_get_info},
    {"Lcqty+QNWFc", fiber_start_context_size_check},
    {"Kj4nXMpnM8Y", fiber_stop_context_size_check},
    {"JzyT91ucGDc", fiber_rename},
    {"0dy4JtMUcMQ", fiber_get_thread_frame_pointer_address},
};
uintptr_t runtime_fiber_resolve(const char *name) {
    for (size_t i = 0; i < sizeof(exports) / sizeof(*exports); ++i)
        if (runtime_same_nid(name, exports[i].nid)) return (uintptr_t)exports[i].function;
    return 0;
}
void runtime_fiber_report(void) {
    printf("Runtime: fibers initialized=%zu, runs=%zu, switches=%zu\n", fibers_initialized, runs, switches);
}
