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

#include <string.h>

#include <stdlib.h>
#include <pthread.h>
#include <sys/mman.h>

/* Retain published names, never the frontend's mutable slot/type tables. */
typedef struct {
    char name[CF_IDENT_SIZE];
    uint32_t offset;
} Entry;

struct CfSession {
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
    uint32_t slab_size, code_size, data_size;
    int64_t compile_ns;
    bool grow;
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
#undef MOVE
    active = next;
    cf_link_result = &next->link;
}

CfSession *cf_session_create(void) {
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

void cf_session_destroy(CfSession *s) {
    if (!s) return;
    enter_session(s);
    cf_release_jit_units();
    cf_retire_tls(g_cf.data_arena, DATA_ARENA_SIZE);
    leave_session();
    if (s->slab) munmap(s->slab, s->slab_size);
    if (s->arena) munmap(s->arena, DATA_ARENA_SIZE);
    free(s->link.spans);
    free(s->state);
    free(s->entries);
    free(s->globals);
    free(s);
}

int cf_session_add_symbol(CfSession *s, const char *name, void *address) {
    if (!s) return -1;
    enter_session(s);
    int rc = cf_add_symbol(name, address);
    leave_session();
    return rc;
}

void cf_session_set_buffer_growth(CfSession *s, int enabled) {
    if (s) s->grow = enabled != 0;
}

int cf_session_compile(CfSession *s, const char *source) {
    if (!s) return -1;
    enter_session(s);
    int rc = cf_compile(source);
    leave_session();
    return rc;
}

int cf_session_link_files(CfSession *s, const char *const *paths, int n,
                          const char *const *dirs, int n_inc,
                          const char *const *defs, int n_defs, int emit_only) {
    if (!s) return -1;
    enter_session(s);
    int rc = cf_link_files(paths, n, dirs, n_inc, defs, n_defs, emit_only);
    leave_session();
    return rc;
}

void *cf_session_get_fn(CfSession *s, const char *name) {
    if (!s || !name) return NULL;
    enter_session(s);
    void *result = cf_result_kind == CF_RESULT_LINK ? cf_link_get_fn(name) : cf_get_fn(name);
    leave_session();
    return result;
}

const char *cf_session_last_error(const CfSession *s) {
    return s ? s->error : "cfabric: NULL session";
}

void cf_set_diagnostic_handler(CfDiagnosticHandler handler, void *user) {
    cf_link_result->handler = handler;
    cf_link_result->user = user;
}

void cf_session_set_diagnostic_handler(CfSession *s, CfDiagnosticHandler handler, void *user) {
    if (!s) return;
    s->link.handler = handler;
    s->link.user = user;
}

static int compile_jit_inner(const char *source, CfLanguage language, uint32_t flags) {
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

    /* Run global initializer core if present */
    if (g_cf.init_core_id >= 0) {
        void (*init_fn)(void) = (void (*)(void))(void *)(g_cf.jit_buf + g_cf.cores[g_cf.init_core_id].jit_offset);
        init_fn();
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

void cf_set_parallel_threads(int n) { cf_set_par_threads(n); }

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
