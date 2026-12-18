/* Shared CFabric fiber/context runtime.
 *
 * The fiber scheduler and ABI are shared CORE infrastructure: frontends get
 * allocation-owned stacks, context switching and yield/resume plumbing without
 * writing target-specific stack switching themselves.  A new fiber is entered
 * once through a host ucontext trampoline; every subsequent switch uses the
 * host non-local jump primitives, avoiding the per-switch signal-mask and full
 * context save/restore cost of swapcontext(). */

typedef struct CfFiber CfFiber;
typedef void *(*CfFiberEntry)(void *arg);

/* Host jmp_buf storage: 512 bytes, 8-byte aligned.  Sizes on supported hosts
 * are 192 bytes (Darwin arm64) and 200 bytes (glibc x86-64/aarch64). */
typedef struct CfFiberJmp {
    unsigned long long words[64];
} CfFiberJmp;

struct CfFiber {
    void *ctx;
    void *stack;
    size_t stack_size;
    void *entry;
    void *arg;
    void *result;
    void *resume_arg;
    CfFiber *caller;
    CfFiberJmp *caller_jb;
    CfFiberJmp yield_jb;
    uint32_t started;
    uint32_t done;
};

static CfFiber *cf_fiber_current = 0;

#define CF_FIBER_CTX_SIZE 16384u
#define CF_FIBER_STACK_DEFAULT (256u * 1024u)

static void cf_fiber_set_stack(void *ctx, void *stack, size_t size) {
#if defined(CF_RT_FIBER_DARWIN)
    /* Darwin ucontext_t: uc_stack at offset 8, ss_sp at 8, ss_size at 16,
     * ss_flags at 24, uc_link at 32. */
    *(void **)((char *)ctx + 8) = stack;
    *(size_t *)((char *)ctx + 16) = size;
    *(int *)((char *)ctx + 24) = 0;
    *(void **)((char *)ctx + 32) = 0;
#else
    /* glibc: uc_link at 8, uc_stack at 16 with ss_sp at 16, ss_flags at 24,
     * ss_size at 32. */
    *(void **)((char *)ctx + 8) = 0;
    *(void **)((char *)ctx + 16) = stack;
    *(int *)((char *)ctx + 24) = 0;
    *(size_t *)((char *)ctx + 32) = size;
#endif
}

static void cf_fiber_trampoline(void) {
    CfFiber *self = cf_fiber_current;
    if (!self) abort();
    self->result = ((CfFiberEntry)self->entry)(self->arg);
    self->done = 1u;
    CfFiber *caller = self->caller;
    cf_fiber_current = caller;
    _longjmp(self->caller_jb, 1);
    abort();
}

void *cfrt_fiber_create(void *entry, void *arg, uint64_t stack_size) {
    if (!entry) abort();
    CfFiber *f = (CfFiber *)calloc(1u, sizeof(CfFiber));
    if (!f) abort();
    size_t size = (size_t)(stack_size ? stack_size : CF_FIBER_STACK_DEFAULT);
    /* Keep the fiber stack 16-byte aligned and leave a small red zone. */
    if (size < 4096u) size = 4096u;
    f->stack = malloc(size);
    f->ctx = calloc(1u, CF_FIBER_CTX_SIZE);
    if (!f->stack || !f->ctx) abort();
    f->stack_size = size;
    f->entry = entry;
    f->arg = arg;
    if (getcontext(f->ctx) != 0) abort();
    cf_fiber_set_stack(f->ctx, f->stack, size);
    makecontext((void *)f->ctx, cf_fiber_trampoline, 0);
    return f;
}

void *cfrt_fiber_resume(void *handle, void *arg) {
    CfFiber *f = (CfFiber *)handle;
    if (!f || f->done) abort();
    CfFiberJmp caller_jb;
    CfFiber *prev = cf_fiber_current;
    f->resume_arg = arg;
    f->caller = prev;
    if (_setjmp(&caller_jb) == 0) {
        f->caller_jb = &caller_jb;
        cf_fiber_current = f;
        if (!f->started) {
            f->started = 1u;
            setcontext(f->ctx);
            abort();
        }
        _longjmp(&f->yield_jb, 1);
        abort();
    }
    cf_fiber_current = prev;
    return f->result;
}

void *cfrt_fiber_yield(void *value) {
    CfFiber *self = cf_fiber_current;
    if (!self) abort();
    self->result = value;
    if (_setjmp(&self->yield_jb) == 0) {
        CfFiber *caller = self->caller;
        CfFiberJmp *jb = self->caller_jb;
        if (!jb) abort();
        cf_fiber_current = caller;
        _longjmp(jb, 1);
        abort();
    }
    return self->resume_arg;
}

uint32_t cfrt_fiber_done(void *handle) {
    CfFiber *f = (CfFiber *)handle;
    return f ? f->done : 1u;
}

void cfrt_fiber_free(void *handle) {
    CfFiber *f = (CfFiber *)handle;
    if (!f) return;
    if (f == cf_fiber_current) abort();
    free(f->stack);
    free(f->ctx);
    free(f);
}
