/* ============================================================================
 * CFabric — Dual-OS / Dual-ISA Runtime Fabric, W^X JIT Slab, Timer & dlsym FFI
 * ============================================================================ */
#include "cfabric_ir.h"
#include "frontend/assembly.h"
#include "frontend/diag.h"
#include "api_internal.h"
#include "policy.h"
#if CF_FRONTEND_TS
#include "frontend/ts/ts_runtime.h"
#endif

#if (defined(__x86_64__) || defined(__i386__)) && defined(__GNUC__) && !defined(__CFABRIC__)
#include <cpuid.h>
#define CF_X86_CPU_BUILTINS 1
#endif

#include <stdio.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <dirent.h>
#include <signal.h>
#include <dlfcn.h>
#include <pthread.h>
#include <setjmp.h>
#include <unistd.h>
#include <poll.h>
#include <sys/wait.h>
#if defined(__APPLE__)
#include <sys/sysctl.h>
#endif

/* CF_ABI_DARWIN (cfabric_ir.h) answers "is the host ABI Darwin?" -- the
 * same question the emitters ask, so there is one definition, not two. */

#if defined(__APPLE__)
#include <mach/mach_time.h>
#include <libkern/OSCacheControl.h>
#ifndef MAP_JIT
#define MAP_JIT 0x0800
#endif
static mach_timebase_info_data_t g_timebase;
#else
#include <time.h>
#endif

/* Master static compiler state in .bss */
CFState g_cf;

/* --- JIT thread-local storage -------------------------------------------
 * The JIT data arena is shared by every thread, so a defined _Thread_local
 * needs a private copy per thread. Key copies by the object's template
 * address so local accesses and linked imports share the same copy.
 * Copy only the TLS object's initial image, since other globals in the
 * same arena can be modified by the running program. */
typedef struct JitTlsBlock {
    struct JitTlsBlock *next;
    uint8_t *image;
    size_t size;
    uint8_t block[];
} JitTlsBlock;

typedef struct JitThread {
    struct JitThread *next;
    JitTlsBlock *blocks;
} JitThread;

#ifdef _WIN32
/* The Windows-host compiler runs single-threaded; its JIT TLS pool is
 * process-local and avoids COFF TLS relocations in the self-bootstrapped exe. */
static JitThread *s_thread;
#else
static _Thread_local JitThread *s_thread;
#endif
static JitThread *s_threads;
static pthread_mutex_t tls_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_key_t s_jit_tls_key;
static pthread_once_t s_jit_tls_once = PTHREAD_ONCE_INIT;

/* Generated code may run after a different session has compiled. Identify
 * retired TLS templates by address, independent of the active compiler. */
void cf_retire_tls(uint8_t *base, size_t size) {
    if (!base || !size) return;
    pthread_mutex_lock(&tls_lock);
    for (JitThread *t = s_threads; t; t = t->next) {
        JitTlsBlock **slot = &t->blocks;
        while (*slot) {
            JitTlsBlock *entry = *slot;
            if ((uintptr_t)entry->image - (uintptr_t)base >= size) {
                slot = &entry->next;
                continue;
            }
            *slot = entry->next;
            free(entry);
        }
    }
    pthread_mutex_unlock(&tls_lock);
}

/* Refresh existing copies without changing addresses held by the host. */
void cf_reset_tls(uint8_t *base, size_t size) {
    pthread_mutex_lock(&tls_lock);
    for (JitThread *t = s_threads; t; t = t->next)
        for (JitTlsBlock *b = t->blocks; b; b = b->next)
            if ((uintptr_t)b->image - (uintptr_t)base < size)
                memcpy(b->block, b->image, b->size);
    pthread_mutex_unlock(&tls_lock);
}

void cf_jit_tls_invalidate(void) { cf_retire_tls(g_cf.jit_unit_data, g_cf.data_used); }

static void jit_tls_release(void *value) {
    JitThread *t = value;
    pthread_mutex_lock(&tls_lock);
    JitThread **slot = &s_threads;
    while (*slot != t) slot = &(*slot)->next;
    *slot = t->next;
    pthread_mutex_unlock(&tls_lock);
    while (t->blocks) {
        JitTlsBlock *entry = t->blocks;
        t->blocks = entry->next;
        free(entry);
    }
    free(t);
    s_thread = NULL;
}

static void jit_tls_key_init(void) {
    pthread_key_create(&s_jit_tls_key, jit_tls_release);
}

uint8_t *cf_jit_tls_addr(uint8_t *unit, uint32_t offset, uint32_t size) {
    if (!s_thread) {
        pthread_once(&s_jit_tls_once, jit_tls_key_init);
        s_thread = calloc(1, sizeof(*s_thread));
        if (!s_thread || pthread_setspecific(s_jit_tls_key, s_thread)) {
            free(s_thread);
            s_thread = NULL;
            cf_die(0, "cannot register thread-local data");
        }
        pthread_mutex_lock(&tls_lock);
        s_thread->next = s_threads;
        s_threads = s_thread;
        pthread_mutex_unlock(&tls_lock);
    }
    uint8_t *image = unit + offset;
    pthread_mutex_lock(&tls_lock);
    JitTlsBlock *entry = s_thread->blocks;
    while (entry && entry->image != image) entry = entry->next;
    if (!entry) {
        entry = malloc(sizeof(*entry) + size);
        if (!entry) {
            pthread_mutex_unlock(&tls_lock);
            cf_die(0, "cannot allocate thread-local data");
        }
        entry->size = size;
        entry->image = image;
        memcpy(entry->block, image, size);
        entry->next = s_thread->blocks;
        s_thread->blocks = entry;
    }
    pthread_mutex_unlock(&tls_lock);
    return entry->block;
}

void cf_grow_core_slots(IPCore *core) {
    if (core->slot_capacity == MAX_LOCALS) cf_die(0, "Flip-Flop slot overflow in '%s'", core->name);
    uint16_t capacity = core->slot_capacity ? core->slot_capacity * 2 : 16;
    if (capacity > MAX_LOCALS) capacity = MAX_LOCALS;
    FlopSlot *slots = realloc(core->slots, capacity * sizeof(*slots));
    if (!slots) cf_die(0, "cannot grow Flip-Flop slot table");
    core->slots = slots;
    core->slot_capacity = capacity;
}

/* The input and preprocessor each start in a static buffer. Only buffers
 * that have moved to the heap can be passed to realloc.  Growth is opt-in:
 * by default an oversized source is rejected instead of allocating. */
char *cf_grow_source_buffer(char *buf, const char *initial, size_t *capacity) {
    if (!g_cf.allow_buffer_growth) return NULL;
    if (*capacity > SIZE_MAX / 2) return NULL;
    size_t next = *capacity * 2;
    char *grown;
    if (buf == initial) {
        grown = malloc(next);
        if (grown) memcpy(grown, buf, *capacity);
    } else {
        grown = realloc(buf, next);
    }
    if (grown) *capacity = next;
    return grown;
}

static int open_source(const char *path) {
    cf_safe_check_read(path, "source file", 0);
    int fd = cf_safe_open(path);
    if (fd < 0) {
        snprintf(g_cf.last_err, sizeof(g_cf.last_err), "cfabric: cannot open '%s'", path);
    }
    return fd;
}

/* Read into either the compiler's scratch buffer or a caller-owned buffer. */
static bool read_source(int fd, const char *path, char **buf, const char *initial, size_t *capacity) {
    size_t len = 0;
    const char *error = NULL;
    for (;;) {
        size_t room = *capacity - len;
        ssize_t n = read(fd, *buf + len, room < SRC_BUF_INITIAL_SIZE ? room : SRC_BUF_INITIAL_SIZE);
        if (n < 0) {
            if (errno == EINTR) continue;
            error = "cannot read";
            break;
        }
        if (n == 0) break;
        len += (size_t)n;
        if (len == *capacity) {
            char *grown;
            if (*capacity < SRC_BUF_INITIAL_SIZE) {
                grown = realloc(*buf, SRC_BUF_INITIAL_SIZE);
                if (grown) *capacity = SRC_BUF_INITIAL_SIZE;
            } else {
                grown = cf_grow_source_buffer(*buf, initial, capacity);
            }
            if (!grown) {
                error = g_cf.allow_buffer_growth || *capacity < SRC_BUF_INITIAL_SIZE
                      ? "cannot grow source buffer while reading"
                      : "source exceeds the 1 MiB static buffer (use --grow-buffers)";
                break;
            }
            *buf = grown;
        }
    }
    if (error) {
        snprintf(g_cf.last_err, sizeof(g_cf.last_err), "cfabric: %s '%s'", error, path);
        return false;
    }
    (*buf)[len] = '\0';
    return true;
}

char *cf_load_source_owned(const char *path) {
    int fd = open_source(path);
    if (fd < 0) return NULL;
    struct stat status;
    size_t capacity = SRC_BUF_INITIAL_SIZE;
    if (fstat(fd, &status) == 0 && S_ISREG(status.st_mode) && status.st_size >= 0 &&
        (uintmax_t)status.st_size < SIZE_MAX &&
        ((uintmax_t)status.st_size < capacity || g_cf.allow_buffer_growth))
        capacity = (size_t)status.st_size + 1;
    char *buf = malloc(capacity);
    if (!buf) snprintf(g_cf.last_err, sizeof(g_cf.last_err), "cfabric: cannot allocate source '%s'", path);
    bool ok = buf && read_source(fd, path, &buf, NULL, &capacity);
    close(fd);
    if (ok) return buf;
    free(buf);
    return NULL;
}

/* The returned text is valid until the next file is loaded. */
const char *cf_load_source(const char *path) {
    static char initial[SRC_BUF_INITIAL_SIZE];
    static char *buf = initial;
    static size_t capacity = sizeof(initial);
    bool from_stdin = !strcmp(path, "-");
    int fd = from_stdin ? STDIN_FILENO : open_source(path);
    if (fd < 0) return NULL;
    bool ok = read_source(fd, from_stdin ? "<stdin>" : path, &buf, initial, &capacity);
    if (!from_stdin) close(fd);
    if (!ok) return NULL;

    /* Resolve quoted includes relative to the translation unit first. */
    const char *slash = strrchr(path, '/');
    size_t dir_len = slash ? (size_t)(slash - path) : 0;
    if (dir_len >= sizeof(g_cf.base_dir)) dir_len = sizeof(g_cf.base_dir) - 1;
    memcpy(g_cf.base_dir, path, dir_len);
    g_cf.base_dir[dir_len] = '\0';
    return buf;
}

/* How this process's own JIT slab is mapped:
 *   1 = MAP_JIT (Apple silicon: W^X is switched per thread by the platform
 *       toggle), 0 = plain anonymous mapping switched by mprotect.
 * The second form is what a *nested* JIT needs -- see cf_fabric_init().
 * Only the Darwin toggle path reads it; Linux always uses mprotect. */
#if CF_ABI_DARWIN
static int s_slab_is_mapjit = 1;
#endif

/* --- Parallel --link planning ---------------------------------------------
 * A parallel link runs one forked worker per batch of TUs.  fork() shares the
 * parent's mappings, but only MAP_SHARED writes are visible after the child
 * exits: the slab and the data arena are therefore MAP_SHARED when (and only
 * when) the CLI planned a parallel link before cf_fabric_init().  A slab that
 * is already mapped is left alone, so libcfabric callers keep the sequential
 * mapping. */
static int s_plan_tus;
static int s_plan_jobs;
static int s_slab_shared;

void cf_link_plan_set(int tus, int jobs) {
    s_plan_tus  = tus  > 0 ? tus  : 0;
    s_plan_jobs = jobs > 1 ? jobs : 1;
}

int cf_link_plan_jobs(void) { return s_plan_jobs; }
int cf_link_plan_tus(void)  { return s_plan_tus; }
int cf_link_slab_shared(void) { return s_slab_shared; }

static size_t cf_planned_slab_size(int *out_shared) {
    *out_shared = 0;
    if (s_plan_tus < 2) return JIT_BUF_SIZE;
    size_t need = (size_t)s_plan_tus * CF_LINK_CODE_SLICE + (1u << 20);
    if (need > CF_LINK_SLAB_MAX) return JIT_BUF_SIZE;/* fall back to serial */
    /* Any explicit parallel plan gets the shared mapping, even when the
     * ordinary 4 MB slab is big enough: --jobs N must mean the same thing on a
     * four-TU program as on Doom.  Serial links over many TUs (including a
     * Windows host) still need a slab large enough for every TU's code. */
    *out_shared = s_plan_jobs > 1;
    return need < JIT_BUF_SIZE ? JIT_BUF_SIZE : need;
}

static bool s_output_only;

static int fabric_init(bool output_only) {
    if (g_cf.jit_slab_base != NULL) {
        return s_output_only == output_only ? 0 : -1;
    }

    int slab_shared = 0;
    size_t slab_size = cf_planned_slab_size(&slab_shared);
    if (g_cf.jit_slab_size > slab_size) slab_size = g_cf.jit_slab_size;

#if CF_ABI_DARWIN
    /* Are we ourselves JIT-compiled (a self-hosted CFabric)?
     *
     * dladdr() answers this: emitted code is not part of any loaded image, so it
     * returns 0 for it.  That matters because the platform's write-protect
     * toggle is process-wide per thread: an inner write-enable would revoke
     * execute permission from the very code that is running, which is an
     * immediate SIGBUS.  mprotect has no such global state, so a nested JIT
     * takes a private mapping instead.
     *
     * A parallel-link slab is MAP_SHARED, which MAP_JIT rejects (EINVAL), so it
     * also takes the mprotect path and must not use the toggle. */
    Dl_info self_info;
    int have_self = !output_only && dladdr((void *)(uintptr_t)&cf_fabric_init, &self_info);
    s_slab_is_mapjit = (have_self != 0) && !slab_shared;
#endif

    /* 1. Allocate the executable JIT fabric slab.  A parallel link reserves one
     * fixed code slice per TU. Other clients can specify a minimum size. */
#if CF_ABI_DARWIN
    void *jit = mmap(NULL, slab_size,
                     s_slab_is_mapjit ? (PROT_READ | PROT_WRITE | PROT_EXEC)
                                      : (PROT_READ | PROT_WRITE),
                     (slab_shared ? MAP_SHARED : MAP_PRIVATE) | MAP_ANON |
                         (s_slab_is_mapjit ? MAP_JIT : 0), -1, 0);
#else
    void *jit = mmap(NULL, slab_size,
                     PROT_READ | PROT_WRITE,
                     (slab_shared ? MAP_SHARED : MAP_PRIVATE) | MAP_ANON, -1, 0);
#endif
    if (jit == MAP_FAILED) {
        return -1;
    }
    g_cf.jit_slab_base = (uint8_t *)jit;
    g_cf.jit_slab_cur  = (uint8_t *)jit;
    g_cf.jit_buf       = (uint8_t *)jit;
    g_cf.jit_slab_size = (uint32_t)slab_size;
    s_slab_shared      = slab_shared;

    /* 2. Allocate the lazy-paged global/static data arena.  Fork workers copy
     * string literals into it, so a parallel link needs MAP_SHARED here too. */
    void *data = mmap(NULL, DATA_ARENA_SIZE,
                      PROT_READ | PROT_WRITE,
                      (slab_shared ? MAP_SHARED : MAP_PRIVATE) | MAP_ANON, -1, 0);
    if (data == MAP_FAILED) {
        /* Roll the slab back out.  jit_slab_base is cf_fabric_init()'s
         * idempotency guard, so leaving it set here made every later call
         * return 0 with data_arena still NULL -- and OP_GLOB_ADDR then
         * computed NULL + offset, so the JIT'd program wrote to low memory. */
        munmap(jit, slab_size);
        g_cf.jit_slab_base = NULL;
        g_cf.jit_slab_cur  = NULL;
        g_cf.jit_buf       = NULL;
        g_cf.jit_slab_size = 0;
        s_slab_shared      = 0;
        return -1;
    }
    g_cf.data_arena = (uint8_t *)data;
    s_output_only = output_only;

    if (cf_safe_getenv("CF_JIT_TRACE")) {
        if (output_only) {
            fprintf(stderr, "[jit] output-only writable slab=%p data_arena=%p\n",
                    (void *)g_cf.jit_slab_base, (void *)g_cf.data_arena);
        } else {
#if CF_ABI_DARWIN
            fprintf(stderr, "[jit] slab=%p data_arena=%p (%s; own code %s)\n",
                    (void *)g_cf.jit_slab_base, (void *)g_cf.data_arena,
                    s_slab_is_mapjit ? "MAP_JIT + toggle" : "private + mprotect",
                    have_self ? "in a loaded image" : "JIT-compiled");
#else
            fprintf(stderr, "[jit] slab=%p data_arena=%p (mprotect)\n",
                    (void *)g_cf.jit_slab_base, (void *)g_cf.data_arena);
#endif
        }
    }
#if defined(__APPLE__)
    mach_timebase_info(&g_timebase);
#endif
    return 0;
}

int cf_fabric_init(void) {
    return fabric_init(false);
}

int cf_fabric_init_output(void) {
    return fabric_init(true);
}

/* Is the slab currently writable?  cf_die() uses this to put W^X back before
 * unwinding: an error raised mid-emit longjmps straight out of cf_compile(),
 * skipping the cf_fabric_exec_enable() that the normal path pairs with the
 * cf_fabric_write_enable() above the emitter. */
static int s_write_on;

/* Shared (parallel --link) slab protection, so the per-TU write-enable does not
 * pay an mprotect: 0 = RW, 1 = RX.  The mapping is RW when the workers start
 * and RX after the parent links; a later compile in the same process flips it
 * back. */
static int s_slab_rx;

void cf_fabric_write_enable(void) {
    if (s_output_only) return;
#if CF_ABI_DARWIN
    /* A MAP_JIT slab is switched by the platform toggle -- mprotect cannot make
     * it executable afterwards (empirically: the code then faults on entry).  A
     * private slab (nested JIT) must not use the toggle at all, because it is
     * process-wide per thread. */
    if (s_slab_is_mapjit) {
        pthread_jit_write_protect_np(0);
        s_write_on = 1;
        return;
    }
#endif
    size_t slab_sz = g_cf.jit_slab_size ? g_cf.jit_slab_size : JIT_BUF_SIZE;
    if (s_slab_shared) {
        if (s_slab_rx) {
            if (mprotect(g_cf.jit_slab_base, slab_sz, PROT_READ | PROT_WRITE) != 0) {
                cf_die(0, "mprotect(RW) failed: %s", strerror(errno));
            }
            s_slab_rx = 0;
        }
        s_write_on = 1;
        return;
    }
    if (mprotect(g_cf.jit_slab_base, slab_sz, PROT_READ | PROT_WRITE) != 0) {
        cf_die(0, "mprotect(RW) failed: %s", strerror(errno));
    }
    s_write_on = 1;
}

void cf_fabric_exec_enable(void) {
    if (s_output_only) return;
#if CF_ABI_DARWIN
    if (s_slab_is_mapjit) {
        pthread_jit_write_protect_np(1);
        s_write_on = 0;
        return;
    }
#endif
    size_t slab_sz = g_cf.jit_slab_size ? g_cf.jit_slab_size : JIT_BUF_SIZE;
    if (s_slab_shared) {
        if (!s_slab_rx) {
            if (mprotect(g_cf.jit_slab_base, slab_sz, PROT_READ | PROT_EXEC) != 0) {
                cf_die(0, "mprotect(RX) failed: %s", strerror(errno));
            }
            s_slab_rx = 1;
        }
        s_write_on = 0;
        return;
    }
    if (mprotect(g_cf.jit_slab_base, slab_sz, PROT_READ | PROT_EXEC) != 0) {
        cf_die(0, "mprotect(RX) failed: %s", strerror(errno));
    }
    s_write_on = 0;
}

void cf_fabric_flush_icache(void *ptr, size_t len) {
    if (s_output_only) return;
#if defined(_WIN32)
    cf_win_flush_icache(ptr, len);
#elif CF_ABI_DARWIN && (defined(__aarch64__) || defined(__riscv))
    /* Split I/D caches: the written range has to be invalidated, and Darwin's
     * call is the platform one.  It is declared by <libkern/OSCacheControl.h>
     * above for a native build and by the virtual <unistd.h> for a
     * CFabric-compiled one. */
    sys_icache_invalidate(ptr, len);
#elif defined(__aarch64__) || defined(__riscv)
    __builtin___clear_cache((char *)ptr, (char *)ptr + len);
#else
    (void)ptr;
    (void)len;
#endif
}

uint32_t cf_jit_capacity(void) {
    /* jit_buf is the slab base for the CLI and for link mode, but an advanced
     * cursor in library mode (cf_compile keeps earlier functions live by moving
     * the cursor forward).  The emitters index from jit_buf, so what they may
     * write is whatever is left to the end of the slab. */
    if (!g_cf.jit_slab_base || !g_cf.jit_buf) return JIT_BUF_SIZE;
    uint32_t slab_size = g_cf.jit_slab_size ? g_cf.jit_slab_size : JIT_BUF_SIZE;
    size_t off = (size_t)(g_cf.jit_buf - g_cf.jit_slab_base);
    if (off >= (size_t)slab_size) return 0;
    return (uint32_t)((size_t)slab_size - off);
}

uint32_t cf_grow_object_buffer(uint32_t used, uint32_t additional) {
    uint32_t capacity = cf_jit_capacity();
    uint64_t required = (uint64_t)used + additional;
    if (required <= capacity) return capacity;
    if (!(g_cf.cli_flags & CLI_HOSTED_OBJ) || g_cf.lib_mode || cf_link_active() ||
        s_slab_shared || !g_cf.jit_slab_base || g_cf.jit_buf != g_cf.jit_slab_base ||
        g_cf.jit_slab_cur != g_cf.jit_slab_base || used > capacity || required > INT32_MAX)
        return capacity;

    uint32_t next = capacity;
    while (next < required) next = next <= INT32_MAX / 2 ? next * 2 : INT32_MAX;
    /* Standalone object instructions carry relocations and can move as bytes. */
    void *buffer = mmap(NULL, next, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (buffer == MAP_FAILED) return capacity;
    memcpy(buffer, g_cf.jit_buf, used);
    munmap(g_cf.jit_slab_base, g_cf.jit_slab_size);
#if CF_ABI_DARWIN
    if (s_slab_is_mapjit) {
        pthread_jit_write_protect_np(1);
        s_slab_is_mapjit = 0;
    }
#endif
    g_cf.jit_slab_base = g_cf.jit_slab_cur = g_cf.jit_buf = buffer;
    g_cf.jit_slab_size = next;
    return next;
}

int64_t cf_now_ns(void) {
#if defined(__APPLE__)
    uint64_t t = mach_absolute_time();
    return (int64_t)((t * g_timebase.numer) / g_timebase.denom);
#elif defined(_WIN32)
    return cf_win_now_ns();
#else
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + (int64_t)ts.tv_nsec;
#endif
}

/* ============================================================================
 * Fork-Join Parallel Loop Runtime (zero malloc, zero dependency)
 *
 * The frontend lowers an eligible `for` loop into an outlined core
 *     void __cf_par_N(int64 chunk, int64 nchunks, void *ctx)
 * and a call here. Workers pull chunk indices from a shared counter so that a
 * slower efficiency core cannot stall the performance cores on a static split,
 * and the calling thread participates as a worker to save one spawn.
 * ============================================================================ */
#define CF_PAR_MAX_THREADS  64
bool cf_par_trace;
static int s_par_cap;     /* 0 = use all online CPUs */

void cf_set_par_threads(int n) { s_par_cap = (n > 0) ? n : 0; }

int cf_hw_threads(void) {
    static int s_cached = 0;
    if (s_par_cap > 0) return s_par_cap;
    if (s_cached > 0) return s_cached;
#ifdef _WIN32
    long n = cf_win_hw_threads();
#else
    long n = sysconf(_SC_NPROCESSORS_ONLN);
#endif
    s_cached = (n > 0) ? (int)n : 4;
    if (s_cached > CF_PAR_MAX_THREADS) s_cached = CF_PAR_MAX_THREADS;
    return s_cached;
}

#define CF_PAR_SOURCE(...) __VA_ARGS__
#include "parallel_dispatch.inc"
#undef CF_PAR_SOURCE

/* ---- Rust panic unwinding (eager/thread boundary handlers) ---- */
static void *cf_panic_jbs[256];
static int cf_panic_sp;

void cf_panic_register(void *jb) {
    if (cf_panic_sp < 256) cf_panic_jbs[cf_panic_sp++] = jb;
}

void cf_panic_unregister(void *jb) {
    while (cf_panic_sp > 0 && cf_panic_jbs[cf_panic_sp - 1] != jb) cf_panic_sp--;
    if (cf_panic_sp > 0) cf_panic_sp--;
}

/* Optimizer barrier: taking the address in an extern call forces
 * preceding stores to the pointed-to frame to materialize. */
void cf_rust_barrier(void *p) { (void)p; }

/* Collect a numeric range into a Vec handle field. Done in C because
 * the equivalent IR loop lags one iteration behind under flop
 * promotion of the iterator state slots. Items are <= 8 bytes.
 * The buffer struct mirror must match CfRtBuf in buf_core.c. */
typedef struct {
    unsigned char *data;
    size_t len;
    size_t cap;
    size_t elem_size;
} CfRustBufMirror;

void cf_rust_collect_range(void *field, size_t elem_size,
                           unsigned long long lo, unsigned long long hi,
                           int incl) {
    void **slot = (void **)field;
    if (!slot || !*slot) return;
    CfRustBufMirror *buf = (CfRustBufMirror *)*slot;
    unsigned long long v = lo;
    for (;;) {
        if (incl ? (v > hi) : (v >= hi)) break;
        if (buf->len + 1 > buf->cap) {
            size_t ncap = buf->cap ? buf->cap : 4u;
            while (ncap < buf->len + 1) ncap *= 2u;
            unsigned char *p =
                (unsigned char *)realloc(buf->data, ncap * buf->elem_size);
            if (!p) abort();
            buf->data = p;
            buf->cap = ncap;
        }
        memcpy(buf->data + buf->len * buf->elem_size, &v, elem_size);
        buf->len++;
        if (v == hi) break;
        v++;
    }
}

extern char **environ;

/* Heap-duplicate a C string (environ/getenv storage is libc-owned and
 * must never reach String drop glue). */
char *cf_rust_env_strdup(const char *s) {
    if (!s) return NULL;
    size_t n = strlen(s) + 1;
    char *p = (char *)malloc(n);
    if (p) memcpy(p, s, n);
    return p;
}

/* Runtime CPU feature detection backing std::is_x86_feature_detected!
 * and std::is_aarch64_feature_detected!. The feature name is the macro's
 * string literal; unknown or unsupported features report false. */
int cf_rust_cpu_feature(const char *name) {
    if (!name) return 0;
#ifdef CF_X86_CPU_BUILTINS
    __builtin_cpu_init();
    if (!strcmp(name, "sse")) return __builtin_cpu_supports("sse") ? 1 : 0;
    if (!strcmp(name, "sse2")) return __builtin_cpu_supports("sse2") ? 1 : 0;
    if (!strcmp(name, "sse3")) return __builtin_cpu_supports("sse3") ? 1 : 0;
    if (!strcmp(name, "ssse3")) return __builtin_cpu_supports("ssse3") ? 1 : 0;
    if (!strcmp(name, "sse4.1")) return __builtin_cpu_supports("sse4.1") ? 1 : 0;
    if (!strcmp(name, "sse4.2")) return __builtin_cpu_supports("sse4.2") ? 1 : 0;
    if (!strcmp(name, "sse4a")) return __builtin_cpu_supports("sse4a") ? 1 : 0;
    if (!strcmp(name, "avx")) return __builtin_cpu_supports("avx") ? 1 : 0;
    if (!strcmp(name, "avx2")) return __builtin_cpu_supports("avx2") ? 1 : 0;
    if (!strcmp(name, "avx512f")) return __builtin_cpu_supports("avx512f") ? 1 : 0;
    if (!strcmp(name, "avx512bw")) return __builtin_cpu_supports("avx512bw") ? 1 : 0;
    if (!strcmp(name, "avx512cd")) return __builtin_cpu_supports("avx512cd") ? 1 : 0;
    if (!strcmp(name, "avx512dq")) return __builtin_cpu_supports("avx512dq") ? 1 : 0;
    if (!strcmp(name, "avx512vl")) return __builtin_cpu_supports("avx512vl") ? 1 : 0;
    if (!strcmp(name, "fma")) return __builtin_cpu_supports("fma") ? 1 : 0;
    if (!strcmp(name, "bmi1")) return __builtin_cpu_supports("bmi") ? 1 : 0;
    if (!strcmp(name, "bmi2")) return __builtin_cpu_supports("bmi2") ? 1 : 0;
    if (!strcmp(name, "popcnt")) return __builtin_cpu_supports("popcnt") ? 1 : 0;
    if (!strcmp(name, "lzcnt")) return __builtin_cpu_supports("lzcnt") ? 1 : 0;
    if (!strcmp(name, "movbe")) return __builtin_cpu_supports("movbe") ? 1 : 0;
    if (!strcmp(name, "aes")) return __builtin_cpu_supports("aes") ? 1 : 0;
    if (!strcmp(name, "pclmulqdq")) return __builtin_cpu_supports("pclmul") ? 1 : 0;
    if (!strcmp(name, "rdrand")) return __builtin_cpu_supports("rdrnd") ? 1 : 0;
    if (!strcmp(name, "rdseed")) return __builtin_cpu_supports("rdseed") ? 1 : 0;
    if (!strcmp(name, "sha")) return __builtin_cpu_supports("sha") ? 1 : 0;
    if (!strcmp(name, "f16c")) return __builtin_cpu_supports("f16c") ? 1 : 0;
    if (!strcmp(name, "adx")) return __builtin_cpu_supports("adx") ? 1 : 0;
    /* Clang does not accept cmpxchg16b as a cpu_supports feature. */
    if (!strcmp(name, "cmpxchg16b")) {
        unsigned eax, ebx, ecx, edx;
        return __get_cpuid(1, &eax, &ebx, &ecx, &edx) && (ecx & bit_CMPXCHG16B);
    }
    if (!strcmp(name, "xsave")) return __builtin_cpu_supports("xsave") ? 1 : 0;
    return 0;
#elif defined(__aarch64__)
    if (!strcmp(name, "neon") || !strcmp(name, "asimd") ||
        !strcmp(name, "fp"))
        return 1;
    return 0;
#else
    return 0;
#endif
}

/* Collect environment entries as (key, value) char* pairs into a Vec
 * handle field (element size 16: two pointers). Buffer manipulation
 * mirrors CfRtBuf in buf_core.c (see CfRustBufMirror below). */
void cf_rust_env_collect(void *field) {
    if (!field || !environ) return;
    void **slot = (void **)field;
    if (!*slot) return;
    CfRustBufMirror *buf = (CfRustBufMirror *)*slot;
    for (char **ep = environ; *ep; ep++) {
        const char *eq = strchr(*ep, '=');
        if (!eq) continue;
        size_t klen = (size_t)(eq - *ep);
        const char *vstr = eq + 1;
        char *key = (char *)malloc(klen + 1);
        if (!key) continue;
        memcpy(key, *ep, klen);
        key[klen] = '\0';
        char *val = cf_rust_env_strdup(vstr);
        if (!val) { free(key); continue; }
        struct { const char *ptr; size_t len; } pair[2];
        pair[0].ptr = key;
        pair[0].len = klen;
        pair[1].ptr = val;
        pair[1].len = strlen(vstr);
        if (buf->len + 1 > buf->cap) {
            size_t ncap = buf->cap ? buf->cap : 4u;
            while (ncap < buf->len + 1) ncap *= 2u;
            unsigned char *p =
                (unsigned char *)realloc(buf->data, ncap * buf->elem_size);
            if (!p) { free(key); free(val); continue; }
            buf->data = p;
            buf->cap = ncap;
        }
        memcpy(buf->data + buf->len * buf->elem_size, pair, 32);
        buf->len++;
    }
}

/* Append raw bytes to a Vec<u8> handle field (cf_vec_init already
 * called by the lowering). Mirror layout CfRustBufMirror above. */
void cf_rust_vec_from_bytes(void *field, const char *data, size_t len) {
    if (!field || !data || !len) return;
    void **slot = (void **)field;
    if (!*slot) return;
    CfRustBufMirror *buf = (CfRustBufMirror *)*slot;
    size_t esz = buf->elem_size ? buf->elem_size : 1;
    if (buf->len + len > buf->cap) {
        size_t ncap = buf->cap ? buf->cap : 16;
        while (ncap < buf->len + len) ncap *= 2u;
        unsigned char *p =
            (unsigned char *)realloc(buf->data, ncap * esz);
        if (!p) return;
        buf->data = p;
        buf->cap = ncap;
    }
    memcpy(buf->data + buf->len * esz, data, len * esz);
    buf->len += len;
}

/* Guest argv access (std::env::args) and process spawning
 * (std::process::Command). JIT mode: cfabric's main registers the
 * guest argv[0]=input file + prog_args before entering guest code.
 * Standalone mode: fall back to the process's own argv. */
static int cf_rust_guest_argc_v = 0;
static char **cf_rust_guest_argv_v = NULL;

void cf_rust_set_guest_args(int argc, char **argv) {
    cf_rust_guest_argc_v = argc;
    cf_rust_guest_argv_v = argv;
}

#if defined(__APPLE__)
extern int _NSGetArgc(void);
extern char ***_NSGetArgv(void);
#elif defined(__linux__)
static char *cf_rust_proc_cmdline[256];
static int cf_rust_proc_cmdline_count = -1;
static void cf_rust_load_proc_cmdline(void) {
    if (cf_rust_proc_cmdline_count >= 0) return;
    cf_rust_proc_cmdline_count = 0;
    FILE *f = fopen("/proc/self/cmdline", "rb");
    if (!f) return;
    static char buf[65536];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    if (!n) return;
    buf[n] = '\0';
    size_t start = 0;
    for (size_t i = 0; i <= n && cf_rust_proc_cmdline_count < 256; i++) {
        if (i == n || buf[i] == '\0') {
            if (i > start) {
                size_t len = i - start + 1;
                char *copy = (char *)malloc(len);
                if (copy) {
                    memcpy(copy, buf + start, len);
                    cf_rust_proc_cmdline[cf_rust_proc_cmdline_count++] = copy;
                }
            }
            start = i + 1;
        }
    }
}
#endif


#if defined(__APPLE__)
extern int sysctl(int *, unsigned int, void *, size_t *, void *, size_t);
static char *cf_rust_sysctl_argv[256];
static int cf_rust_sysctl_argc = -1;
static void cf_rust_load_sysctl_args(void) {
    if (cf_rust_sysctl_argc >= 0) return;
    cf_rust_sysctl_argc = 0;
    int mib[3] = { 1 /*CTL_KERN*/, 49 /*KERN_PROCARGS2*/, getpid() };
    size_t len = 0;
    if (sysctl(mib, 3, NULL, &len, NULL, 0) < 0 || !len) return;
    char *buf = (char *)malloc(len);
    if (!buf) return;
    if (sysctl(mib, 3, buf, &len, NULL, 0) < 0) { free(buf); return; }
    int argc = 0;
    memcpy(&argc, buf, sizeof(int));
    const char *p = buf + sizeof(int);
    const char *end = buf + len;
    /* Layout: [argc][argv0][padding][exec-path dup][argv1..][env..] */
    while (p < end && cf_rust_sysctl_argc < argc &&
           cf_rust_sysctl_argc < 256) {
        while (p < end && *p == '\0') p++;
        if (p >= end || !*p) break;
        size_t sl = strlen(p) + 1;
        if (cf_rust_sysctl_argc == 1 && p + sl < end &&
            strcmp(p, cf_rust_sysctl_argv[0]) == 0) {
            /* duplicated exec-path copy: skip it */
            p += sl;
            continue;
        }
        char *copy = (char *)malloc(sl);
        if (!copy) break;
        memcpy(copy, p, sl);
        cf_rust_sysctl_argv[cf_rust_sysctl_argc++] = copy;
        p += sl;
    }
    free(buf);
}
#endif

int cf_rust_guest_argc(void) {
    if (cf_rust_guest_argv_v) return cf_rust_guest_argc_v;
#if defined(__APPLE__)
    cf_rust_load_sysctl_args();
    return cf_rust_sysctl_argc;
#elif defined(__linux__)
    cf_rust_load_proc_cmdline();
    return cf_rust_proc_cmdline_count;
#else
    return 0;
#endif
}

const char *cf_rust_guest_arg(int i) {
    if (i < 0 || i >= cf_rust_guest_argc()) return NULL;
    if (cf_rust_guest_argv_v) return cf_rust_guest_argv_v[i];
#if defined(__APPLE__)
    cf_rust_load_sysctl_args();
    return (i < cf_rust_sysctl_argc) ? cf_rust_sysctl_argv[i] : NULL;
#elif defined(__linux__)
    return cf_rust_proc_cmdline[i];
#else
    return NULL;
#endif
}

typedef struct CfRustCommand {
    char *prog;
    char **argv;
    size_t argc;
    size_t cap;
} CfRustCommand;

static char *cf_rust_dup_range(const char *s, size_t len) {
    char *p = (char *)malloc(len + 1);
    if (!p) return NULL;
    if (s && len) memcpy(p, s, len);
    p[len] = '\0';
    return p;
}

void *cf_rust_command_new(const char *prog, size_t len) {
    CfRustCommand *cmd = (CfRustCommand *)calloc(1, sizeof(CfRustCommand));
    if (!cmd) return NULL;
    cmd->prog = cf_rust_dup_range(prog, len);
    cmd->cap = 4;
    cmd->argv = (char **)calloc(cmd->cap + 1, sizeof(char *));
    if (!cmd->argv || !cmd->prog) return NULL;
    cmd->argv[0] = cmd->prog;
    cmd->argc = 1;
    return cmd;
}

void cf_rust_command_arg(void *cmdp, const char *arg, size_t len) {
    CfRustCommand *cmd = (CfRustCommand *)cmdp;
    if (!cmd) return;
    if (cmd->argc + 1 >= cmd->cap) {
        size_t ncap = cmd->cap ? cmd->cap * 2 : 4;
        char **na = (char **)realloc(cmd->argv, (ncap + 1) * sizeof(char *));
        if (!na) return;
        cmd->argv = na;
        cmd->cap = ncap;
    }
    cmd->argv[cmd->argc] = cf_rust_dup_range(arg, len);
    cmd->argc++;
    cmd->argv[cmd->argc] = NULL;
}

static int cf_rust_buf_append(char **buf, size_t *len, size_t *cap,
                              const char *data, size_t n) {
    if (*len + n > *cap) {
        size_t ncap = *cap ? *cap : 256;
        while (ncap < *len + n) ncap *= 2;
        char *nb = (char *)realloc(*buf, ncap);
        if (!nb) return -1;
        *buf = nb;
        *cap = ncap;
    }
    memcpy(*buf + *len, data, n);
    *len += n;
    return 0;
}

int cf_rust_command_run(void *cmdp, int *status, char **out, size_t *outlen,
                        char **err, size_t *errlen, int capture) {
    CfRustCommand *cmd = (CfRustCommand *)cmdp;
    if (!cmd || !cmd->prog) return -1;
    int outpipe[2] = { -1, -1 };
    int errpipe[2] = { -1, -1 };
    if (capture) {
        if (pipe(outpipe) < 0 || pipe(errpipe) < 0) return -1;
    }
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        if (capture) {
            dup2(outpipe[1], 1);
            dup2(errpipe[1], 2);
            close(outpipe[0]); close(outpipe[1]);
            close(errpipe[0]); close(errpipe[1]);
        }
        execvp(cmd->prog, cmd->argv);
        _exit(127);
    }
    char *obuf = NULL, *ebuf = NULL;
    size_t olen = 0, ocap = 0, elen = 0, ecap = 0;
    if (capture) {
        close(outpipe[1]);
        close(errpipe[1]);
        int fds[2] = { outpipe[0], errpipe[0] };
        int open_count = 2;
        while (open_count > 0) {
            struct pollfd pf[2];
            pf[0].fd = fds[0]; pf[0].events = POLLIN; pf[0].revents = 0;
            pf[1].fd = fds[1]; pf[1].events = POLLIN; pf[1].revents = 0;
            int r = poll(pf, 2, -1);
            if (r < 0) {
                if (errno == EINTR) continue;
                break;
            }
            for (int k = 0; k < 2; k++) {
                if (pf[k].fd < 0 || !pf[k].revents) continue;
                char chunk[8192];
                ssize_t n = read(pf[k].fd, chunk, sizeof(chunk));
                if (n > 0) {
                    if (k == 0)
                        cf_rust_buf_append(&obuf, &olen, &ocap, chunk, (size_t)n);
                    else
                        cf_rust_buf_append(&ebuf, &elen, &ecap, chunk, (size_t)n);
                } else {
                    close(pf[k].fd);
                    fds[k] = -1;
                    open_count--;
                }
            }
        }
    }
    int wst = 0;
    while (waitpid(pid, &wst, 0) < 0 && errno == EINTR) { }
    if (status) {
        if (WIFEXITED(wst)) *status = WEXITSTATUS(wst);
        else if (WIFSIGNALED(wst)) *status = 128 + WTERMSIG(wst);
        else *status = 1;
    }
    if (out) { *out = obuf; *outlen = olen; }
    if (err) { *err = ebuf; *errlen = elen; }
    return 0;
}

typedef struct CfRustChild {
    pid_t pid;
    int stdout_fd;
    int stderr_fd;
    int waited;
    int status;
} CfRustChild;

void *cf_rust_command_spawn(void *cmdp, int *out_fd, int *err_fd) {
    CfRustCommand *cmd = (CfRustCommand *)cmdp;
    if (!cmd || !cmd->prog) return NULL;
    int outp[2] = { -1, -1 }, errp[2] = { -1, -1 };
    if (pipe(outp) < 0) return NULL;
    if (pipe(errp) < 0) { close(outp[0]); close(outp[1]); return NULL; }
    pid_t pid = fork();
    if (pid < 0) {
        close(outp[0]); close(outp[1]);
        close(errp[0]); close(errp[1]);
        return NULL;
    }
    if (pid == 0) {
        dup2(outp[1], 1);
        dup2(errp[1], 2);
        close(outp[0]); close(outp[1]);
        close(errp[0]); close(errp[1]);
        execvp(cmd->prog, cmd->argv);
        _exit(127);
    }
    close(outp[1]);
    close(errp[1]);
    CfRustChild *ch = (CfRustChild *)calloc(1, sizeof(CfRustChild));
    if (!ch) {
        close(outp[0]); close(errp[0]);
        return NULL;
    }
    ch->pid = pid;
    ch->stdout_fd = outp[0];
    ch->stderr_fd = errp[0];
    if (out_fd) *out_fd = outp[0];
    if (err_fd) *err_fd = errp[0];
    return ch;
}

int cf_rust_child_wait(void *p) {
    CfRustChild *ch = (CfRustChild *)p;
    if (!ch) return 1;
    if (!ch->waited) {
        int st = 0;
        while (waitpid(ch->pid, &st, 0) < 0 && errno == EINTR) { }
        if (WIFEXITED(st)) ch->status = WEXITSTATUS(st);
        else if (WIFSIGNALED(st)) ch->status = 128 + WTERMSIG(st);
        else ch->status = 1;
        ch->waited = 1;
    }
    return ch->status;
}

int cf_rust_child_kill(void *p) {
    CfRustChild *ch = (CfRustChild *)p;
    if (!ch) return -1;
    return kill(ch->pid, SIGKILL);
}

int cf_rust_fd_isatty(int fd) {
    return fd >= 0 && isatty(fd) ? 1 : 0;
}

long cf_rust_fd_read(int fd, char *buf, size_t len) {
    if (fd < 0 || (!buf && len)) return -1;
    ssize_t n;
    do { n = read(fd, buf, len); } while (n < 0 && errno == EINTR);
    return (long)n;
}

int cf_rust_fd_read_all(int fd, char **out, size_t *outlen) {
    if (out) *out = NULL;
    if (outlen) *outlen = 0;
    if (fd < 0) return -1;
    char *buf = NULL;
    size_t len = 0, cap = 0;
    for (;;) {
        char chunk[4096];
        ssize_t n;
        do { n = read(fd, chunk, sizeof(chunk)); } while (n < 0 && errno == EINTR);
        if (n < 0) { free(buf); return -1; }
        if (n == 0) break;
        if (cf_rust_buf_append(&buf, &len, &cap, chunk, (size_t)n) < 0) {
            free(buf);
            return -1;
        }
    }
    if (out) *out = buf;
    if (outlen) *outlen = len;
    return 0;
}

int cf_rust_fs_read_file(const char *path, size_t pathlen,
                         char **out, size_t *outlen) {
    if (out) *out = NULL;
    if (outlen) *outlen = 0;
    char *p = cf_rust_dup_range(path, pathlen);
    if (!p) return -1;
    FILE *f = fopen(p, "rb");
    free(p);
    if (!f) return -1;
    size_t cap = 256, len = 0;
    char *buf = (char *)malloc(cap + 1);
    if (!buf) { fclose(f); return -1; }
    for (;;) {
        if (len + 4096 + 1 > cap) {
            size_t ncap = cap * 2;
            while (ncap < len + 4096 + 1) ncap *= 2;
            char *nb = (char *)realloc(buf, ncap + 1);
            if (!nb) { free(buf); fclose(f); return -1; }
            buf = nb; cap = ncap;
        }
        size_t n = fread(buf + len, 1, 4096, f);
        len += n;
        if (n < 4096) break;
    }
    if (ferror(f)) { free(buf); fclose(f); return -1; }
    fclose(f);
    buf[len] = '\0';
    if (out) *out = buf;
    if (outlen) *outlen = len;
    return 0;
}
void *cf_rust_file_open(const char *path, size_t pathlen, int create) {
    if (!path) return NULL;
    char *p = (char *)malloc(pathlen + 1);
    if (!p) return NULL;
    memcpy(p, path, pathlen);
    p[pathlen] = '\0';
    FILE *f = fopen(p, create ? "wb" : "rb");
    free(p);
    return (void *)f;
}
long cf_rust_file_read(void *f, char *buf, size_t len) {
    if (!f || !buf) return -1;
    return (long)fread(buf, 1, len, (FILE *)f);
}
long cf_rust_file_write(void *f, const char *buf, size_t len) {
    if (!f || (!buf && len)) return -1;
    return (long)fwrite(buf, 1, len, (FILE *)f);
}
void cf_rust_file_close(void *f) {
    if (f) fclose((FILE *)f);
}
int cf_rust_file_read_all(void *f, char **out, size_t *outlen) {
    if (out) *out = NULL;
    if (outlen) *outlen = 0;
    if (!f) return -1;
    FILE *fp = (FILE *)f;
    size_t cap = 4096, len = 0;
    char *buf = (char *)malloc(cap + 1);
    if (!buf) return -1;
    for (;;) {
        if (len + 4096 + 1 > cap) {
            size_t ncap = cap * 2;
            while (ncap < len + 4096 + 1) ncap *= 2;
            char *nb = (char *)realloc(buf, ncap + 1);
            if (!nb) { free(buf); return -1; }
            buf = nb; cap = ncap;
        }
        size_t n = fread(buf + len, 1, 4096, fp);
        len += n;
        if (n < 4096) break;
    }
    if (ferror(fp)) { free(buf); return -1; }
    buf[len] = '\0';
    if (out) *out = buf;
    if (outlen) *outlen = len;
    return 0;
}

typedef struct CfRustMetadata {
    uint64_t dev, ino, mode, nlink, uid, gid, size;
    int kind;
} CfRustMetadata;

static int cf_rust_mode_kind(unsigned int mode) {
    if (S_ISREG(mode)) return 1;
    if (S_ISDIR(mode)) return 2;
    if (S_ISLNK(mode)) return 3;
    if (S_ISFIFO(mode)) return 5;
    if (S_ISSOCK(mode)) return 6;
    if (S_ISBLK(mode)) return 7;
    if (S_ISCHR(mode)) return 8;
    return 4;
}

static CfRustMetadata *cf_rust_metadata_from_stat(const struct stat *st) {
    CfRustMetadata *md = (CfRustMetadata *)calloc(1, sizeof(CfRustMetadata));
    if (!md) return NULL;
    md->dev = (uint64_t)st->st_dev;
    md->ino = (uint64_t)st->st_ino;
    md->mode = (uint64_t)st->st_mode;
    md->nlink = (uint64_t)st->st_nlink;
    md->uid = (uint64_t)st->st_uid;
    md->gid = (uint64_t)st->st_gid;
    md->size = (uint64_t)st->st_size;
    md->kind = cf_rust_mode_kind(st->st_mode);
    return md;
}

void *cf_rust_metadata_new(const char *path, size_t len, int follow) {
    if (!path) return NULL;
    char *p = cf_rust_dup_range(path, len);
    if (!p) return NULL;
    struct stat st;
    int rc = follow ? stat(p, &st) : lstat(p, &st);
    free(p);
    if (rc != 0) return NULL;
    return cf_rust_metadata_from_stat(&st);
}

void *cf_rust_file_metadata(void *f) {
    if (!f) return NULL;
    struct stat st;
    if (fstat(fileno((FILE *)f), &st) != 0) return NULL;
    return cf_rust_metadata_from_stat(&st);
}

uint64_t cf_rust_metadata_field(void *m, int field) {
    CfRustMetadata *md = (CfRustMetadata *)m;
    if (!md) return 0;
    switch (field) {
    case 0: return md->dev;
    case 1: return md->ino;
    case 2: return md->size;
    case 3: return md->mode;
    case 4: return md->nlink;
    case 5: return md->uid;
    case 6: return md->gid;
    case 7: return md->size;
    default: return 0;
    }
}

int cf_rust_metadata_kind(void *m) {
    CfRustMetadata *md = (CfRustMetadata *)m;
    return md ? md->kind : 4;
}

typedef struct CfRustDirEntry {
    char *path;
    size_t path_len;
    size_t name_off;
    size_t name_len;
    uint64_t ino;
    int kind;
} CfRustDirEntry;

typedef struct CfRustReadDir {
    CfRustDirEntry *ents;
    size_t count;
    size_t cap;
    size_t next_pos;
} CfRustReadDir;

void *cf_rust_fs_read_dir(const char *path, size_t len) {
    if (!path) return NULL;
    char *p = cf_rust_dup_range(path, len);
    if (!p) return NULL;
    DIR *dir = opendir(p);
    if (!dir) { free(p); return NULL; }
    CfRustReadDir *rd = (CfRustReadDir *)calloc(1, sizeof(CfRustReadDir));
    if (!rd) { closedir(dir); free(p); return NULL; }
    size_t base_len = len;
    for (;;) {
        struct dirent *de = readdir(dir);
        if (!de) break;
        const char *nm = de->d_name;
        size_t nlen = strlen(nm);
        if ((nlen == 1 && nm[0] == '.') ||
            (nlen == 2 && nm[0] == '.' && nm[1] == '.'))
            continue;
        size_t sep = (base_len > 0 && p[base_len - 1] != '/') ? 1 : 0;
        size_t plen = base_len + sep + nlen;
        char *fp = (char *)malloc(plen + 1);
        if (!fp) continue;
        if (base_len) memcpy(fp, p, base_len);
        if (sep) fp[base_len] = '/';
        memcpy(fp + base_len + sep, nm, nlen);
        fp[plen] = '\0';
        if (rd->count == rd->cap) {
            size_t ncap = rd->cap ? rd->cap * 2 : 16;
            CfRustDirEntry *ne = (CfRustDirEntry *)realloc(rd->ents,
                                                           ncap * sizeof(*ne));
            if (!ne) { free(fp); continue; }
            rd->ents = ne;
            rd->cap = ncap;
        }
        CfRustDirEntry *e = &rd->ents[rd->count++];
        memset(e, 0, sizeof(*e));
        e->path = fp;
        e->path_len = plen;
        e->name_off = base_len + sep;
        e->name_len = nlen;
        struct stat st;
        if (lstat(fp, &st) == 0) {
            e->ino = (uint64_t)st.st_ino;
            e->kind = cf_rust_mode_kind(st.st_mode);
        } else {
#ifndef _WIN32
            e->ino = (uint64_t)de->d_ino;
#endif
            e->kind = 4;
        }
    }
    closedir(dir);
    free(p);
    return rd;
}

void *cf_rust_readdir_next(void *h) {
    CfRustReadDir *rd = (CfRustReadDir *)h;
    if (!rd || rd->next_pos >= rd->count) return NULL;
    return &rd->ents[rd->next_pos++];
}

void *cf_rust_readdir_nth(void *h, size_t idx) {
    CfRustReadDir *rd = (CfRustReadDir *)h;
    if (!rd || idx >= rd->count) return NULL;
    return &rd->ents[idx];
}

size_t cf_rust_readdir_len(void *h) {
    CfRustReadDir *rd = (CfRustReadDir *)h;
    return rd ? rd->count : 0;
}

int cf_rust_direntry_kind(void *e) {
    CfRustDirEntry *de = (CfRustDirEntry *)e;
    return de ? de->kind : 4;
}

uint64_t cf_rust_direntry_ino(void *e) {
    CfRustDirEntry *de = (CfRustDirEntry *)e;
    return de ? de->ino : 0;
}

char *cf_rust_direntry_path(void *e, size_t *out_len) {
    CfRustDirEntry *de = (CfRustDirEntry *)e;
    if (out_len) *out_len = de ? de->path_len : 0;
    return de ? de->path : NULL;
}

char *cf_rust_direntry_name(void *e, size_t *out_len) {
    CfRustDirEntry *de = (CfRustDirEntry *)e;
    if (!de) { if (out_len) *out_len = 0; return NULL; }
    if (out_len) *out_len = de->name_len;
    return de->path + de->name_off;
}

void *cf_rust_direntry_metadata(void *e, int follow) {
    CfRustDirEntry *de = (CfRustDirEntry *)e;
    if (!de) return NULL;
    return cf_rust_metadata_new(de->path, de->path_len, follow);
}

char *cf_rust_fs_canonicalize(const char *path, size_t len, size_t *out_len) {
    if (out_len) *out_len = 0;
    if (!path) return NULL;
    char *p = cf_rust_dup_range(path, len);
    if (!p) return NULL;
    char *rp = realpath(p, NULL);
    free(p);
    if (!rp) return NULL;
    if (out_len) *out_len = strlen(rp);
    return rp;
}

/* Decode one UTF-8 step at s[i]. Returns the number of bytes consumed
 * (for invalid input, the maximal invalid subsequence consumed) and sets
 * *valid. Shared by validation and lossy replacement. */
static size_t cf_utf8_step(const unsigned char *s, size_t len, size_t i,
                           int *valid) {
    unsigned char c = s[i];
    *valid = 1;
    if (c < 0x80) return 1;
    size_t need = 0;
    unsigned char lo = 0x80, hi = 0xBF;
    if (c >= 0xC2 && c <= 0xDF) {
        need = 1;
    } else if (c == 0xE0) {
        need = 2; lo = 0xA0;
    } else if ((c >= 0xE1 && c <= 0xEC) ||
               (c >= 0xEE && c <= 0xEF)) {
        need = 2;
    } else if (c == 0xED) {
        need = 2; hi = 0x9F;
    } else if (c == 0xF0) {
        need = 3; lo = 0x90;
    } else if (c >= 0xF1 && c <= 0xF3) {
        need = 3;
    } else if (c == 0xF4) {
        need = 3; hi = 0x8F;
    }
    if (!need) {
        *valid = 0;
        return 1;
    }
    size_t matched = 0;
    if (i + 1 < len) {
        unsigned char c1 = s[i + 1];
        if (c1 >= lo && c1 <= hi) {
            matched = 1;
            while (matched < need) {
                size_t pos = i + 1 + matched;
                if (pos >= len) break;
                unsigned char cn = s[pos];
                if (cn < 0x80 || cn > 0xBF) break;
                matched++;
            }
        }
    }
    if (matched == need) return need + 1;
    *valid = 0;
    return 1 + matched;
}

int cf_rust_utf8_valid(const char *s, size_t len) {
    if (!s) return len == 0;
    const unsigned char *u = (const unsigned char *)s;
    size_t i = 0;
    while (i < len) {
        int valid = 0;
        size_t n = cf_utf8_step(u, len, i, &valid);
        if (!valid) return 0;
        i += n;
    }
    return 1;
}

int cf_rust_utf8_check(const char *s, size_t len, size_t *valid_up_to,
                       int *error_len) {
    if (valid_up_to) *valid_up_to = 0;
    if (error_len) *error_len = 0;
    if (!s) len = 0;
    const unsigned char *u = (const unsigned char *)s;
    size_t i = 0;
    while (i < len) {
        int valid = 0;
        size_t n = cf_utf8_step(u, len, i, &valid);
        if (!valid) {
            if (valid_up_to) *valid_up_to = i;
            unsigned char c = u[i];
            bool valid_lead = (c >= 0xC2 && c <= 0xDF) || c == 0xE0 ||
                              (c >= 0xE1 && c <= 0xEC) || c == 0xED ||
                              (c >= 0xEE && c <= 0xEF) || c == 0xF0 ||
                              (c >= 0xF1 && c <= 0xF3) || c == 0xF4;
            int el = (valid_lead && i + n >= len) ? -1 : (int)n;
            if (error_len) *error_len = el;
            return 0;
        }
        i += n;
    }
    if (valid_up_to) *valid_up_to = len;
    if (error_len) *error_len = -1;
    return 1;
}

char *cf_rust_bytes_dup(const char *s, size_t len) {
    char *out = (char *)malloc(len + 1);
    if (!out) return NULL;
    if (len && s) memcpy(out, s, len);
    out[len] = '\0';
    return out;
}

/* Rust String::from_utf8_lossy / OsString::to_string_lossy conversion.
 * Copies validated UTF-8 and replaces each maximal invalid subsequence
 * with U+FFFD (EF BF BD). The returned buffer is malloc-owned and
 * NUL-terminated; *out_len receives the byte length. */
char *cf_rust_utf8_lossy(const char *s, size_t len, size_t *out_len) {
    if (out_len) *out_len = 0;
    if (!s) len = 0;
    if (len > ((size_t)-1 - 1) / 3) return NULL;
    char *out = (char *)malloc(len * 3 + 1);
    if (!out) return NULL;
    static const unsigned char repl[3] = { 0xEF, 0xBF, 0xBD };
    const unsigned char *u = (const unsigned char *)s;
    size_t i = 0, o = 0;
    while (i < len) {
        int valid = 0;
        size_t n = cf_utf8_step(u, len, i, &valid);
        if (valid) {
            memcpy(out + o, s + i, n);
            o += n;
        } else {
            memcpy(out + o, repl, 3);
            o += 3;
        }
        i += n;
    }
    out[o] = '\0';
    if (out_len) *out_len = o;
    return out;
}

static size_t cf_utf8_decode_cp(const unsigned char *s, size_t len, size_t i,
                                uint32_t *out) {
    if (i >= len) { *out = 0; return 0; }
    unsigned char c = s[i];
    if (c < 0x80) { *out = c; return 1; }
    size_t n;
    uint32_t cp;
    if ((c & 0xE0) == 0xC0) { n = 2; cp = c & 0x1F; }
    else if ((c & 0xF0) == 0xE0) { n = 3; cp = c & 0x0F; }
    else if ((c & 0xF8) == 0xF0) { n = 4; cp = c & 0x07; }
    else { *out = 0; return 1; }
    if (i + n > len) { *out = 0; return 1; }
    for (size_t k = 1; k < n; k++) {
        unsigned char b = s[i + k];
        if ((b & 0xC0) != 0x80) { *out = 0; return 1; }
        cp = (cp << 6) | (b & 0x3F);
    }
    *out = cp;
    return n;
}
static int cf_rust_char_is_ws(uint32_t cp) {
    return (cp >= 0x09 && cp <= 0x0D) || cp == 0x20 || cp == 0x85 ||
           cp == 0xA0 || cp == 0x1680 || (cp >= 0x2000 && cp <= 0x200A) ||
           cp == 0x2028 || cp == 0x2029 || cp == 0x202F || cp == 0x205F ||
           cp == 0x3000;
}
char *cf_rust_str_trim(const char *s, size_t len, int mode, size_t *out_len) {
    if (out_len) *out_len = 0;
    if (!s) len = 0;
    const unsigned char *u = (const unsigned char *)s;
    size_t start = 0, end = len;
    if (mode != 2) {
        while (start < end) {
            uint32_t cp = 0;
            size_t n = cf_utf8_decode_cp(u, len, start, &cp);
            if (!n || !cf_rust_char_is_ws(cp)) break;
            start += n;
        }
    }
    if (mode != 1) {
        while (end > start) {
            size_t st = end - 1;
            int guard = 0;
            while (st > start && guard < 3 && (u[st] & 0xC0) == 0x80) {
                st--;
                guard++;
            }
            uint32_t cp = 0;
            size_t n = cf_utf8_decode_cp(u, len, st, &cp);
            if (!n || st + n != end || !cf_rust_char_is_ws(cp)) break;
            end = st;
        }
    }
    size_t n = end - start;
    if (out_len) *out_len = n;
    return (char *)(s + start);
}

int cf_rust_str_next_word(const char *s, size_t len, size_t pos,
                          size_t *start, size_t *end) {
    if (start) *start = 0;
    if (end) *end = 0;
    if (!s) return 0;
    const unsigned char *u = (const unsigned char *)s;
    while (pos < len) {
        uint32_t cp = 0;
        size_t n = cf_utf8_decode_cp(u, len, pos, &cp);
        if (!n) return 0;
        if (!cf_rust_char_is_ws(cp)) {
            size_t st = pos;
            while (pos < len) {
                n = cf_utf8_decode_cp(u, len, pos, &cp);
                if (!n || cf_rust_char_is_ws(cp)) break;
                pos += n;
            }
            if (start) *start = st;
            if (end) *end = pos;
            return 1;
        }
        pos += n;
    }
    return 0;
}
size_t cf_rust_str_count_words(const char *s, size_t len) {
    size_t pos = 0, st = 0, en = 0, count = 0;
    while (cf_rust_str_next_word(s, len, pos, &st, &en)) { count++; pos = en; }
    return count;
}
static bool cf_rust_debug_cp_printable(uint32_t cp) {
    if (cp == 0x20) return true;
    if (cp < 0x20 || (cp >= 0x7f && cp <= 0xa0)) return false;
    if (cf_rust_char_is_ws(cp)) return false;
    if (cp >= 0xd800 && cp <= 0xdfff) return false;
    if (cp >= 0xe000 && cp <= 0xf8ff) return false;
    if ((cp & 0xFFFE) == 0xFFFE) return false;
    if (cp >= 0xf0000 && cp <= 0xffffd) return false;
    if (cp >= 0x100000 && cp <= 0x10fffd) return false;
    if (cp == 0xad || cp == 0x61c || cp == 0x6dd || cp == 0x70f ||
        (cp >= 0x600 && cp <= 0x605) || (cp >= 0x890 && cp <= 0x891) ||
        cp == 0x8e2 || cp == 0x180e || (cp >= 0x200b && cp <= 0x200f) ||
        (cp >= 0x202a && cp <= 0x202e) || (cp >= 0x2060 && cp <= 0x2064) ||
        (cp >= 0x2066 && cp <= 0x206f) || cp == 0xfeff ||
        (cp >= 0xfff9 && cp <= 0xfffb) || cp == 0x110bd || cp == 0x110cd ||
        (cp >= 0x13430 && cp <= 0x1343f) || (cp >= 0x1bca0 && cp <= 0x1bca3) ||
        (cp >= 0x1d173 && cp <= 0x1d17a) || cp == 0xe0001 ||
        (cp >= 0xe0020 && cp <= 0xe007f)) return false;
    if ((cp >= 0x0300 && cp <= 0x036f) || (cp >= 0x0483 && cp <= 0x0489) ||
        (cp >= 0x0591 && cp <= 0x05bd) || cp == 0x05bf ||
        (cp >= 0x05c1 && cp <= 0x05c2) || (cp >= 0x05c4 && cp <= 0x05c5) ||
        cp == 0x05c7 || (cp >= 0x0610 && cp <= 0x061a) ||
        (cp >= 0x064b && cp <= 0x065f) || cp == 0x0670 ||
        (cp >= 0x06d6 && cp <= 0x06dc) || (cp >= 0x06df && cp <= 0x06e4) ||
        (cp >= 0x06e7 && cp <= 0x06e8) || (cp >= 0x06ea && cp <= 0x06ed) ||
        (cp >= 0x1ab0 && cp <= 0x1aff) || (cp >= 0x1dc0 && cp <= 0x1dff) ||
        (cp >= 0x20d0 && cp <= 0x20ff) || (cp >= 0xfe00 && cp <= 0xfe0f) ||
        (cp >= 0xfe20 && cp <= 0xfe2f) || (cp >= 0xe0100 && cp <= 0xe01ef))
        return false;
    return true;
}
static size_t cf_rust_debug_utf8(uint32_t cp, char *out) {
    if (cp < 0x80) { out[0] = (char)cp; return 1; }
    if (cp < 0x800) { out[0] = (char)(0xC0 | (cp >> 6)); out[1] = (char)(0x80 | (cp & 0x3F)); return 2; }
    if (cp < 0x10000) { out[0] = (char)(0xE0 | (cp >> 12)); out[1] = (char)(0x80 | ((cp >> 6) & 0x3F)); out[2] = (char)(0x80 | (cp & 0x3F)); return 3; }
    out[0] = (char)(0xF0 | (cp >> 18)); out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
    out[2] = (char)(0x80 | ((cp >> 6) & 0x3F)); out[3] = (char)(0x80 | (cp & 0x3F));
    return 4;
}
static size_t cf_rust_debug_u_esc(uint32_t cp, char *out) {
    static const char hex[] = "0123456789abcdef";
    char digits[8];
    int n = 0;
    if (cp == 0) digits[n++] = '0';
    while (cp) { digits[n++] = hex[cp & 0xF]; cp >>= 4; }
    size_t o = 0;
    out[o++] = '\\'; out[o++] = 'u'; out[o++] = '{';
    while (n) out[o++] = digits[--n];
    out[o++] = '}';
    return o;
}
static size_t cf_rust_debug_esc_cp(uint32_t cp, char quote, char *out) {
    if (cp == '\\') { out[0] = '\\'; out[1] = '\\'; return 2; }
    if (cp == (uint32_t)(unsigned char)quote) { out[0] = '\\'; out[1] = quote; return 2; }
    if (cp == '\t') { out[0] = '\\'; out[1] = 't'; return 2; }
    if (cp == '\r') { out[0] = '\\'; out[1] = 'r'; return 2; }
    if (cp == '\n') { out[0] = '\\'; out[1] = 'n'; return 2; }
    if (cp == 0) { out[0] = '\\'; out[1] = '0'; return 2; }
    if (cf_rust_debug_cp_printable(cp)) return cf_rust_debug_utf8(cp, out);
    return cf_rust_debug_u_esc(cp, out);
}
int cf_rust_debug_escape_char(uint32_t cp, char *out) {
    if (!out) return 0;
    return (int)cf_rust_debug_esc_cp(cp, '\'', out);
}
char *cf_rust_str_debug_escape(const char *s, size_t len, size_t *out_len) {
    if (out_len) *out_len = 0;
    if (!s) len = 0;
    if (len > ((size_t)-1 - 1) / 10) return 0;
    char *out = (char *)malloc(len * 10 + 1);
    if (!out) return 0;
    const unsigned char *u = (const unsigned char *)s;
    size_t i = 0, o = 0;
    while (i < len) {
        uint32_t cp = 0;
        size_t n = cf_utf8_decode_cp(u, len, i, &cp);
        if (!n) break;
        if (n == 1 && u[i] >= 0x80) cp = 0xFFFD;
        o += cf_rust_debug_esc_cp(cp, '"', out + o);
        i += n;
    }
    out[o] = '\0';
    if (out_len) *out_len = o;
    return out;
}
char *cf_rust_str_trim_pat(const char *s, size_t len, const char *pat,
                           size_t plen, int mode, size_t *out_len) {
    if (out_len) *out_len = 0;
    if (!s) len = 0;
    if (!pat) plen = 0;
    size_t start = 0, end = len;
    if (plen > 0) {
        if (mode != 2) {
            while (end - start >= plen && memcmp(s + start, pat, plen) == 0)
                start += plen;
        }
        if (mode != 1) {
            while (end - start >= plen && memcmp(s + end - plen, pat, plen) == 0)
                end -= plen;
        }
    }
    if (out_len) *out_len = end - start;
    return (char *)(s + start);
}
long long cf_rust_str_find(const char *s, size_t len, const char *needle,
                           size_t nlen, int from_end) {
    if (!s) len = 0;
    if (!needle) nlen = 0;
    if (nlen == 0) return from_end ? (long long)len : 0;
    if (nlen > len) return -1;
    if (from_end) {
        for (size_t i = len - nlen + 1; i-- > 0;) {
            if (memcmp(s + i, needle, nlen) == 0) return (long long)i;
        }
        return -1;
    }
    for (size_t i = 0; i + nlen <= len; i++) {
        if (memcmp(s + i, needle, nlen) == 0) return (long long)i;
    }
    return -1;
}
int cf_rust_str_split_next(const char *s, size_t len, const char *sep,
                           size_t seplen, int from_end, size_t *cursor,
                           size_t *phase, int *flags, size_t *out_start,
                           size_t *out_end) {
    if (flags && (*flags & 2)) return 0;
    if (!s) len = 0;
    if (!sep) seplen = 0;
    if (seplen == 0) {
        if (!from_end) {
            if (!phase || *phase == 0) {
                if (phase) *phase = 1;
                if (cursor) *cursor = 0;
                if (out_start) *out_start = 0;
                if (out_end) *out_end = 0;
                return 1;
            }
            size_t cur = cursor ? *cursor : 0;
            if (cur < len) {
                unsigned char c = (unsigned char)s[cur];
                size_t n = c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
                if (cur + n > len) n = len - cur;
                if (out_start) *out_start = cur;
                if (out_end) *out_end = cur + n;
                if (cursor) *cursor = cur + n;
                return 1;
            }
            if (flags) *flags |= 2;
            if (out_start) *out_start = len;
            if (out_end) *out_end = len;
            return 1;
        }
        if (!phase || *phase == 0) {
            if (phase) *phase = 1;
            if (cursor) *cursor = len;
            if (out_start) *out_start = len;
            if (out_end) *out_end = len;
            return 1;
        }
        {
            size_t cur = cursor ? *cursor : len;
            if (cur > 0) {
                size_t start = cur - 1;
                while (start > 0 &&
                       (((unsigned char)s[start] & 0xC0u) == 0x80u))
                    start--;
                if (out_start) *out_start = start;
                if (out_end) *out_end = cur;
                if (cursor) *cursor = start;
                return 1;
            }
            if (flags) *flags |= 2;
            if (out_start) *out_start = 0;
            if (out_end) *out_end = 0;
            return 1;
        }
    }
    if (!from_end) {
        size_t cur = cursor ? *cursor : 0;
        if (cur > len) return 0;
        for (size_t i = cur; i + seplen <= len; i++) {
            if (memcmp(s + i, sep, seplen) == 0) {
                if (out_start) *out_start = cur;
                if (out_end) *out_end = i;
                if (cursor) *cursor = i + seplen;
                return 1;
            }
        }
        if (out_start) *out_start = cur;
        if (out_end) *out_end = len;
        if (cursor) *cursor = len + 1;
        if (flags) *flags |= 2;
        return 1;
    }
    {
        size_t cur = cursor ? *cursor : len;
        if (cur > len) return 0;
        int found = 0;
        size_t at = 0;
        if (cur >= seplen) {
            for (size_t i = cur - seplen + 1; i-- > 0;) {
                if (memcmp(s + i, sep, seplen) == 0) {
                    at = i;
                    found = 1;
                    break;
                }
            }
        }
        if (found) {
            if (out_start) *out_start = at + seplen;
            if (out_end) *out_end = cur;
            if (cursor) *cursor = at;
            return 1;
        }
        if (out_start) *out_start = 0;
        if (out_end) *out_end = cur;
        if (flags) *flags |= 2;
        return 1;
    }
}
int cf_rust_str_matches_at(const char *s, size_t len, const char *needle,
                           size_t nlen, size_t pos) {
    if (!s || !needle || pos > len || nlen > len - pos) return 0;
    return memcmp(s + pos, needle, nlen) == 0;
}
char *cf_rust_str_replace(const char *s, size_t len, const char *from,
                          size_t flen, const char *to, size_t tlen,
                          size_t *out_len) {
    if (out_len) *out_len = 0;
    if (!s) len = 0;
    if (!from) flen = 0;
    if (!to) tlen = 0;
    size_t cap = len + 1;
    if (flen && tlen > flen) cap = len + (len / flen + 1) * (tlen - flen) + 1;
    if (cap > ((size_t)-1 - 1) / 2) return 0;
    char *out = (char *)malloc(cap ? cap : 1);
    if (!out) return 0;
    size_t o = 0, i = 0;
    if (flen == 0) {
        memcpy(out, s, len);
        o = len;
    } else {
        while (i < len) {
            if (i + flen <= len && memcmp(s + i, from, flen) == 0) {
                if (o + tlen + 1 > cap) {
                    size_t ncap = (o + tlen + 1) * 2;
                    char *nb = (char *)realloc(out, ncap);
                    if (!nb) { free(out); return 0; }
                    out = nb; cap = ncap;
                }
                if (tlen) memcpy(out + o, to, tlen);
                o += tlen;
                i += flen;
            } else {
                if (o + 2 > cap) {
                    size_t ncap = cap * 2;
                    char *nb = (char *)realloc(out, ncap);
                    if (!nb) { free(out); return 0; }
                    out = nb; cap = ncap;
                }
                out[o++] = s[i++];
            }
        }
    }
    out[o] = '\0';
    if (out_len) *out_len = o;
    return out;
}
char *cf_rust_str_case(const char *s, size_t len, int upper, size_t *out_len) {
    if (out_len) *out_len = 0;
    if (!s) len = 0;
    char *out = (char *)malloc(len + 1);
    if (!out) return 0;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (upper) { if (c >= 'a' && c <= 'z') c = (unsigned char)(c - 32); }
        else { if (c >= 'A' && c <= 'Z') c = (unsigned char)(c + 32); }
        out[i] = (char)c;
    }
    out[len] = '\0';
    if (out_len) *out_len = len;
    return out;
}
int cf_rust_fs_write(const char *path, size_t pathlen, const char *data,
                     size_t len) {
    if (!path) return -1;
    char *p = (char *)malloc(pathlen + 1);
    if (!p) return -1;
    memcpy(p, path, pathlen);
    p[pathlen] = '\0';
    FILE *f = fopen(p, "wb");
    free(p);
    if (!f) return -1;
    int ok = 0;
    if (len && fwrite(data, 1, len, f) != len) ok = -1;
    if (fclose(f) != 0) ok = -1;
    return ok;
}
int cf_rust_fs_remove(const char *path, size_t pathlen) {
    if (!path) return -1;
    char *p = (char *)malloc(pathlen + 1);
    if (!p) return -1;
    memcpy(p, path, pathlen);
    p[pathlen] = '\0';
    int rc = remove(p);
    free(p);
    return rc;
}
int cf_rust_path_exists(const char *path, size_t pathlen, int kind) {
    if (!path) return 0;
    char *p = (char *)malloc(pathlen + 1);
    if (!p) return 0;
    memcpy(p, path, pathlen);
    p[pathlen] = '\0';
    FILE *f = fopen(p, "rb");
    free(p);
    if (!f) return 0;
    if (kind == 0) { fclose(f); return 1; }
    (void)fgetc(f);
    int isdir = ferror(f) ? 1 : 0;
    fclose(f);
    if (kind == 2) return isdir;
    if (kind == 1) return isdir ? 0 : 1;
    return 1;
}
int cf_rust_path_part(const char *s, size_t len, int kind,
                       size_t *out_start, size_t *out_end) {
    if (!s) len = 0;
    if (kind == 0 || kind == 2) {
        size_t end = len;
        while (end > 0 && s[end - 1] == '/') end--;
        if (end == 0) return 0;
        size_t start = end;
        while (start > 0 && s[start - 1] != '/') start--;
        size_t clen = end - start;
        if ((clen == 1 && s[start] == '.') ||
            (clen == 2 && s[start] == '.' && s[start + 1] == '.'))
            return 0;
        if (kind == 0) {
            if (out_start) *out_start = start;
            if (out_end) *out_end = end;
            return 1;
        }
        size_t dot = end;
        for (size_t i = end; i > start; i--) {
            if (s[i - 1] == '.') { dot = i - 1; break; }
        }
        if (dot == end || dot == start) return 0;
        if (out_start) *out_start = dot + 1;
        if (out_end) *out_end = end;
        return 1;
    }
    if (len == 0) return 0;
    size_t end = len;
    while (end > 0 && s[end - 1] == '/') end--;
    if (end == 0) return 0;
    size_t start = end;
    while (start > 0 && s[start - 1] != '/') start--;
    if (start == 0) {
        if (out_start) *out_start = 0;
        if (out_end) *out_end = 0;
        return 1;
    }
    size_t plen = start;
    while (plen > 1 && s[plen - 1] == '/') plen--;
    if (out_start) *out_start = 0;
    if (out_end) *out_end = plen;
    return 1;
}
char *cf_rust_path_join(const char *a, size_t alen, const char *b,
                        size_t blen, size_t *out_len) {
    if (out_len) *out_len = 0;
    if (!a) alen = 0;
    if (!b) blen = 0;
    size_t total;
    int sep = 0;
    if (blen > 0 && b[0] == '/') {
        total = blen;
    } else if (alen == 0) {
        total = blen;
    } else {
        sep = a[alen - 1] != '/';
        total = alen + (size_t)sep + blen;
    }
    char *out = (char *)malloc(total + 1);
    if (!out) return 0;
    size_t o = 0;
    if (blen > 0 && b[0] == '/') {
        memcpy(out, b, blen);
        o = blen;
    } else if (alen == 0) {
        if (blen) memcpy(out, b, blen);
        o = blen;
    } else {
        memcpy(out, a, alen);
        o = alen;
        if (sep) out[o++] = '/';
        if (blen) memcpy(out + o, b, blen);
        o += blen;
    }
    out[o] = 0;
    if (out_len) *out_len = o;
    return out;
}
char *cf_rust_path_with_extension(const char *s, size_t len,
                                  const char *ext, size_t elen,
                                  size_t *out_len, int *ok) {
    if (ok) *ok = 0;
    if (out_len) *out_len = len;
    if (!s) len = 0;
    if (!ext) elen = 0;
    size_t end = len;
    while (end > 0 && s[end - 1] == '/') end--;
    int has_name = 0;
    size_t start = 0, base_end = len;
    if (end > 0) {
        start = end;
        while (start > 0 && s[start - 1] != '/') start--;
        size_t clen = end - start;
        if (!((clen == 1 && s[start] == '.') ||
              (clen == 2 && s[start] == '.' && s[start + 1] == '.'))) {
            has_name = 1;
            size_t dot = end;
            for (size_t i = end; i > start; i--) {
                if (s[i - 1] == '.') { dot = i - 1; break; }
            }
            base_end = (dot < end && dot > start) ? dot : end;
        }
    }
    size_t newlen = has_name ? base_end + (elen ? elen + 1 : 0) : len;
    char *out = (char *)malloc(newlen + 1);
    if (!out) return 0;
    if (!has_name) {
        if (len) memcpy(out, s, len);
        out[len] = 0;
        if (out_len) *out_len = len;
        return out;
    }
    if (base_end) memcpy(out, s, base_end);
    size_t o = base_end;
    if (elen) {
        out[o++] = '.';
        memcpy(out + o, ext, elen);
        o += elen;
    }
    out[o] = 0;
    if (out_len) *out_len = o;
    if (ok) *ok = 1;
    return out;
}
int cf_rust_path_pop_len(const char *s, size_t len, size_t *out_len) {
    if (out_len) *out_len = len;
    if (!s || len == 0) return 0;
    size_t end = len;
    while (end > 0 && s[end - 1] == '/') end--;
    if (end == 0) return 0;
    size_t start = end;
    while (start > 0 && s[start - 1] != '/') start--;
    size_t plen = 0;
    if (start > 0) {
        plen = start;
        while (plen > 1 && s[plen - 1] == '/') plen--;
    }
    if (out_len) *out_len = plen;
    return 1;
}
long cf_rust_read_line(void *strp) {
    if (!strp) return -1;
    char *line = NULL;
    size_t cap = 0;
    ssize_t n = getline(&line, &cap, stdin);
    if (n < 0) { free(line); return 0; }
    char **slot = (char **)strp;
    size_t *lenp = (size_t *)((char *)strp + 8);
    char *old = *slot;
    size_t oldlen = old ? *lenp : 0;
    char *nb = (char *)malloc(oldlen + (size_t)n + 1);
    if (!nb) { free(line); return -1; }
    if (old && oldlen) memcpy(nb, old, oldlen);
    memcpy(nb + oldlen, line, (size_t)n);
    nb[oldlen + (size_t)n] = '\0';
    *slot = nb;
    *lenp = oldlen + (size_t)n;
    free(line);
    return (long)n;
}

int cf_rust_char_encode(uint32_t cp, unsigned char *out) {
    if (!out) return 0;
    if (cp <= 0x7f) { out[0] = (unsigned char)cp; return 1; }
    if (cp <= 0x7ff) {
        out[0] = (unsigned char)(0xc0 | (cp >> 6));
        out[1] = (unsigned char)(0x80 | (cp & 0x3f));
        return 2;
    }
    if (cp <= 0xffff) {
        out[0] = (unsigned char)(0xe0 | (cp >> 12));
        out[1] = (unsigned char)(0x80 | ((cp >> 6) & 0x3f));
        out[2] = (unsigned char)(0x80 | (cp & 0x3f));
        return 3;
    }
    out[0] = (unsigned char)(0xf0 | (cp >> 18));
    out[1] = (unsigned char)(0x80 | ((cp >> 12) & 0x3f));
    out[2] = (unsigned char)(0x80 | ((cp >> 6) & 0x3f));
    out[3] = (unsigned char)(0x80 | (cp & 0x3f));
    return 4;
}

long cf_rust_fd_write(int fd, const char *ptr, size_t len) {
    if (fd == 1) fflush(stdout);
    size_t done = 0;
    while (done < len) {
        ssize_t n = write(fd, ptr + done, len - done);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        done += (size_t)n;
    }
    return (long)done;
}

/* Rust f64 Display formatting into a caller buffer (no NUL guarantee
 * needed beyond strlen use); returns length written. Rust spells NaN
 * as "NaN" where %g gives "nan". */
long cf_rust_fmt_f64(char *buf, double v) {
    if (v != v) {
        buf[0] = 'N'; buf[1] = 'a'; buf[2] = 'N'; buf[3] = '\0';
        return 3;
    }
    return snprintf(buf, 64, "%g", v);
}
long cf_rust_fmt_f32(char *buf, float v) {
    return cf_rust_fmt_f64(buf, (double)v);
}

static void cf_rust_panic_finish(int line, const char *kind, const char *msg,
                                  size_t len) {
    if (msg && len)
        fprintf(stderr, "%s at line %d: %.*s\n",
                kind, line, (int)len, msg);
    else if (line > 0)
        fprintf(stderr, "%s at line %d\n", kind, line);
    /* line 0 with no message is panic propagation during unwind cleanup:
     * the original panic already printed its message. */
    fflush(stderr);
    if (cf_panic_sp > 0) {
        void *jb = cf_panic_jbs[--cf_panic_sp];
        longjmp(*(jmp_buf *)jb, 1);
    }
    fflush(stdout);
    exit(1);
}

void cf_rust_panic(int line) {
    cf_rust_panic_finish(line, "panicked", NULL, 0);
}

void cf_rust_panic_msg(int line, const char *msg, size_t len) {
    cf_rust_panic_finish(line, "panicked", msg, len);
}

void cf_rust_assert_msg(int line, const char *msg, size_t len) {
    cf_rust_panic_finish(line, "assertion failed", msg, len);
}


void cf_diagnostic_begin(CfDiagnosticStage stage, const char *path) {
    cf_link_result->stage = stage;
    cf_link_result->path = path;
    cf_link_result->reported = false;
}

void cf_diagnostic_report(const char *path, int line, const char *message) {
    if (!cf_link_result->handler) return;
    CfDiagnostic d = {cf_link_result->stage, path ? path : cf_link_result->path,
                      line > 0 ? line : 0, message};
    cf_link_result->reported = true;
    cf_link_result->handler(&d, cf_link_result->user);
}

int cf_diagnostic_finish(int rc) {
    if (rc && !cf_link_result->reported)
        cf_diagnostic_report(NULL, 0, g_cf.last_err);
    cf_link_result->path = NULL;
    return rc;
}

void cf_die(int line, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    const char *path = g_cf.diagnostic_file;
    int location = line;
    if (line > 0) {
        int first = 0;
        const char *region = g_cf.diagnostic_file ? NULL : cf_diag_region_find(line, &first);
        int n;
        if (region) {
            path = region;
            location = line - first + 1;
            n = snprintf(g_cf.last_err, sizeof(g_cf.last_err), "cfabric: %s:%d: ",
                         region, line - first + 1);
        } else {
            n = g_cf.diagnostic_file ?
                snprintf(g_cf.last_err, sizeof(g_cf.last_err), "cfabric: %s:%d: ", g_cf.diagnostic_file, line) :
                snprintf(g_cf.last_err, sizeof(g_cf.last_err), "cfabric: line %d: ", line);
        }
        if (n < 0) n = 0;
        if ((size_t)n < sizeof(g_cf.last_err)) {
            vsnprintf(g_cf.last_err + n, sizeof(g_cf.last_err) - (size_t)n, fmt, ap);
        }
    } else {
        int n = snprintf(g_cf.last_err, sizeof(g_cf.last_err), "cfabric: ");
        if (n < 0) n = 0;
        if ((size_t)n < sizeof(g_cf.last_err)) {
            vsnprintf(g_cf.last_err + n, sizeof(g_cf.last_err) - (size_t)n, fmt, ap);
        }
    }
    va_end(ap);
    cf_diagnostic_report(path, location, g_cf.last_err);
    g_cf.diagnostic_file = NULL;

    if (g_cf.lib_mode) {
        /* An error raised while the emitter holds the slab writable would
         * otherwise unwind past cf_fabric_exec_enable(), leaving the whole
         * mapping write-only (Linux: no PROT_EXEC, so the next call into any
         * already-compiled function faults; Darwin: the MAP_JIT toggle left
         * off, i.e. a W^X violation).  Put it back before unwinding. */
        if (s_write_on) cf_fabric_exec_enable();
        longjmp(g_cf.err_jmpbuf, 1);
    }
    if (!cf_diag_on_die(path, location, g_cf.last_err))
        fprintf(stderr, "%s\n", g_cf.last_err);
    exit(1);
}

void cf_add_include_dir(const char *dir) {
    static size_t capacity;
    if (g_cf.inc_dir_count == capacity) {
        size_t next = capacity ? capacity * 2 : 8;
        if (next > INT32_MAX || next > SIZE_MAX / sizeof(*g_cf.inc_dirs))
            cf_die(0, "too many include search paths");
        char **dirs = realloc(g_cf.inc_dirs, next * sizeof(*dirs));
        if (!dirs) cf_die(0, "cannot grow include search paths");
        g_cf.inc_dirs = dirs;
        capacity = next;
    }
    char *copy = strdup(dir);
    if (!copy) cf_die(0, "cannot save include search path");
    g_cf.inc_dirs[g_cf.inc_dir_count++] = copy;
}

static void *load_glib_library(bool gobject, int line) {
    cf_safe_check_load(gobject ? "libgobject" : "libglib");
    const char *setting = gobject ? "CFABRIC_GOBJECT" : "CFABRIC_GLIB";
    const char *library = gobject ? "GObject" : "GLib";
    const char *path = cf_safe_getenv(setting);
    if (path && *path) {
        void *handle = dlopen(path, RTLD_LAZY | RTLD_GLOBAL);
        if (!handle) cf_die(line, "cannot load %s from '%s': %s", library, path, dlerror());
        return handle;
    }
#ifdef __APPLE__
    const char *names[] = {
        gobject ? "libgobject-2.0.0.dylib" : "libglib-2.0.0.dylib",
        gobject ? "/opt/homebrew/lib/libgobject-2.0.0.dylib" : "/opt/homebrew/lib/libglib-2.0.0.dylib",
    };
#else
    const char *names[] = {
        gobject ? "libgobject-2.0.so.0" : "libglib-2.0.so.0",
        gobject ? "libgobject-2.0.so" : "libglib-2.0.so",
    };
#endif
    for (size_t i = 0; i < sizeof(names) / sizeof(*names); i++) {
        void *handle = dlopen(names[i], RTLD_LAZY | RTLD_GLOBAL);
        if (handle) return handle;
    }
    cf_die(line, "%s is required for this call; set %s to its shared library", library, setting);
}

void cf_load_host_runtime_libraries(uint32_t libraries, int line) {
    if (libraries & CF_RUNTIME_GLIB) cf_safe_check_load("libglib");
    if (libraries & CF_RUNTIME_GOBJECT) cf_safe_check_load("libgobject");
    static void *glib, *gobject;
    if ((libraries & CF_RUNTIME_GLIB) && !glib) glib = load_glib_library(false, line);
    if ((libraries & CF_RUNTIME_GOBJECT) && !gobject) gobject = load_glib_library(true, line);
}

void cf_load_runtime_libraries(uint32_t libraries, int line) {
    if ((g_cf.cli_flags & (CLI_HOSTED | CLI_VERILOG | CLI_BARE_METAL)) ||
        g_cf.target_arch != HOST_ARCH || g_cf.target_os != HOST_OS) return;
    cf_load_host_runtime_libraries(libraries, line);
}

/* Host symbol bindings. The resolver below consults this table first, so a
 * symbol registered here shadows libc and dlsym. The compiler itself uses it to
 * bind a CORE capability's compiled code by name; a library user can bind any
 * function pointer. */
int cf_add_symbol(const char *name, void *addr) {
    if (!name || !addr || strlen(name) >= CF_IDENT_SIZE) return -1;
    for (uint32_t i = 0; i < g_cf.user_sym_count; i++) {
        if (strcmp(g_cf.user_syms[i].name, name) == 0) {
            g_cf.user_syms[i].addr = addr;
            return 0;
        }
    }
    if (g_cf.user_sym_count >= MAX_USER_SYMS) return -1;
    strcpy(g_cf.user_syms[g_cf.user_sym_count].name, name);
    g_cf.user_syms[g_cf.user_sym_count].addr = addr;
    g_cf.user_sym_count++;
    return 0;
}

static void *cf_resolve_internal(const char *name, int loud) {
    /* 0. Link mode: only the program's *own* symbols may bind at emit time.
     *
     * Binding to the host here is wrong for a multi-translation-unit program: a
     * reference to a symbol that a *later* translation unit defines would bind
     * to the host's copy of that name instead, and the link would silently mix
     * two programs.  Self-hosting CFabric is what exposed it -- every cf_*
     * internal resolved to the running compiler's own copy, so the JIT'd
     * compiler shared the host's g_cf and overwrote the host's code.
     *
     * Everything not yet published becomes a relocation, and cf_link_finalize()
     * resolves it from the link table, falling back to the host for libc.  A
     * miss here is therefore normal, not an error, so nothing is printed. */
    if (cf_link_active() && !cf_link_resolving()) {
        return cf_link_lookup(name);
    }

    /* 1. Check host-registered symbols from cf_add_symbol() */
    for (uint32_t i = 0; i < g_cf.user_sym_count; i++) {
        if (strcmp(g_cf.user_syms[i].name, name) == 0) {
            return g_cf.user_syms[i].addr;
        }
    }
    /* 2. Fast pre-bound table for common libc functions (avoids cold dlsym overhead!) */
    if (strcmp(name, "printf")   == 0) return (void *)(uintptr_t)&printf;
    if (strcmp(name, "fprintf")  == 0) return (void *)(uintptr_t)&fprintf;
    if (strcmp(name, "snprintf") == 0) return (void *)(uintptr_t)&snprintf;
    if (strcmp(name, "puts")     == 0) return (void *)(uintptr_t)&puts;
    if (strcmp(name, "putchar")  == 0) return (void *)(uintptr_t)&putchar;
    if (strcmp(name, "malloc")   == 0) return (void *)(uintptr_t)&malloc;
    if (strcmp(name, "calloc")   == 0) return (void *)(uintptr_t)&calloc;
    if (strcmp(name, "realloc")  == 0) return (void *)(uintptr_t)&realloc;
    if (strcmp(name, "free")     == 0) return (void *)(uintptr_t)&free;
    if (strcmp(name, "getenv")   == 0) return (void *)(uintptr_t)&getenv;
    if (strcmp(name, "memcpy")   == 0) return (void *)(uintptr_t)&memcpy;
    if (strcmp(name, "memmove")  == 0) return (void *)(uintptr_t)&memmove;
    if (strcmp(name, "memset")   == 0) return (void *)(uintptr_t)&memset;
    if (strcmp(name, "memcmp")   == 0) return (void *)(uintptr_t)&memcmp;
    if (strcmp(name, "strlen")   == 0) return (void *)(uintptr_t)&strlen;
    if (strcmp(name, "strcmp")   == 0) return (void *)(uintptr_t)&strcmp;
    /* Darwin binds the standard streams under their libc-specific names. */
#ifndef _MSC_VER
    if (strcmp(name, "stdin")    == 0) return (void *)(uintptr_t)&stdin;
    if (strcmp(name, "stdout")   == 0) return (void *)(uintptr_t)&stdout;
    /* Support JIT sources that declare errno as an extern variable. */
    if (strcmp(name, "errno") == 0) return (void *)(uintptr_t)&errno;
    if (strcmp(name, "stderr")   == 0) return (void *)(uintptr_t)&stderr;
#endif
    if (strcmp(name, "fopen")    == 0) return (void *)(uintptr_t)&fopen;
    if (strcmp(name, "fread")    == 0) return (void *)(uintptr_t)&fread;
    if (strcmp(name, "fwrite")   == 0) return (void *)(uintptr_t)&fwrite;
    if (strcmp(name, "fclose")   == 0) return (void *)(uintptr_t)&fclose;
    /* Bind the libc entry points selected by the same headers as the layout. */
    if (strcmp(name, "stat")     == 0) return (void *)(uintptr_t)&stat;
    if (strcmp(name, "fstat")    == 0) return (void *)(uintptr_t)&fstat;
    if (strcmp(name, "readdir")  == 0) return (void *)(uintptr_t)&readdir;
    if (strcmp(name, "signal")   == 0) return (void *)(uintptr_t)&signal;
    if (strcmp(name, "exit")     == 0) return (void *)(uintptr_t)&exit;
    if (strcmp(name, "atexit")   == 0) return (void *)(uintptr_t)&atexit;
    if (strcmp(name, "cf_run_parallel") == 0) return (void *)(uintptr_t)&cf_run_parallel;
    if (strcmp(name, "cf_rust_barrier") == 0) return (void *)(uintptr_t)&cf_rust_barrier;
    if (strcmp(name, "cf_rust_cpu_feature") == 0) return (void *)(uintptr_t)&cf_rust_cpu_feature;
    if (strcmp(name, "cf_rust_env_collect") == 0) return (void *)(uintptr_t)&cf_rust_env_collect;
    if (strcmp(name, "cf_rust_env_strdup") == 0) return (void *)(uintptr_t)&cf_rust_env_strdup;
    if (strcmp(name, "cf_rust_vec_from_bytes") == 0) return (void *)(uintptr_t)&cf_rust_vec_from_bytes;
    if (strcmp(name, "cf_rust_guest_argc") == 0) return (void *)(uintptr_t)&cf_rust_guest_argc;
    if (strcmp(name, "cf_rust_guest_arg") == 0) return (void *)(uintptr_t)&cf_rust_guest_arg;
    if (strcmp(name, "cf_rust_command_new") == 0) return (void *)(uintptr_t)&cf_rust_command_new;
    if (strcmp(name, "cf_rust_command_arg") == 0) return (void *)(uintptr_t)&cf_rust_command_arg;
    if (strcmp(name, "cf_rust_command_run") == 0) return (void *)(uintptr_t)&cf_rust_command_run;
    if (strcmp(name, "cf_rust_command_spawn") == 0) return (void *)(uintptr_t)&cf_rust_command_spawn;
    if (strcmp(name, "cf_rust_child_wait") == 0) return (void *)(uintptr_t)&cf_rust_child_wait;
    if (strcmp(name, "cf_rust_child_kill") == 0) return (void *)(uintptr_t)&cf_rust_child_kill;
    if (strcmp(name, "cf_rust_fd_isatty") == 0) return (void *)(uintptr_t)&cf_rust_fd_isatty;
    if (strcmp(name, "cf_rust_fd_read") == 0) return (void *)(uintptr_t)&cf_rust_fd_read;
    if (strcmp(name, "cf_rust_fd_read_all") == 0) return (void *)(uintptr_t)&cf_rust_fd_read_all;
    if (strcmp(name, "cf_rust_metadata_new") == 0) return (void *)(uintptr_t)&cf_rust_metadata_new;
    if (strcmp(name, "cf_rust_file_metadata") == 0) return (void *)(uintptr_t)&cf_rust_file_metadata;
    if (strcmp(name, "cf_rust_metadata_field") == 0) return (void *)(uintptr_t)&cf_rust_metadata_field;
    if (strcmp(name, "cf_rust_metadata_kind") == 0) return (void *)(uintptr_t)&cf_rust_metadata_kind;
    if (strcmp(name, "cf_rust_fs_read_dir") == 0) return (void *)(uintptr_t)&cf_rust_fs_read_dir;
    if (strcmp(name, "cf_rust_readdir_next") == 0) return (void *)(uintptr_t)&cf_rust_readdir_next;
    if (strcmp(name, "cf_rust_readdir_nth") == 0) return (void *)(uintptr_t)&cf_rust_readdir_nth;
    if (strcmp(name, "cf_rust_readdir_len") == 0) return (void *)(uintptr_t)&cf_rust_readdir_len;
    if (strcmp(name, "cf_rust_direntry_kind") == 0) return (void *)(uintptr_t)&cf_rust_direntry_kind;
    if (strcmp(name, "cf_rust_direntry_ino") == 0) return (void *)(uintptr_t)&cf_rust_direntry_ino;
    if (strcmp(name, "cf_rust_direntry_path") == 0) return (void *)(uintptr_t)&cf_rust_direntry_path;
    if (strcmp(name, "cf_rust_direntry_name") == 0) return (void *)(uintptr_t)&cf_rust_direntry_name;
    if (strcmp(name, "cf_rust_direntry_metadata") == 0) return (void *)(uintptr_t)&cf_rust_direntry_metadata;
    if (strcmp(name, "cf_rust_fs_canonicalize") == 0) return (void *)(uintptr_t)&cf_rust_fs_canonicalize;
    if (strcmp(name, "cf_rust_char_encode") == 0) return (void *)(uintptr_t)&cf_rust_char_encode;
    if (strcmp(name, "cf_rust_utf8_valid") == 0) return (void *)(uintptr_t)&cf_rust_utf8_valid;
    if (strcmp(name, "cf_rust_utf8_check") == 0) return (void *)(uintptr_t)&cf_rust_utf8_check;
    if (strcmp(name, "cf_rust_bytes_dup") == 0) return (void *)(uintptr_t)&cf_rust_bytes_dup;
    if (strcmp(name, "cf_rust_utf8_lossy") == 0) return (void *)(uintptr_t)&cf_rust_utf8_lossy;
    if (strcmp(name, "cf_rust_fd_write") == 0) return (void *)(uintptr_t)&cf_rust_fd_write;
    if (strcmp(name, "cf_rust_fs_read_file") == 0) return (void *)(uintptr_t)&cf_rust_fs_read_file;
    if (strcmp(name, "cf_rust_file_open") == 0) return (void *)(uintptr_t)&cf_rust_file_open;
    if (strcmp(name, "cf_rust_file_read") == 0) return (void *)(uintptr_t)&cf_rust_file_read;
    if (strcmp(name, "cf_rust_file_write") == 0) return (void *)(uintptr_t)&cf_rust_file_write;
    if (strcmp(name, "cf_rust_file_close") == 0) return (void *)(uintptr_t)&cf_rust_file_close;
    if (strcmp(name, "cf_rust_file_read_all") == 0) return (void *)(uintptr_t)&cf_rust_file_read_all;
    if (strcmp(name, "cf_rust_str_trim") == 0) return (void *)(uintptr_t)&cf_rust_str_trim;
    if (strcmp(name, "cf_rust_str_find") == 0) return (void *)(uintptr_t)&cf_rust_str_find;
    if (strcmp(name, "cf_rust_str_split_next") == 0) return (void *)(uintptr_t)&cf_rust_str_split_next;
    if (strcmp(name, "cf_rust_str_trim_pat") == 0) return (void *)(uintptr_t)&cf_rust_str_trim_pat;
    if (strcmp(name, "cf_rust_str_matches_at") == 0) return (void *)(uintptr_t)&cf_rust_str_matches_at;
    if (strcmp(name, "cf_rust_str_replace") == 0) return (void *)(uintptr_t)&cf_rust_str_replace;
    if (strcmp(name, "cf_rust_str_case") == 0) return (void *)(uintptr_t)&cf_rust_str_case;
    if (strcmp(name, "cf_rust_fs_write") == 0) return (void *)(uintptr_t)&cf_rust_fs_write;
    if (strcmp(name, "cf_rust_fs_remove") == 0) return (void *)(uintptr_t)&cf_rust_fs_remove;
    if (strcmp(name, "cf_rust_path_exists") == 0) return (void *)(uintptr_t)&cf_rust_path_exists;
    if (strcmp(name, "cf_rust_path_part") == 0) return (void *)(uintptr_t)&cf_rust_path_part;
    if (strcmp(name, "cf_rust_path_join") == 0) return (void *)(uintptr_t)&cf_rust_path_join;
    if (strcmp(name, "cf_rust_path_with_extension") == 0) return (void *)(uintptr_t)&cf_rust_path_with_extension;
    if (strcmp(name, "cf_rust_path_pop_len") == 0) return (void *)(uintptr_t)&cf_rust_path_pop_len;
    if (strcmp(name, "cf_rust_str_next_word") == 0) return (void *)(uintptr_t)&cf_rust_str_next_word;
    if (strcmp(name, "cf_rust_str_count_words") == 0) return (void *)(uintptr_t)&cf_rust_str_count_words;
    if (strcmp(name, "cf_rust_debug_escape_char") == 0) return (void *)(uintptr_t)&cf_rust_debug_escape_char;
    if (strcmp(name, "cf_rust_str_debug_escape") == 0) return (void *)(uintptr_t)&cf_rust_str_debug_escape;
    if (strcmp(name, "cf_rust_read_line") == 0) return (void *)(uintptr_t)&cf_rust_read_line;
    if (strcmp(name, "cf_rust_collect_range") == 0) return (void *)(uintptr_t)&cf_rust_collect_range;
    if (strcmp(name, "cf_rust_fmt_f64") == 0) return (void *)(uintptr_t)&cf_rust_fmt_f64;
    if (strcmp(name, "cf_rust_fmt_f32") == 0) return (void *)(uintptr_t)&cf_rust_fmt_f32;
    if (strcmp(name, "cf_rust_panic") == 0) return (void *)(uintptr_t)&cf_rust_panic;
    if (strcmp(name, "cf_rust_panic_msg") == 0) return (void *)(uintptr_t)&cf_rust_panic_msg;
    if (strcmp(name, "cf_rust_assert_msg") == 0) return (void *)(uintptr_t)&cf_rust_assert_msg;
    if (strcmp(name, "cf_panic_register") == 0) return (void *)(uintptr_t)&cf_panic_register;
    if (strcmp(name, "cf_panic_unregister") == 0) return (void *)(uintptr_t)&cf_panic_unregister;
#ifdef __APPLE__
    /* Foundation must register its classes even when libobjc is already
     * loaded by another JIT client. Keep its handle alive for generated code. */
    if (!g_cf.safe_mode && (g_cf.objc_mode || !strcmp(name, "objc_getClass") || !strcmp(name, "sel_registerName") ||
        !strcmp(name, "objc_msgSend") || !strcmp(name, "objc_autoreleasePoolPush") ||
        !strcmp(name, "objc_autoreleasePoolPop"))) {
        static void *foundation, *appkit, *webkit;
        if (g_cf.objc_appkit && !appkit)
            appkit = dlopen("/System/Library/Frameworks/AppKit.framework/AppKit", RTLD_LAZY | RTLD_LOCAL);
        if (g_cf.objc_webkit && !webkit)
            webkit = dlopen("/System/Library/Frameworks/WebKit.framework/WebKit", RTLD_LAZY | RTLD_LOCAL);
        if (!foundation)
            foundation = dlopen("/System/Library/Frameworks/Foundation.framework/Foundation",
                                RTLD_LAZY | RTLD_LOCAL);
        if (foundation) {
            void *symbol = dlsym(foundation, name);
            if (symbol) return symbol;
        }
    }
#endif
    /* 3. Dynamic lookup in host libc/libSystem/libm via dlsym */
    void *sym = dlsym(RTLD_DEFAULT, name);
    if (sym != NULL) {
        return sym;
    }
#ifdef __APPLE__
    if (!g_cf.safe_mode && !strcmp(name, "SecRandomCopyBytes")) {
        static void *security;
        if (!security)
            security = dlopen("/System/Library/Frameworks/Security.framework/Security",
                              RTLD_LAZY | RTLD_LOCAL);
        if (security) return dlsym(security, name);
    }
#endif
    /* Compiler-runtime helpers (__divti3, __fixunstfdi, ...) live in libgcc,
     * which the host binary may link statically, so RTLD_DEFAULT misses them.
     * libgcc exports only runtime helpers, so trying it for any "__*" name
     * that missed elsewhere is safe. */
    if (!g_cf.safe_mode && name[0] == '_' && name[1] == '_') {
        static void *libgcc;
        if (!libgcc) libgcc = dlopen("libgcc_s.so.1", RTLD_LAZY | RTLD_LOCAL);
        if (libgcc && (sym = dlsym(libgcc, name))) return sym;
    }
    if (loud) fprintf(stderr, "cf_resolve: MISS '%s'\n", name);
    return NULL;
}

void *cf_resolve_extern(const char *name) { return cf_resolve_internal(name, 1); }

/* Link mode: a miss is not (yet) an error -- a later translation unit may
 * define the symbol, so the reference is recorded as a relocation instead. */
void *cf_resolve_extern_quiet(const char *name) { return cf_resolve_internal(name, 0); }



/* ============================================================================
 * Multi-translation-unit link state (separate compilation)
 *
 * Each input is compiled on its own: its code is appended to the JIT slab at
 * g_cf.jit_base_off, its data to the arena at g_cf.data_base.  A reference to a
 * symbol that this TU neither defines nor finds in libc becomes a relocation
 * (an address immediate left at zero) and is patched once every TU
 * has published its symbols.
 * ========================================================================== */
#define CF_LINK_MAX_INITS  1024
/* Bucket count for the symbol index; a power of two so the hash can be masked. */
#define CF_LINK_HASH_BUCKETS CF_LINK_MAX_SYMS

typedef struct {
    char name[CF_IDENT_SIZE];
    uint32_t value;
    uint32_t body_value;  /* function body offset, TLS byte size, or zero for ordinary data */
    uint8_t is_code;
    uint8_t strong;
    const char *path; /* borrowed until definition checks finish */
} CfLinkSym;
typedef struct { uint32_t patch_off; char name[CF_IDENT_SIZE]; } CfLinkReloc;

struct CfLinkState {
    CfLinkSym   syms[CF_LINK_MAX_SYMS];
    uint32_t    sym_count;
    /* FNV-1a index over syms[]: sym_head[b] is entry index + 1 (0 = empty) and
     * sym_next chains entries that share a bucket.  Chains are prepended, so a
     * bucket lists indices in descending order and the *last* match is the
     * lowest index -- exactly what the linear scans below returned.  The index
     * lives in here on purpose: cf_link_begin()'s memset is its reset, so it
     * cannot outlive the table it describes. */
    uint32_t    sym_head[CF_LINK_HASH_BUCKETS];
    uint32_t    sym_next[CF_LINK_MAX_SYMS];
    uint32_t    sym_indexed;   /* entries already hashed */
    CfLinkReloc relocs[CF_LINK_MAX_RELOCS];
    uint32_t    reloc_count;
    uint32_t    inits[CF_LINK_MAX_INITS];
    uint32_t    init_count;
    uint32_t    data_end;      /* next free byte in the data arena */
    int         active, resolving;
    uint8_t    *code;
};

static CfLinkState *default_link_state;
static CfLinkState *link_state;

static CfLinkState *ensure_link_state(void) {
    if (!link_state) {
        if (!default_link_state) {
            default_link_state = calloc(1, sizeof(CfLinkState));
            if (!default_link_state) cf_die(0, "out of memory allocating link state");
        }
        link_state = default_link_state;
    }
    return link_state;
}

CfLinkState *cf_new_link_state(void) { return calloc(1, sizeof(CfLinkState)); }

CfLinkState *cf_select_link_state(CfLinkState *state) {
    CfLinkState *previous = ensure_link_state();
    link_state = state;
    return previous;
}

void cf_link_begin(void) {
    ensure_link_state();
    cf_x64_reset_fixups();
    g_cf.jit_unit_data = NULL;
    cf_retire_tls(g_cf.data_arena, DATA_ARENA_SIZE);
    /* A worker starts a fresh table for every scheduled TU. Entries are
     * overwritten on insertion, so only reset the index and live extents. */
    memset(link_state->sym_head, 0, sizeof(link_state->sym_head));
    link_state->sym_count = link_state->sym_indexed = 0;
    link_state->reloc_count = link_state->init_count = 0;
    link_state->data_end = 0;
    link_state->resolving = 0;
    link_state->active = 1;
    link_state->code = g_cf.jit_buf;
}

/* Leave link mode.  The symbol/reloc tables are deliberately kept (cf_link_get_fn
 * and friends read them after cf_link_files returns); only the mode bit is
 * cleared.  This must run on EVERY exit from cf_link_files -- including the
 * cf_die longjmp -- because cf_compile() keys four things off cf_link_active():
 * whether to restore W^X and flush the icache, which jit_base_off to start at,
 * whether an unresolved extern becomes a relocation or a direct dlsym, and
 * where OP_STR_ADDR resolves.  Leaving it set made a cf_compile() *after* a
 * link skip the W^X transition entirely, emit `blr` to address 0 for any
 * extern it could not resolve, and read string literals from the wrong place. */
void cf_link_end(void) { if (link_state) link_state->active = 0; }

int cf_link_active(void) { return link_state ? link_state->active : 0; }

uint32_t cf_link_data_end(void) { return link_state ? link_state->data_end : 0; }
uint32_t cf_link_reloc_count(void) { return link_state ? link_state->reloc_count : 0; }
void cf_link_set_data_end(uint32_t end) { ensure_link_state()->data_end = end; }

/* CF_LINK_TRACE gates a per-symbol trace, so it must not cost a getenv() per
 * symbol; read it once per process. */
static int link_trace_enabled(void) {
    static int cached = -1;
    if (cached < 0) cached = cf_safe_getenv("CF_LINK_TRACE") != NULL;
    return !cf_safe_enabled() && cached;
}

void cf_link_add_sym(const char *name, int is_code, uint32_t value, uint32_t body_value) {
    ensure_link_state();
    /* Dropping the symbol here used to be silent: the program's own definition
     * never entered the table, so a later reference fell through to the host
     * dlsym() and bound to whatever same-named libc/Host symbol existed -- or
     * was reported as undefined. */
    if (link_state->sym_count >= CF_LINK_MAX_SYMS)
        cf_die(0, "too many link symbols (max %d)", CF_LINK_MAX_SYMS);
    CfLinkSym *sy = &link_state->syms[link_state->sym_count++];
    memset(sy, 0, sizeof(*sy));
    snprintf(sy->name, sizeof(sy->name), "%s", name);
    sy->is_code = (uint8_t)(is_code ? 1 : 0);
    sy->value   = value;
    sy->body_value = body_value;
    if (link_trace_enabled()) fprintf(stderr, "sym %u %s %d %u\n", value, name, is_code, body_value);
}

static uint32_t link_hash(const char *s) {
    uint32_t h = 2166136261u;
    while (*s) {
        h ^= (uint8_t)*s++;
        h *= 16777619u;
    }
    return h;
}

/* Hash any symbols published since the previous lookup.  Lookups run during
 * emit, interleaved with the per-TU cf_link_add_sym() calls, so the index is
 * built lazily rather than at insert time. */
static void link_index_sync(void) {
    ensure_link_state();
    if (link_state->sym_indexed == link_state->sym_count) return;
    for (uint32_t i = link_state->sym_indexed; i < link_state->sym_count; i++) {
        uint32_t b = link_hash(link_state->syms[i].name) & (CF_LINK_HASH_BUCKETS - 1);
        link_state->sym_next[i] = link_state->sym_head[b];
        link_state->sym_head[b] = i + 1;
    }
    link_state->sym_indexed = link_state->sym_count;
}

void cf_link_definition(const char *path, int strong) {
    ensure_link_state();
    CfLinkSym *sym = &link_state->syms[link_state->sym_count - 1];
    sym->path = path;
    sym->strong = strong;
}

int cf_link_strong(uint32_t index) { ensure_link_state(); return link_state->syms[index].strong; }

/* Check the merged table after worker mappings have been released. */
void cf_link_check_definitions(void) {
    link_index_sync();
    for (uint32_t i = 0; i < link_state->sym_count; i++) {
        const CfLinkSym *a = &link_state->syms[i];
        for (uint32_t e = link_state->sym_next[i]; e; e = link_state->sym_next[e - 1]) {
            const CfLinkSym *b = &link_state->syms[e - 1];
            if (strcmp(a->name, b->name)) continue;
            if (a->is_code != b->is_code || (a->strong && b->strong))
                cf_die(0, "duplicate definition of '%s' in %s and %s", a->name, b->path, a->path);
        }
    }
}

/* Prefer strong definitions, then the earliest input of equal rank. */
static int link_find(const char *name, int code_only) {
    link_index_sync();
    int found = -1;
    for (uint32_t e = link_state->sym_head[link_hash(name) & (CF_LINK_HASH_BUCKETS - 1)];
         e; e = link_state->sym_next[e - 1]) {
        const CfLinkSym *sy = &link_state->syms[e - 1];
        if (strcmp(sy->name, name) == 0 && (!code_only || sy->is_code) &&
            (found < 0 || sy->strong >= link_state->syms[found].strong))
            found = (int)(e - 1);   /* keep scanning: last hit is the lowest index */
    }
    return found;
}

/* 1 when a recorded relocation still names `name`: the multi-TU link has a
 * reference to a symbol that nothing has defined yet. CORE capabilities are
 * compiled from that signal, so they cost nothing when unused. */
int cf_link_reloc_pending(const char *name) {
    if (!link_state) return 0;
    for (uint32_t i = 0; i < link_state->reloc_count; i++)
        if (strcmp(link_state->relocs[i].name, name) == 0) return 1;
    return 0;
}

void *cf_link_lookup(const char *name) {
    int i = link_find(name, 0);
    if (i < 0) return NULL;
    /* The linker needs the shared initial image, but an API caller asking
     * for the same object after linking needs its own thread's instance. */
    if (!link_state->active && !link_state->syms[i].is_code && link_state->syms[i].body_value)
        return cf_jit_tls_addr(g_cf.data_arena, link_state->syms[i].value, link_state->syms[i].body_value);
    return link_state->syms[i].is_code
         ? (void *)(link_state->code + link_state->syms[i].value)
         : (void *)(g_cf.data_arena + link_state->syms[i].value);
}

/* Layout-independent lookup for the Windows image writer.  A code symbol's
 * offset is within the text blob; a data symbol's offset is within the data
 * arena. */
int cf_link_lookup_off(const char *name, int *is_code, uint32_t *offset) {
    int i = link_find(name, 0);
    if (i < 0) return 0;
    if (is_code) *is_code = link_state->syms[i].is_code;
    if (offset) *offset = link_state->syms[i].value;
    return 1;
}

/* Entry point *after* the prologue (the backend's tail-call target).  Used by
 * the debugger hook to stop once the frame is laid out. */
void *cf_link_lookup_body(const char *name) {
    int i = link_find(name, 1);
    if (i < 0) return NULL;
    return (void *)(link_state->code + link_state->syms[i].body_value);
}

void cf_link_record_reloc(uint32_t patch_off, const char *name) {
    ensure_link_state();
    if (link_state->reloc_count >= CF_LINK_MAX_RELOCS) {
        cf_die(0, "link: too many relocations (max %d)", CF_LINK_MAX_RELOCS);
    }
    CfLinkReloc *r = &link_state->relocs[link_state->reloc_count++];
    r->patch_off = patch_off;
    snprintf(r->name, sizeof(r->name), "%s", name);
}

/* Read-only views of the link tables, used by the parallel linker to import a
 * forked worker's symbols and relocations.  The structs themselves stay private
 * to this file. */
bool cf_link_symbol_selected(uint32_t i) {
    ensure_link_state();
    return i < link_state->sym_count && link_find(link_state->syms[i].name, 0) == (int)i;
}

uint32_t cf_link_sym_count(void) { ensure_link_state(); return link_state->sym_count; }

void cf_link_sym_get(uint32_t i, char *name, size_t cap,
                     int *is_code, uint32_t *value, uint32_t *body_value) {
    ensure_link_state();
    if (i >= link_state->sym_count) { name[0] = '\0'; return; }
    const CfLinkSym *sy = &link_state->syms[i];
    size_t n = strlen(sy->name);
    if (n >= cap) n = cap - 1;
    memcpy(name, sy->name, n);
    name[n] = '\0';
    if (is_code) *is_code = sy->is_code;
    if (value) *value = sy->value;
    if (body_value) *body_value = sy->body_value;
}

void cf_link_reloc_get(uint32_t i, uint32_t *patch_off, char *name, size_t cap) {
    ensure_link_state();
    if (i >= link_state->reloc_count) { name[0] = '\0'; if (patch_off) *patch_off = 0; return; }
    const CfLinkReloc *r = &link_state->relocs[i];
    size_t n = strlen(r->name);
    if (n >= cap) n = cap - 1;
    memcpy(name, r->name, n);
    name[n] = '\0';
    if (patch_off) *patch_off = r->patch_off;
}

void cf_link_note_init(uint32_t jit_off) {
    ensure_link_state();
    /* One entry per TU that has a global-initializer core.  Skipping one left
     * that TU's globals zero-initialised with no diagnostic. */
    if (link_state->init_count >= CF_LINK_MAX_INITS)
        cf_die(0, "too many translation units with global initializers (max %d)",
               CF_LINK_MAX_INITS);
    link_state->inits[link_state->init_count++] = jit_off;
}

/* Patch the 4-insn movz/movk sequence that a_mov_imm64 emitted with a zero
 * immediate.  Same encoding the backend's AFIX_CORE_MOV64 uses. */
static void link_patch_mov64(uint32_t off, uint64_t addr) {
    for (int k = 0; k < 4; k++) {
        uint32_t insn = 0;
        memcpy(&insn, g_cf.jit_buf + off + (uint32_t)k * 4u, 4);
        insn |= (uint32_t)((addr >> (k * 16)) & 0xFFFFu) << 5;
        memcpy(g_cf.jit_buf + off + (uint32_t)k * 4u, &insn, 4);
    }
}

/* Set while cf_link_finalize() is patching: the host fallback must be available
 * then, even though the link is still active. */

int cf_link_resolving(void) { return link_state ? link_state->resolving : 0; }

static void link_error(const char *format, const char *name, int previous) {
    char message[sizeof(g_cf.last_err)];
    snprintf(message, sizeof(message), format, name);
    if (!previous) strcpy(g_cf.last_err, message);
    if (cf_link_result->handler) cf_diagnostic_report(NULL, 0, message);
    else if (previous) fprintf(stderr, "%s\n", message);
}

/* Resolve every recorded reference and patch it.  Returns the number of
 * symbols that are still undefined (0 = the program is fully linked). */
int cf_link_finalize(void) {
    link_index_sync();
    int64_t fin_t0 = cf_now_ns();
    int unresolved = 0;
    struct { uint64_t addr; uint32_t off; } veneers[512];
    uint32_t veneer_cnt = 0;
    if (g_cf.target_arch == ARCH_ARM64 && link_state->reloc_count > 0) {
        cf_fabric_write_enable();
    }
    link_state->resolving = 1;   /* allow the host fallback for libc symbols */
    unresolved += cf_asm_patch_extern_relocs();
    for (uint32_t i = 0; i < link_state->reloc_count; i++) {
        CfLinkReloc *r = &link_state->relocs[i];
        void *addr = cf_link_lookup(r->name);
        if (!addr) addr = cf_resolve_extern_quiet(r->name);
        if (!addr) {
            link_error("cfabric: undefined symbol '%s'", r->name, unresolved);
            unresolved++;
            continue;
        }
        if (r->patch_off & CF_LINK_TLS_RELOC) {
            int sid = link_find(r->name, 0);
            if (sid < 0) continue;  /* validated host import, resolve per thread */
            const CfLinkSym *sym = &link_state->syms[sid];
            if (sym->is_code || !sym->body_value) {
                link_error("cfabric: TLS reference '%s' resolves to a non-TLS symbol", r->name, unresolved);
                unresolved++;
                continue;
            }
            CfJitTlsRef ref = {addr, sym->body_value};
            memcpy(g_cf.data_arena + (r->patch_off & ~CF_LINK_TLS_RELOC), &ref, sizeof(ref));
            continue;
        }
        uint64_t value = (uint64_t)(uintptr_t)addr;
        if (g_cf.target_arch == ARCH_X64 || g_cf.target_arch == ARCH_RV64) {
            /* Both record the address of a plain 8-byte immediate slot: an
             * absolute imm64 for x86-64, the literal loaded by auipc+ld on RV64. */
            memcpy(g_cf.jit_buf + r->patch_off, &value, sizeof(value));
        } else {
            uint32_t insn0 = 0;
            memcpy(&insn0, g_cf.jit_buf + r->patch_off, 4);
            if ((insn0 & 0xFC000000u) == 0x94000000u) {
                intptr_t delta = (intptr_t)value - (intptr_t)(g_cf.jit_buf + r->patch_off);
                if (delta < -0x08000000LL || delta >= 0x08000000LL || (delta & 3) != 0) {
                    uint32_t voff = UINT32_MAX;
                    for (uint32_t v = 0; v < veneer_cnt; v++) {
                        if (veneers[v].addr == value) { voff = veneers[v].off; break; }
                    }
                    if (voff == UINT32_MAX) {
                        if (g_cf.jit_len + 20u > cf_jit_capacity()) {
                            cf_die(0, "ARM64 link veneer overflow");
                        }
                        voff = g_cf.jit_len;
                        for (int k = 0; k < 4; k++) {
                            uint32_t mov = (k == 0 ? 0xD2800010u : 0xF2800010u) |
                                           ((uint32_t)k << 21) |
                                           (((uint32_t)(value >> (k * 16)) & 0xFFFFu) << 5);
                            memcpy(g_cf.jit_buf + g_cf.jit_len, &mov, 4);
                            g_cf.jit_len += 4;
                        }
                        uint32_t br = 0xD61F0200u; /* br x16 */
                        memcpy(g_cf.jit_buf + g_cf.jit_len, &br, 4);
                        g_cf.jit_len += 4;
                        if (veneer_cnt < 512) {
                            veneers[veneer_cnt].addr = value;
                            veneers[veneer_cnt].off  = voff;
                            veneer_cnt++;
                        }
                    }
                    delta = (intptr_t)(g_cf.jit_buf + voff) - (intptr_t)(g_cf.jit_buf + r->patch_off);
                }
                uint32_t bl = 0x94000000u | (((uint32_t)delta >> 2) & 0x03FFFFFFu);
                memcpy(g_cf.jit_buf + r->patch_off, &bl, 4);
            } else {
                link_patch_mov64(r->patch_off, value);
            }
        }
    }
    link_state->resolving = 0;
    if (link_trace_enabled()) {
        fprintf(stderr, "[link] finalize %.3f ms, %u symbols, %u relocs\n",
                (double)(cf_now_ns() - fin_t0) / 1e6,
                link_state->sym_count, link_state->reloc_count);
    }
    return unresolved;
}

void cf_link_run_inits(void) {
    ensure_link_state();
    for (uint32_t i = 0; i < link_state->init_count; i++) {
        void (*fn)(void) = (void (*)(void))(void *)(link_state->code + link_state->inits[i]);
        fn();
    }
}

uint32_t cf_link_init_count(void) { ensure_link_state(); return link_state->init_count; }
uint32_t cf_link_init_at(uint32_t i) { ensure_link_state(); return i < link_state->init_count ? link_state->inits[i] : 0u; }
