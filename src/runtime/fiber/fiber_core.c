/* Shared CFabric fiber/context runtime.
 *
 * The fiber scheduler and ABI are shared CORE infrastructure: frontends get
 * allocation-owned stacks, context switching and yield/resume plumbing without
 * writing target-specific stack switching themselves. The current native
 * backend uses the host POSIX context API over opaque aligned buffers (the
 * CORE unit is compiled without system headers, so the ucontext_t storage is
 * an opaque raw buffer and only the stack/link fields are touched at the two
 * supported host layout offsets). */

typedef struct CfFiber CfFiber;
typedef void *(*CfFiberEntry)(void *arg);

struct CfFiber {
    void *ctx;
    void *stack;
    size_t stack_size;
    void *entry;
    void *arg;
    void *result;
    void *resume_arg;
    CfFiber *caller;
    uint32_t done;
};

static CfFiber *cf_fiber_current = 0;
static void *cf_fiber_main_ctx = 0;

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
    void *to = caller ? caller->ctx : cf_fiber_main_ctx;
    swapcontext(self->ctx, to);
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
    if (!cf_fiber_main_ctx) {
        cf_fiber_main_ctx = calloc(1u, CF_FIBER_CTX_SIZE);
        if (!cf_fiber_main_ctx) abort();
    }
    CfFiber *prev = cf_fiber_current;
    void *save_ctx = prev ? prev->ctx : cf_fiber_main_ctx;
    f->caller = prev;
    f->resume_arg = arg;
    cf_fiber_current = f;
    swapcontext(save_ctx, f->ctx);
    return f->result;
}

void *cfrt_fiber_yield(void *value) {
    CfFiber *self = cf_fiber_current;
    if (!self) abort();
    self->result = value;
    CfFiber *caller = self->caller;
    cf_fiber_current = caller;
    void *to = caller ? caller->ctx : cf_fiber_main_ctx;
    swapcontext(self->ctx, to);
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
