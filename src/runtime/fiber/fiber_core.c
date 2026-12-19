/* Shared CFabric fiber/context runtime.
 *
 * The fiber scheduler and ABI are shared CORE infrastructure: frontends get
 * allocation-owned stacks, context switching and yield/resume plumbing without
 * writing target-specific stack switching themselves. On arm64 and x86-64 hosts
 * a compact register/stack context-switch stub is copied into an executable
 * mapping and entered through cfrt_fiber_switch(); the symmetric switch path
 * saves the current stack pointer and resumes the target fiber or main. Other
 * targets fall back to host ucontext / non-local jump primitives, avoiding the
 * per-switch signal-mask and full context save/restore cost of swapcontext(). */

typedef struct CfFiber CfFiber;
typedef void *(*CfFiberEntry)(void *arg);
typedef void (*CfFiberSwitchFn)(void **save_sp, void *new_sp);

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
    void *native_sp;
    void *yield_sp;
    void *caller_sp;
    uint32_t started;
    uint32_t done;
};

static CfFiber *cf_fiber_current = 0;
static CfFiberSwitchFn cf_fiber_switch_fn = 0;
static int cf_fiber_native_mode = -1;

#define CF_FIBER_CTX_SIZE 16384u
#define CF_FIBER_STACK_DEFAULT (256u * 1024u)

static void cf_fiber_trampoline(void);

static int cf_fiber_native_init(void) {
    if (cf_fiber_native_mode >= 0) return cf_fiber_native_mode;
    cf_fiber_native_mode = 0;
#if defined(__aarch64__)
    static const unsigned int arm64_words[] = {
        0xa9bf53f3u, 0xa9bf5bf5u, 0xa9bf63f7u, 0xa9bf6bf9u,
        0xa9bf73fbu, 0xa9bf7bfdu, 0x6dbf27e8u, 0x6dbf2feau,
        0x6dbf37ecu, 0x6dbf3feeu, 0x910003e2u, 0xf9000002u,
        0x9100003fu, 0x6cc13feeu, 0x6cc137ecu, 0x6cc12feau,
        0x6cc127e8u, 0xa8c17bfdu, 0xa8c173fbu, 0xa8c16bf9u,
        0xa8c163f7u, 0xa8c15bf5u, 0xa8c153f3u, 0xd65f03c0u
    };
#ifdef CF_RT_FIBER_DARWIN
    int map_anon = 0x1000;
#else
    int map_anon = 0x20;
#endif
    void *mem = mmap(0, 4096, 3, 2 | map_anon, -1, 0);
    if (!mem || mem == (void *)-1) return 0;
    unsigned char *dst = (unsigned char *)mem;
    for (unsigned int i = 0; i < sizeof(arm64_words) / sizeof(arm64_words[0]); i++) {
        unsigned int w = arm64_words[i];
        dst[i * 4 + 0] = (unsigned char)(w & 0xffu);
        dst[i * 4 + 1] = (unsigned char)((w >> 8) & 0xffu);
        dst[i * 4 + 2] = (unsigned char)((w >> 16) & 0xffu);
        dst[i * 4 + 3] = (unsigned char)((w >> 24) & 0xffu);
    }
    if (mprotect(mem, 4096, 5) != 0) return 0;
    cf_fiber_switch_fn = (CfFiberSwitchFn)mem;
    cf_fiber_native_mode = 1;
#elif defined(__x86_64__)
    static const unsigned char x64_code[] = {
        0x55, 0x53, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41, 0x57,
        0x48, 0x89, 0x27, 0x48, 0x89, 0xf4, 0x41, 0x5f, 0x41, 0x5e,
        0x41, 0x5d, 0x41, 0x5c, 0x5b, 0x5d, 0xc3
    };
#ifdef CF_RT_FIBER_DARWIN
    int map_anon = 0x1000;
#else
    int map_anon = 0x20;
#endif
    void *mem = mmap(0, 4096, 3, 2 | map_anon, -1, 0);
    if (!mem || mem == (void *)-1) return 0;
    unsigned char *dst = (unsigned char *)mem;
    for (unsigned int i = 0; i < sizeof(x64_code); i++) dst[i] = x64_code[i];
    if (mprotect(mem, 4096, 5) != 0) return 0;
    cf_fiber_switch_fn = (CfFiberSwitchFn)mem;
    cf_fiber_native_mode = 1;
#endif
    return cf_fiber_native_mode;
}

static void *cf_fiber_native_stack(CfFiber *f) {
    unsigned long end = ((unsigned long)f->stack + f->stack_size) & ~(unsigned long)15;
#if defined(__aarch64__)
    unsigned long *frame = (unsigned long *)(end - 160u);
    for (int i = 0; i < 20; i++) frame[i] = 0;
    frame[9] = (unsigned long)(void *)cf_fiber_trampoline;
    return (void *)frame;
#elif defined(__x86_64__)
    unsigned long *frame = (unsigned long *)(end - 64u);
    for (int i = 0; i < 8; i++) frame[i] = 0;
    frame[6] = (unsigned long)(void *)cf_fiber_trampoline;
    return (void *)frame;
#else
    (void)f;
    return 0;
#endif
}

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
    if (cf_fiber_native_mode == 1) {
        cf_fiber_switch_fn(&self->yield_sp, self->caller_sp);
        abort();
    }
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
    if (!f->stack) abort();
    f->stack_size = size;
    f->entry = entry;
    f->arg = arg;
    if (cf_fiber_native_init() == 1) {
        f->native_sp = cf_fiber_native_stack(f);
        if (!f->native_sp) abort();
        return f;
    }
    f->ctx = calloc(1u, CF_FIBER_CTX_SIZE);
    if (!f->ctx) abort();
    if (getcontext(f->ctx) != 0) abort();
    cf_fiber_set_stack(f->ctx, f->stack, size);
    makecontext((void *)f->ctx, cf_fiber_trampoline, 0);
    return f;
}

void *cfrt_fiber_resume(void *handle, void *arg) {
    CfFiber *f = (CfFiber *)handle;
    if (!f || f->done) abort();
    if (cf_fiber_native_mode == 1) {
        CfFiber *prev = cf_fiber_current;
        f->resume_arg = arg;
        f->caller = prev;
        void *target = f->started ? f->yield_sp : f->native_sp;
        f->started = 1u;
        cf_fiber_current = f;
        cf_fiber_switch_fn(&f->caller_sp, target);
        cf_fiber_current = prev;
        return f->result;
    }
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
    if (cf_fiber_native_mode == 1) {
        CfFiber *caller = self->caller;
        cf_fiber_current = caller;
        cf_fiber_switch_fn(&self->yield_sp, self->caller_sp);
        return self->resume_arg;
    }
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


static void *cf_fiber_main_sp = 0;
static CfFiberJmp cf_fiber_main_jb;
static void *cf_fiber_main_arg = 0;

/* Symmetric switch into [handle], passing [arg] to the target. A null target
 * switches back to the original (main) context. Unlike resume/yield, this
 * keeps each fiber's own resume stack, so fibers can transfer to each other
 * without maintaining an asymmetric caller tree. */
void *cfrt_fiber_switch(void *handle, void *arg) {
    CfFiber *target = (CfFiber *)handle;
    CfFiber *self = cf_fiber_current;
    if (cf_fiber_native_mode == 1) {
        if (target) {
            target->resume_arg = arg;
            void *tsp = target->started ? target->yield_sp : target->native_sp;
            target->started = 1u;
            cf_fiber_current = target;
            if (self) {
                cf_fiber_switch_fn(&self->yield_sp, tsp);
            } else {
                cf_fiber_switch_fn(&cf_fiber_main_sp, tsp);
            }
        } else {
            cf_fiber_main_arg = arg;
            cf_fiber_current = 0;
            if (!self) abort();
            cf_fiber_switch_fn(&self->yield_sp, cf_fiber_main_sp);
        }
        if (self) return self->resume_arg;
        return cf_fiber_main_arg;
    }
    if (self) {
        if (_setjmp(&self->yield_jb) == 0) {
            if (target) {
                target->resume_arg = arg;
                cf_fiber_current = target;
                if (!target->started) {
                    target->started = 1u;
                    setcontext(target->ctx);
                    abort();
                }
                _longjmp(&target->yield_jb, 1);
                abort();
            } else {
                cf_fiber_main_arg = arg;
                cf_fiber_current = 0;
                _longjmp(&cf_fiber_main_jb, 1);
                abort();
            }
        }
        return self->resume_arg;
    }
    if (_setjmp(&cf_fiber_main_jb) == 0) {
        if (target) {
            target->resume_arg = arg;
            cf_fiber_current = target;
            if (!target->started) {
                target->started = 1u;
                setcontext(target->ctx);
                abort();
            }
            _longjmp(&target->yield_jb, 1);
            abort();
        }
        abort();
    }
    return cf_fiber_main_arg;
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
