/* ============================================================================
 * CFabric — Embeddable C-ABI Micro-JIT Library Interface (libcfabric)
 * Works natively on both ARM64 and x86-64 hosts with zero wrapper overhead.
 * ============================================================================ */
#include "cfabric.h"
#include "api_internal.h"
#include "cfabric_ir.h"
#include "frontend/frontend.h"
#include "rt_core.h"
#include "ir/rt_caps.h"
#include "policy.h"

#include <string.h>

#include <stdlib.h>
#include <dlfcn.h>
#include <pthread.h>
#include <sys/mman.h>

/* Retain published names, never the frontend's mutable slot/type tables. */
typedef struct {
    char name[CF_IDENT_SIZE];
    uint32_t offset;
} Entry;

/* Each instance of the compiler library owns a complete set of scratch
 * tables. Bind sessions to one instance for their entire lifetime, including
 * TLS retirement, callbacks and calls that use the host symbol table.
 * Only this dispatch header crosses the library boundary. */
typedef struct {
    const void *workspace;
    const char *version;
    CfSession *(*create)(void);
    void (*destroy)(CfSession *);
    int (*bind)(CfSession *, const char *, void *);
    int (*compile)(CfSession *, const char *);
    int (*link)(CfSession *, const char *const *, int, const char *const *, int,
                const char *const *, int, int);
    void *(*lookup)(CfSession *, const char *);
    const char *(*error)(const CfSession *);
    void (*growth)(CfSession *, int);
    void (*diagnostic)(CfSession *, CfDiagnosticHandler, void *);
    int (*safe)(CfSession *, const CfSafePolicy *);
    int (*initialize)(CfSession *);
} SessionOps;

typedef struct {
    const SessionOps *ops;
    unsigned sessions;
} Worker;

struct CfSession {
    Worker *worker;
    CfLinkResult link;
    CfLinkState *state;
    struct JitUnitData *units;
    Entry *entries;
    uint32_t count, capacity;
    GlobalVar *globals;
    uint32_t global_count, global_capacity;
    UserSym symbols[MAX_USER_SYMS];
    uint32_t symbol_count;
    uint8_t *slab, *cursor, *code, *arena, *data;
    void (*initializer)(void);
    uint32_t slab_size, code_size, data_size;
    int64_t compile_ns;
    bool grow;
    bool safe_mode;
    char **safe_roots;
    uint32_t safe_root_count;
    char **safe_inputs;
    uint32_t safe_input_count;
    char error[sizeof(g_cf.last_err)];
};

static CfSession legacy;
static CfSession *active = &legacy;
static pthread_mutex_t compiler_lock = PTHREAD_MUTEX_INITIALIZER;

static void publish_jit(void) {
    CfSession *s = active;
    if (g_cf.core_count > s->capacity) {
        Entry *p = realloc(s->entries, g_cf.core_count * sizeof(*p));
        if (!p) cf_die(0, "cannot save JIT names");
        s->entries = p;
        s->capacity = g_cf.core_count;
    }
    if (g_cf.global_count > s->global_capacity) {
        GlobalVar *p = realloc(s->globals, g_cf.global_count * sizeof(*p));
        if (!p) cf_die(0, "cannot save JIT globals");
        s->globals = p;
        s->global_capacity = g_cf.global_count;
    }
    s->count = 0;
    for (uint32_t i = 0; i < g_cf.core_count; i++) {
        const IPCore *core = &g_cf.cores[i];
        if (!core->is_defined || core->private_abi || core->jit_offset >= g_cf.jit_len) continue;
        Entry *entry = &s->entries[s->count++];
        strcpy(entry->name, core->name);
        entry->offset = core->jit_offset;
    }
    s->global_count = g_cf.global_count;
    if (s->global_count) memcpy(s->globals, g_cf.globals, s->global_count * sizeof(*s->globals));
}

/* Move only persistent inputs and image ownership across the shared
 * workspace boundary. Pools and high-water capacities stay together. */
static void select_session(CfSession *next) {
    CfSession *prev = active;
    prev->state = cf_select_link_state(next->state);
    prev->units = cf_select_jit_units(next->units);
    prev->symbol_count = g_cf.user_sym_count;
    memcpy(prev->symbols, g_cf.user_syms, prev->symbol_count * sizeof(UserSym));
    g_cf.user_sym_count = next->symbol_count;
    memcpy(g_cf.user_syms, next->symbols, next->symbol_count * sizeof(UserSym));
    memcpy(prev->error, g_cf.last_err, sizeof(prev->error));
    memcpy(g_cf.last_err, next->error, sizeof(next->error));
#define MOVE(field, member) do { prev->field = g_cf.member; g_cf.member = next->field; } while (0)
    MOVE(slab, jit_slab_base);
    MOVE(cursor, jit_slab_cur);
    MOVE(slab_size, jit_slab_size);
    MOVE(code, jit_buf);
    MOVE(code_size, jit_len);
    MOVE(arena, data_arena);
    MOVE(data, jit_unit_data);
    MOVE(data_size, data_used);
    MOVE(compile_ns, compile_ns);
    MOVE(grow, allow_buffer_growth);
    MOVE(safe_mode, safe_mode);
    MOVE(safe_roots, safe_roots);
    MOVE(safe_root_count, safe_root_count);
    MOVE(safe_inputs, safe_inputs);
    MOVE(safe_input_count, safe_input_count);
#undef MOVE
    active = next;
    cf_link_result = &next->link;
}

static CfSession *local_create(void) {
    CfSession *s = calloc(1, sizeof(*s));
    if (s && !(s->state = cf_new_link_state())) {
        free(s);
        return NULL;
    }
    return s;
}

static void enter_session(CfSession *s) {
    pthread_mutex_lock(&compiler_lock);
    /* Legacy CLI and library code share the initial result record. */
    legacy.link = *cf_link_result;
    select_session(s);
}

static void leave_session(void) {
    select_session(&legacy);
    pthread_mutex_unlock(&compiler_lock);
}

static void local_destroy(CfSession *s) {
    if (!s) return;
    enter_session(s);
    cf_release_jit_units();
    cf_retire_tls(g_cf.data_arena, DATA_ARENA_SIZE);
    leave_session();
    if (s->slab) munmap(s->slab, s->slab_size);
    if (s->arena) munmap(s->arena, DATA_ARENA_SIZE);
    for (uint32_t i = 0; i < s->safe_root_count; i++) free(s->safe_roots[i]);
    free(s->safe_roots);
    for (uint32_t i = 0; i < s->safe_input_count; i++) free(s->safe_inputs[i]);
    free(s->safe_inputs);
    free(s->link.spans);
    free(s->state);
    free(s->entries);
    free(s->globals);
    free(s);
}

static int local_add_symbol(CfSession *s, const char *name, void *address) {
    if (!s) return -1;
    enter_session(s);
    int rc = cf_add_symbol(name, address);
    leave_session();
    return rc;
}

static void local_set_buffer_growth(CfSession *s, int enabled) {
    if (s) s->grow = enabled != 0;
}

static int local_compile(CfSession *s, const char *source) {
    if (!s) return -1;
    enter_session(s);
    int rc = cf_compile(source);
    leave_session();
    return rc;
}

static int local_link_files(CfSession *s, const char *const *paths, int n,
                          const char *const *dirs, int n_inc,
                          const char *const *defs, int n_defs, int emit_only) {
    if (!s) return -1;
    enter_session(s);
    int rc = cf_link_files(paths, n, dirs, n_inc, defs, n_defs, emit_only);
    leave_session();
    return rc;
}

static void *local_get_fn(CfSession *s, const char *name) {
    if (!s || !name) return NULL;
    enter_session(s);
    void *result = cf_result_kind == CF_RESULT_LINK ? cf_link_get_fn(name) : cf_get_fn(name);
    leave_session();
    return result;
}

static const char *local_last_error(const CfSession *s) {
    return s ? s->error : "cfabric: NULL session";
}

static int local_set_safe_policy(CfSession *s, const CfSafePolicy *policy) {
    if (!s) return -1;
    enter_session(s);
    int rc = cf_set_safe_policy(policy);
    leave_session();
    return rc;
}

void cf_set_diagnostic_handler(CfDiagnosticHandler handler, void *user) {
    cf_link_result->handler = handler;
    cf_link_result->user = user;
}

static void local_set_diagnostic_handler(CfSession *s, CfDiagnosticHandler handler, void *user) {
    if (!s) return;
    s->link.handler = handler;
    s->link.user = user;
}

static int local_initialize(CfSession *s) {
    enter_session(s);
    int rc = 0;
    if (g_cf.safe_mode || cf_result_kind == CF_RESULT_NONE) {
        strcpy(g_cf.last_err, g_cf.safe_mode ? "--safe: cannot run initializers" :
                                              "cfabric: no successful build");
        rc = -1;
    } else if (cf_result_kind == CF_RESULT_LINK) {
        cf_link_run_initializers();
    } else {
        cf_run_global_initializers();
    }
    leave_session();
    return rc;
}

int cf_session_run_global_initializers(CfSession *s) {
    return s ? s->worker->ops->initialize(s) : -1;
}

static const SessionOps local_ops = {
    &g_cf, CFABRIC_VERSION, local_create, local_destroy, local_add_symbol,
    local_compile, local_link_files, local_get_fn, local_last_error,
    local_set_buffer_growth, local_set_diagnostic_handler,
    local_set_safe_policy, local_initialize
};

/* Version the private dispatch ABI independently of the public interface. */
const SessionOps *cf_session_worker_v2(void) { return &local_ops; }

static Worker workers[8] = {{&local_ops, 0}};
static unsigned worker_count = 1;
static pthread_mutex_t pool_lock = PTHREAD_MUTEX_INITIALIZER;

int cf_session_add_worker(const char *path) {
    if (!path || path[0] != '/') return -1;
    void *handle = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (!handle) return -1;
    const SessionOps *(*get_ops)(void) =
        (const SessionOps *(*)(void))dlsym(handle, "cf_session_worker_v2");
    const SessionOps *ops = get_ops ? get_ops() : NULL;
    int accepted = 0;
    if (ops && !strcmp(ops->version, CFABRIC_VERSION)) {
        pthread_mutex_lock(&pool_lock);
        unsigned i = 0;
        while (i < worker_count && workers[i].ops->workspace != ops->workspace) i++;
        if (i == worker_count && worker_count < sizeof(workers) / sizeof(workers[0])) {
            workers[worker_count++].ops = ops;
            accepted = 1;
        }
        pthread_mutex_unlock(&pool_lock);
    }
    /* Accepted instances remain resident. A thread can still hold a TLS
     * destructor from its worker after the last session has been retired. */
    if (!accepted) dlclose(handle);
    return accepted ? 0 : -1;
}

CfSession *cf_session_create(void) {
    pthread_mutex_lock(&pool_lock);
    Worker *w = workers;
    for (unsigned i = 1; i < worker_count; i++)
        if (workers[i].sessions < w->sessions) w = &workers[i];
    w->sessions++;
    pthread_mutex_unlock(&pool_lock);
    CfSession *s = w->ops->create();
    if (s) s->worker = w;
    else {
        pthread_mutex_lock(&pool_lock);
        w->sessions--;
        pthread_mutex_unlock(&pool_lock);
    }
    return s;
}

void cf_session_destroy(CfSession *s) {
    if (!s) return;
    Worker *w = s->worker;
    w->ops->destroy(s);
    pthread_mutex_lock(&pool_lock);
    w->sessions--;
    pthread_mutex_unlock(&pool_lock);
}

int cf_session_add_symbol(CfSession *s, const char *name, void *address) {
    return s ? s->worker->ops->bind(s, name, address) : -1;
}

void cf_session_set_buffer_growth(CfSession *s, int enabled) {
    if (s) s->worker->ops->growth(s, enabled);
}

int cf_session_compile(CfSession *s, const char *source) {
    return s ? s->worker->ops->compile(s, source) : -1;
}

int cf_session_link_files(CfSession *s, const char *const *paths, int n,
                          const char *const *dirs, int n_inc,
                          const char *const *defs, int n_defs, int emit_only) {
    return s ? s->worker->ops->link(s, paths, n, dirs, n_inc, defs, n_defs, emit_only) : -1;
}

void *cf_session_get_fn(CfSession *s, const char *name) {
    return s ? s->worker->ops->lookup(s, name) : NULL;
}

const char *cf_session_last_error(const CfSession *s) {
    return s ? s->worker->ops->error(s) : "cfabric: NULL session";
}

void cf_session_set_diagnostic_handler(CfSession *s, CfDiagnosticHandler handler, void *user) {
    if (s) s->worker->ops->diagnostic(s, handler, user);
}

int cf_session_set_safe_policy(CfSession *s, const CfSafePolicy *policy) {
    return s ? s->worker->ops->safe(s, policy) : -1;
}

int cf_set_safe_policy(const CfSafePolicy *policy) {
    if (!policy) {
        strcpy(g_cf.last_err, "cfabric: NULL safe policy");
        return -1;
    }
    return cf_safe_apply(policy->roots, policy->n_roots, policy->enabled);
}

void cf_run_global_initializers(void) {
    if (g_cf.safe_mode) {
        strcpy(g_cf.last_err, "--safe: global initializers must not run in safe mode");
        return;
    }
    if (cf_result_kind == CF_RESULT_JIT && active->initializer)
        active->initializer();
}

static int compile_jit_inner(const char *source, CfLanguage language, uint32_t flags) {
    active->initializer = NULL;
    cf_result_kind = CF_RESULT_NONE;
    if (!source) {
        strcpy(g_cf.last_err, "cfabric: NULL source string");
        return -1;
    }
    g_cf.last_err[0] = '\0';
    g_cf.lib_mode    = 1;
    g_cf.cli_flags   = flags;
    g_cf.target_arch = HOST_ARCH;
    g_cf.target_os   = HOST_OS;
    g_cf.jit_unit_data = NULL;

    if (cf_fabric_init() != 0) {
        strcpy(g_cf.last_err, "cfabric: failed to initialize JIT fabric");
        return -1;
    }

    if (setjmp(g_cf.err_jmpbuf) != 0) {
        cf_discard_jit_unit_data();
        return -1;
    }

    /* Advance jit_buf cursor so previously compiled function pointers stay live */
    size_t slab_size = g_cf.jit_slab_size ? g_cf.jit_slab_size : JIT_BUF_SIZE;
    size_t used = (size_t)(g_cf.jit_slab_cur - g_cf.jit_slab_base);
    if (used + 65536 >= slab_size) {
        strcpy(g_cf.last_err, "cfabric: JIT slab exhausted");
        return -1;
    }
    g_cf.jit_buf = g_cf.jit_slab_cur;

    /* CORE capabilities bind by address, so they must be compiled into the slab
     * before the unit that calls them. */
    if (language == CF_LANG_C) cf_rt_core_prepare(source, "<cf_compile>");
    if (language == CF_LANG_TS) cf_rt_core_prepare_group(CF_RT_GROUP_TS, "<ts runtime>");

    cf_frontend_compile(language, source, NULL);

    publish_jit();
    /* Advance slab cursor (16-byte aligned) */
    uint32_t adv = (g_cf.jit_len + 15u) & ~15u;
    g_cf.jit_slab_cur = g_cf.jit_buf + adv;

    /* Run global initializer core if present (never in safe mode: the
     * embedder opts in explicitly with cf_run_global_initializers()). */
    if (g_cf.init_core_id >= 0 && (uint32_t)g_cf.init_core_id < g_cf.core_count) {
        uint32_t offset = g_cf.cores[g_cf.init_core_id].jit_offset;
        if (offset < g_cf.jit_len) {
            active->initializer = (void (*)(void))(void *)(g_cf.jit_buf + offset);
            if (!g_cf.safe_mode) active->initializer();
        }
    }

    cf_result_kind = CF_RESULT_JIT;
    return 0;
}

static int compile_jit(const char *source, CfLanguage language, uint32_t flags) {
    cf_diagnostic_begin(CF_DIAG_COMPILE, NULL);
    return cf_diagnostic_finish(compile_jit_inner(source, language, flags));
}

int cf_compile(const char *c_src) {
    return compile_jit(c_src, CF_LANG_C, 0);
}

static int compile_ptx_inner(const char *source, const char *include_dir, CfLanguage language) {
    cf_result_kind = CF_RESULT_NONE;
    active->initializer = NULL;
    if (!source) {
        strcpy(g_cf.last_err, "cfabric: NULL PTX input");
        return -1;
    }
    g_cf.last_err[0] = '\0';
    g_cf.lib_mode = 1;
    g_cf.cli_flags = CLI_GPU_DUMP;
    g_cf.target_arch = ARCH_CUDA;
    g_cf.target_os = HOST_OS;
    g_cf.jit_unit_data = NULL;
    /* Share the library's slab with native compilation. PTX emission never
     * publishes native code, runs initializers or advances the JIT cursor. */
    if (cf_fabric_init() != 0) {
        strcpy(g_cf.last_err, "cfabric: failed to initialize compiler storage");
        return -1;
    }
    if (setjmp(g_cf.err_jmpbuf)) return -1;
    if (include_dir) cf_add_include_dir(include_dir);
    cf_frontend_compile(language, source, NULL);
    return 0;
}

static const char *compile_ptx(const char *source, const char *include_dir, CfLanguage language) {
    cf_diagnostic_begin(CF_DIAG_COMPILE, NULL);
    uint32_t dirs = g_cf.inc_dir_count;
    int rc = compile_ptx_inner(source, include_dir, language);
    while (g_cf.inc_dir_count > dirs) free(g_cf.inc_dirs[--g_cf.inc_dir_count]);
    return cf_diagnostic_finish(rc) ? NULL : cf_gpu_source();
}

const char *cf_compile_ptx(const char *source, const char *include_dir) {
    return compile_ptx(source, include_dir, CF_LANG_C);
}

const char *cf_compile_fab_ptx(const char *source, const char *include_dir) {
    return compile_ptx(source, include_dir, CF_LANG_FAB);
}

int cf_compile_fab(const char *fab_src) {
    return compile_jit(fab_src, CF_LANG_FAB, 0);
}

int cf_compile_typed_forth(const char *source) {
    return compile_jit(source, CF_LANG_TYPED_FORTH, 0);
}

int cf_compile_typed_forth_unsafe(const char *source) {
    int result = compile_jit(source, CF_LANG_TYPED_FORTH, CLI_TFORTH_UNSAFE);
    g_cf.cli_flags &= ~CLI_TFORTH_UNSAFE;
    return result;
}

int cf_compile_holyc(const char *source) {
    return compile_jit(source, CF_LANG_HOLYC, 0);
}

int cf_compile_ruby(const char *source) {
    return compile_jit(source, CF_LANG_RUBY, 0);
}

int cf_compile_lua(const char *source) {
    return compile_jit(source, CF_LANG_LUA, 0);
}

int cf_compile_ts(const char *ts_src) {
    return compile_jit(ts_src, CF_LANG_TS, 0);
}

int cf_compile_vala(const char *vala_src) {
    return cf_compile_vala_with_profile(vala_src, CF_VALA_PROFILE_GOBJECT);
}

int cf_compile_vala_with_profile(const char *vala_src, CfValaProfile profile) {
    cf_result_kind = CF_RESULT_NONE;
    if (profile != CF_VALA_PROFILE_GOBJECT && profile != CF_VALA_PROFILE_POSIX) {
        cf_diagnostic_begin(CF_DIAG_COMPILE, NULL);
        strcpy(g_cf.last_err, "cfabric: invalid Vala profile");
        return cf_diagnostic_finish(-1);
    }
#if CF_FRONTEND_VALA
    CfValaProfile old = g_cf.vala_profile;
    g_cf.vala_profile = profile;
    int result = compile_jit(vala_src, CF_LANG_VALA, 0);
    g_cf.vala_profile = old;
    return result;
#else
    return compile_jit(vala_src, CF_LANG_VALA, 0);
#endif
}

void *cf_get_fn(const char *name) {
    if (cf_result_kind != CF_RESULT_JIT || !name || !g_cf.jit_buf) return NULL;
    for (uint32_t i = 0; i < active->count; i++)
        if (!strcmp(active->entries[i].name, name))
            return g_cf.jit_buf + active->entries[i].offset;
    return NULL;
}

/* Text buffers are static by default. Opt into heap growth before the first
 * cf_compile()/cf_link_files() call for sources or headers beyond those limits. */
void cf_set_buffer_growth(int enabled) {
    g_cf.allow_buffer_growth = enabled ? true : false;
}

void cf_set_parallel_threads(int n) {
    g_cf.par_threads = n > 0 ? n : 0;
    cf_set_par_threads(n);
}

int64_t cf_compile_ns(void) { return cf_result_kind == CF_RESULT_JIT ? g_cf.compile_ns : 0; }
int64_t cf_code_bytes(void) { return cf_result_kind == CF_RESULT_JIT ? (int64_t)g_cf.jit_len : 0; }
const char *cf_last_error(void) { return g_cf.last_err; }

void cf_reset_globals(void) {
    if (cf_result_kind == CF_RESULT_NONE) return;
    if (cf_result_kind == CF_RESULT_LINK) {
        cf_link_reset_globals();
        return;
    }
    if (g_cf.jit_unit_data) {
        for (uint32_t i = 0; i < active->global_count; i++) {
            const GlobalVar *global = &active->globals[i];
            if (!global->runtime_state)
                memset(g_cf.jit_unit_data + global->data_off, 0, global->byte_size);
        }
        cf_reset_tls(g_cf.jit_unit_data, g_cf.data_used);
    }
}

void *cf_data_arena_ptr(void) { return cf_result_kind == CF_RESULT_NONE ? NULL : g_cf.jit_unit_data ? g_cf.jit_unit_data : g_cf.data_arena; }
uint32_t cf_data_size(void) {
    if (cf_result_kind == CF_RESULT_LINK) return cf_link_data_end();
    return cf_result_kind == CF_RESULT_JIT ? g_cf.data_used : 0;
}

uint32_t cf_global_offset(const char *name) {
    if (cf_result_kind == CF_RESULT_NONE || !name) return 0xFFFFFFFFu;
    if (cf_result_kind == CF_RESULT_LINK) {
        int code;
        uint32_t offset;
        return cf_link_lookup_off(name, &code, &offset) && !code ? offset : UINT32_MAX;
    }
    for (uint32_t i = 0; i < active->global_count; i++)
        if (strcmp(active->globals[i].name, name) == 0)
            return active->globals[i].data_off;
    return 0xFFFFFFFFu;
}
