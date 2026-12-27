/* ============================================================================
 * CFabric - CORE runtime capabilities
 *
 * A CORE capability is C source in the catalog (src/ir/rt_caps.c) that the
 * compiler compiles with its own frontend, instead of emitting netlist nodes. It
 * is the path for runtimes that are too large and too pointer-shaped for nodes,
 * and it is native-only: without a link step (--verilog) there is nowhere for
 * the body to go.
 *
 * Three hosts compile the unit:
 *
 *   JIT     cf_rt_core_prepare() compiles the unit into a fresh slice at the top
 *           of the JIT slab, advances the cursor past it, and registers each
 *           entry point with cf_add_symbol(), which the resolver consults before
 *           anything else. The program's own code -- emitted from offset 0 --
 *           cannot overwrite it.
 *
 *   --exe   supported hosted targets link the unit in-process with the program
 *           through the self-contained image writers; the external cc path is
 *           the fallback when that shape is not eligible.
 *
 *   --link  the unit is one more translation unit in the in-process link. Its
 *           references are already recorded as relocations, so it can be
 *           compiled last and cf_link_finalize() resolves it.
 * ============================================================================ */
#include "cfabric_ir.h"
#include "policy.h"
#include "frontend/frontend.h"
#include "ir/rt_caps.h"
#include "rt_core.h"

#include <ctype.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Every CORE capability's source, concatenated, has to fit in one buffer. The
 * catalog is ours, so a real overflow is a compiler bug and not a user error. */
#define RT_CORE_SOURCE_MAX (512 * 1024)

#ifndef CF_EMBED
/* -1 = decide from the target alone; the driver sets 0 or 1 when it knows the
 * output kind, because on Mach-O --exe is compiled as an object and the flags
 * no longer distinguish it from -c. */
static int s_core_supported = -1;

/* Time spent compiling runtime units in this invocation. --stats adds it to the
 * program's own compile time, which is otherwise a flattering number. */
static int64_t s_unit_ns;
int64_t cf_rt_core_ns(void) { return s_unit_ns; }

void cf_rt_core_set_supported(int on) { s_core_supported = on ? 1 : 0; }

void cf_rt_core_compile_elf(const char *unit) {
    uint32_t flags = g_cf.cli_flags, libs = g_cf.required_libraries;
    if (CF_DEBUG) cf_debug_end();
    g_cf.cli_flags = (flags & ~(CLI_HOSTED_EXE | CLI_DEBUG)) | CLI_HOSTED_OBJ | CLI_GC_FUNCTIONS;
    /* A runtime unit can also define unrelated services (e.g. subprocess
     * support in the TS prelude). Only the program's imports are roots.
     * The C frontend reuses the extern table, so save the names first. */
    g_cf.runtime_roots = calloc(g_cf.extern_count + 1, sizeof(*g_cf.runtime_roots));
    if (!g_cf.runtime_roots) cf_die(0, "cannot save runtime imports");
    g_cf.runtime_root_count = g_cf.extern_count;
    for (uint32_t i = 0; i < g_cf.extern_count; i++)
        strcpy(g_cf.runtime_roots[i], g_cf.externs[i].name);
    cf_frontend_compile(CF_LANG_C, unit, "<cfrt core>");
    free(g_cf.runtime_roots);
    g_cf.runtime_roots = NULL;
    g_cf.runtime_root_count = 0;
    g_cf.cli_flags = flags;
    g_cf.required_libraries |= libs;
}

int cf_rt_core_available(void) {
    /* Compiling CORE source needs the native pipeline and a host to run on:
     * the RTL, bare-metal and bytecode targets have no link step to bind a
     * compiled function into. */
    if (g_cf.cli_flags & (CLI_VERILOG | CLI_BARE_METAL | CLI_EMIT_ONLY))
        return 0;
    if (g_cf.target_arch != HOST_ARCH || g_cf.target_os != HOST_OS) {
        /* Cross-target image writers compile the runtime as target code.
         * Never try to bind it into a host JIT on behalf of a cross build. */
        bool hosted_native = (g_cf.target_arch == ARCH_ARM64 ||
                              g_cf.target_arch == ARCH_X64) &&
                             (g_cf.target_os == CF_OS_LINUX ||
                              g_cf.target_os == CF_OS_DARWIN);
        if ((g_cf.target_arch == ARCH_RV64 || g_cf.target_arch == ARCH_RV32) &&
            g_cf.target_os == CF_OS_LINUX && (g_cf.cli_flags & CLI_HOSTED))
            hosted_native = true;
        if (!hosted_native) return 0;
    }
    if (s_core_supported >= 0) return s_core_supported;
    return 1;
}

#endif

/* A capability counts as used when its name appears as an identifier. A false
 * positive only compiles a unit nobody calls, so the scan stays deliberately
 * simple -- string literals and comments included. A false negative (a call
 * produced by a macro in an included header) is loud rather than silent: the
 * extern is registered, the unit is not compiled, and emission reports the
 * unresolved symbol by name. */
/* Word-boundary search that skips comments and literals: a capability name
 * inside a string (e.g. lisp_frontend.c formatting the name into generated
 * C) or a comment must not pull in the capability body, or the TU would
 * define it and collide with the CORE unit at link time. */
static bool source_mentions(const char *source, const char *name) {
    enum { CODE, LINE_COMMENT, BLOCK_COMMENT, STRING, CHARACTER } state = CODE;
    size_t len = strlen(name);
    for (size_t i = 0; source[i]; i++) {
        char c = source[i];
        switch (state) {
        case CODE:
            if (c == '/' && source[i + 1] == '/') { state = LINE_COMMENT; i++; }
            else if (c == '/' && source[i + 1] == '*') { state = BLOCK_COMMENT; i++; }
            else if (c == '"') state = STRING;
            else if (c == '\'') state = CHARACTER;
            else if (strncmp(source + i, name, len) == 0) {
                bool starts = i == 0 ||
                    !(isalnum((unsigned char)source[i - 1]) || source[i - 1] == '_');
                char after = source[i + len];
                bool ends = !(isalnum((unsigned char)after) || after == '_');
                if (starts && ends) return true;
            }
            break;
        case LINE_COMMENT:
            if (c == '\n') state = CODE;
            break;
        case BLOCK_COMMENT:
            if (c == '*' && source[i + 1] == '/') { state = CODE; i++; }
            break;
        case STRING:
            if (c == '\\') i++;
            else if (c == '"') state = CODE;
            break;
        case CHARACTER:
            if (c == '\\') i++;
            else if (c == '\'') state = CODE;
            break;
        }
    }
    return false;
}

static size_t append_text(char *text, size_t used, const char *body) {
    size_t len = body ? strlen(body) : 0;
    if (!len) return used;
    if (used + len + 2 > RT_CORE_SOURCE_MAX)
        cf_die(0, "CORE runtime source exceeds %u bytes", (unsigned)RT_CORE_SOURCE_MAX);
    memcpy(text + used, body, len);
    used += len;
    text[used++] = '\n';
    text[used]   = '\0';
    return used;
}

#ifndef CF_EMBED
/* The unit is one translation unit, so a group's shared prelude goes in once,
 * before its first capability. */
static size_t append_cap(char *text, size_t used, CfRtCap cap, bool *prelude_done) {
    int group = cf_rt_cap_group(cap);
    if (prelude_done && !prelude_done[group] && cf_rt_cap_group_prelude(group)) {
        used = append_text(text, used, cf_rt_cap_group_prelude(group));
        prelude_done[group] = true;
    }
    return append_text(text, used, cf_rt_cap_source(cap));
}

#endif

/* Appended capability bodies, so a diagnostic inside one names the capability
 * instead of a line number the user cannot find. */
#define CF_DIAG_REGIONS 16
static struct {
    const char *name;
    int first, last;
} s_diag_regions[CF_DIAG_REGIONS];
static int s_diag_region_count;

void cf_diag_region_reset(void) { s_diag_region_count = 0; }

void cf_diag_region_add(const char *name, int first, int last) {
    if (!name || s_diag_region_count >= CF_DIAG_REGIONS) return;
    s_diag_regions[s_diag_region_count].name  = name;
    s_diag_regions[s_diag_region_count].first = first;
    s_diag_regions[s_diag_region_count].last  = last;
    s_diag_region_count++;
}

const char *cf_diag_region_find(int line, int *first) {
    for (int i = 0; i < s_diag_region_count; i++) {
        if (line >= s_diag_regions[i].first && line <= s_diag_regions[i].last) {
            if (first) *first = s_diag_regions[i].first;
            return s_diag_regions[i].name;
        }
    }
    return NULL;
}

/* LOWERED bodies are appended to the program's own translation unit, so each
 * must be self-contained: no includes, and static helpers named per capability.
 * Only count source lines for diagnostics once a body will be appended. */
char *cf_rt_cap_lowered_text(const char *source) {
    cf_diag_region_reset();
    if (!source || !strstr(source, "cfrt_")) return NULL;
    char *text = NULL;
    size_t used = 0;
    int line = 2;
    const char *seen_sources[CF_RT_CAP_COUNT];
    int seen_count = 0;
    for (int i = CF_RT_CAP_NONE + 1; i < CF_RT_CAP_COUNT; i++) {
        CfRtCap cap = (CfRtCap)i;
        if (cf_rt_cap_kind(cap) != CF_RT_KIND_LOWERED) continue;
        const char *name = cf_rt_cap_name(cap);
        if (!name || !source_mentions(source, name)) continue;
        const char *body = cf_rt_cap_source(cap);
        bool duplicate = false;
        for (int k = 0; k < seen_count; k++) {
            if (seen_sources[k] == body) { duplicate = true; break; }
        }
        if (duplicate) continue;
        if (!text) {
            text = malloc(RT_CORE_SOURCE_MAX);
            if (!text) cf_die(0, "cannot allocate lowered capability source");
            for (const char *p = source; *p; p++) if (*p == '\n') line++;
        }
        seen_sources[seen_count++] = body;
        int lines = 0;
        for (const char *p = body; *p; p++) if (*p == '\n') lines++;
        if (lines > 0) cf_diag_region_add(name, line, line + lines - 1);
        line += lines;
        used = append_text(text, used, body);
    }
    if (used == 0) {
        free(text);
        return NULL;
    }
    return text;
}

#ifndef CF_EMBED
char *cf_rt_core_unit_text(const char *source) {
    if (!source || !strstr(source, "cfrt_")) return NULL;
    char *text = NULL;
    size_t used = 0;
    bool prelude_done[CF_RT_GROUP_COUNT] = { false };
    bool group_used[CF_RT_GROUP_COUNT] = { false };
    /* A unit is a group: naming one capability of a runtime brings its unit, the
     * same way the TypeScript and Lisp groups are selected by language. */
    for (int i = CF_RT_CAP_NONE + 1; i < CF_RT_CAP_COUNT; i++) {
        CfRtCap cap = (CfRtCap)i;
        if (cf_rt_cap_kind(cap) != CF_RT_KIND_CORE) continue;
        const char *name = cf_rt_cap_name(cap);
        if (name && source_mentions(source, name)) group_used[cf_rt_cap_group(cap)] = true;
    }
    for (int i = CF_RT_CAP_NONE + 1; i < CF_RT_CAP_COUNT; i++) {
        CfRtCap cap = (CfRtCap)i;
        if (cf_rt_cap_kind(cap) != CF_RT_KIND_CORE) continue;
        if (!group_used[cf_rt_cap_group(cap)]) continue;
        if (!text) {
            text = malloc(RT_CORE_SOURCE_MAX);
            if (!text) cf_die(0, "cannot allocate CORE runtime source");
            text[0] = '\0';
        }
        used = append_cap(text, used, cap, prelude_done);
    }
    if (used == 0) {
        free(text);
        return NULL;
    }
    return text;
}

char *cf_rt_core_link_text(void) {
    /* One unit per group: if anything in a group is still unresolved, the whole
     * group goes in. A capability is a fragment of one runtime, and its
     * functions call each other -- the JSON unit alone defines two entry
     * points, and including one by name would leave the other undefined. */
    bool need[CF_RT_GROUP_COUNT] = { false };
    for (int i = CF_RT_CAP_NONE + 1; i < CF_RT_CAP_COUNT; i++) {
        CfRtCap cap = (CfRtCap)i;
        if (cf_rt_cap_kind(cap) != CF_RT_KIND_CORE) continue;
        const char *symbol = cf_rt_cap_symbol(cap);
        if (!symbol) continue;
        if (cf_link_lookup(symbol)) continue;          /* the program defines it */
        if (cf_link_reloc_pending(symbol)) need[cf_rt_cap_group(cap)] = true;
    }
    bool any_need = false;
    for (int g = 0; g < CF_RT_GROUP_COUNT; g++) {
        if (need[g]) { any_need = true; break; }
    }
    if (!any_need) return NULL;

    char *text = malloc(RT_CORE_SOURCE_MAX);
    if (!text) cf_die(0, "cannot allocate CORE runtime source");
    size_t used = 0;
    bool prelude_done[CF_RT_GROUP_COUNT] = { false };
    text[0] = '\0';
    for (int i = CF_RT_CAP_NONE + 1; i < CF_RT_CAP_COUNT; i++) {
        CfRtCap cap = (CfRtCap)i;
        if (cf_rt_cap_kind(cap) != CF_RT_KIND_CORE) continue;
        int group = cf_rt_cap_group(cap);
        if (!need[group]) continue;
        const char *symbol = cf_rt_cap_symbol(cap);
        if (symbol && cf_link_lookup(symbol)) continue;
        used = append_cap(text, used, cap, prelude_done);
    }
    if (used == 0) {
        free(text);
        return NULL;
    }
    return text;
}

int cf_rt_core_used(const char *source) {
    if (!source || !strstr(source, "cfrt_")) return 0;
    for (int i = CF_RT_CAP_NONE + 1; i < CF_RT_CAP_COUNT; i++) {
        CfRtCap cap = (CfRtCap)i;
        if (cf_rt_cap_kind(cap) != CF_RT_KIND_CORE) continue;
        const char *name = cf_rt_cap_name(cap);
        if (name && source_mentions(source, name)) return 1;
    }
    return 0;
}

static void bind_unit_symbols(const uint8_t *base) {
    for (uint32_t c = 0; c < g_cf.core_count; c++) {
        const IPCore *core = &g_cf.cores[c];
        if (!core->is_defined || core->is_static || core->jit_offset == UINT32_MAX) continue;
        if (cf_add_symbol(core->name, (void *)(uintptr_t)(base + core->jit_offset)) != 0)
            cf_die(0, "too many bound symbols for CORE capability '%s'", core->name);
        if (cf_safe_getenv("CF_RT_CORE_TRACE"))
            fprintf(stderr, "[rt-core] %s @ slab+%u\n", core->name, (unsigned)core->jit_offset);
    }
}

static bool core_ident_char(char c) {
    return isalnum((unsigned char)c) || c == '_';
}

typedef struct {
    const char *p;
    size_t n;
} CoreSlice;

typedef struct {
    const char *name;
    size_t name_len;
    const char *body;
    size_t body_len;
} CoreDef;

typedef struct {
    CoreDef *defs;
    size_t count;
    size_t cap;
    int *slots;
    size_t slot_cap;
} CoreDefIndex;

static uint32_t core_name_hash(const char *name, size_t len) {
    uint32_t hash = 2166136261u;
    for (size_t i = 0; i < len; i++) {
        hash ^= (unsigned char)name[i];
        hash *= 16777619u;
    }
    return hash;
}

static const CoreDef *core_index_find(const CoreDefIndex *index,
                                      const char *name, size_t len) {
    if (!index || !index->slot_cap || !name || !len) return NULL;
    size_t mask = index->slot_cap - 1;
    size_t slot = core_name_hash(name, len) & mask;
    for (;;) {
        int entry = index->slots[slot];
        if (entry < 0) return NULL;
        const CoreDef *def = &index->defs[entry];
        if (def->name_len == len && memcmp(def->name, name, len) == 0)
            return def;
        slot = (slot + 1) & mask;
    }
}

static void core_index_rehash(CoreDefIndex *index, size_t capacity) {
    if (capacity < 64) capacity = 64;
    while (capacity < index->count * 2) capacity *= 2;
    int *slots = malloc(capacity * sizeof(*slots));
    if (!slots) cf_die(0, "out of memory indexing CORE runtime");
    for (size_t i = 0; i < capacity; i++) slots[i] = -1;
    size_t mask = capacity - 1;
    for (size_t i = 0; i < index->count; i++) {
        const CoreDef *def = &index->defs[i];
        size_t slot = core_name_hash(def->name, def->name_len) & mask;
        while (slots[slot] >= 0) slot = (slot + 1) & mask;
        slots[slot] = (int)i;
    }
    free(index->slots);
    index->slots = slots;
    index->slot_cap = capacity;
}

static void core_index_add(CoreDefIndex *index, const char *name, size_t name_len,
                           const char *body, size_t body_len) {
    if (core_index_find(index, name, name_len)) return; /* first definition wins */
    if (index->count == index->cap) {
        size_t cap = index->cap ? index->cap * 2 : 16;
        CoreDef *defs = realloc(index->defs, cap * sizeof(*defs));
        if (!defs) cf_die(0, "out of memory indexing CORE runtime");
        index->defs = defs;
        index->cap = cap;
    }
    CoreDef *def = &index->defs[index->count];
    def->name = name;
    def->name_len = name_len;
    def->body = body;
    def->body_len = body_len;
    index->count++;
    if (!index->slot_cap || index->count * 2 > index->slot_cap) {
        core_index_rehash(index, index->slot_cap ? index->slot_cap * 2 : 64);
    } else {
        size_t mask = index->slot_cap - 1;
        size_t slot = core_name_hash(name, name_len) & mask;
        while (index->slots[slot] >= 0) slot = (slot + 1) & mask;
        index->slots[slot] = (int)(index->count - 1);
    }
}

static void core_index_clear(CoreDefIndex *index) {
    free(index->defs);
    free(index->slots);
    memset(index, 0, sizeof(*index));
}

/* Parse `(...) { ... }` after an identifier and return the braced body.
 * The body scan keeps the same quote/comment handling as the old linear
 * core_def_slice() search. */
static bool core_parse_def_at(const char *src, size_t srclen, size_t q,
                              const char **body, size_t *body_len) {
    while (q < srclen && isspace((unsigned char)src[q])) q++;
    if (q >= srclen || src[q] != '(') return false;
    int depth = 0;
    for (; q < srclen; q++) {
        if (src[q] == '(') depth++;
        else if (src[q] == ')' && --depth == 0) { q++; break; }
    }
    while (q < srclen && isspace((unsigned char)src[q])) q++;
    if (q >= srclen || src[q] != '{') return false;
    size_t open = q;
    int brace = 0;
    char quote = 0;
    for (; q < srclen; q++) {
        char c = src[q];
        if (quote) {
            if (c == '\\' && q + 1 < srclen) { q++; continue; }
            if (c == quote) quote = 0;
            continue;
        }
        if (c == '"' || c == '\'') { quote = c; continue; }
        if (c == '/' && q + 1 < srclen) {
            if (src[q + 1] == '/') {
                q += 2;
                while (q < srclen && src[q] != '\n') q++;
                if (q < srclen) q--;
                continue;
            }
            if (src[q + 1] == '*') {
                q += 2;
                while (q + 1 < srclen && !(src[q] == '*' && src[q + 1] == '/')) q++;
                if (q + 1 < srclen) q++;
                continue;
            }
        }
        if (c == '{') brace++;
        else if (c == '}' && --brace == 0) {
            if (body) *body = src + open;
            if (body_len) *body_len = (size_t)(q - open + 1);
            return true;
        }
    }
    return false;
}

/* Index every function definition in one catalog source once, so dependency
 * queries no longer rescan the whole text with memcmp per byte. */
static void core_index_build(CoreDefIndex *index, const char *src) {
    memset(index, 0, sizeof(*index));
    if (!src) return;
    size_t srclen = strlen(src);
    size_t at = 0;
    while (at < srclen) {
        unsigned char c = (unsigned char)src[at];
        if (!(isalpha(c) || c == '_')) { at++; continue; }
        if (at > 0 && core_ident_char(src[at - 1])) { at++; continue; }
        size_t start = at;
        while (at < srclen && core_ident_char(src[at])) at++;
        size_t name_len = at - start;
        if (name_len > 0 && name_len + 1 < CF_IDENT_SIZE) {
            const char *body = NULL;
            size_t body_len = 0;
            if (core_parse_def_at(src, srclen, at, &body, &body_len)) {
                core_index_add(index, src + start, name_len, body, body_len);
                at = (size_t)(body + body_len - src);
            }
        }
    }
}

char *cf_rt_core_symbols_groups_text(uint32_t groups,
                                     const char *const *symbols, int nsymbols) {
    if (!groups || !symbols || nsymbols <= 0) return NULL;
    const char *selected_sources[CF_RT_CAP_COUNT];
    int selected_index[CF_RT_CAP_COUNT];
    int nselected = 0;

    const char *group_sources[CF_RT_CAP_COUNT];
    CoreDefIndex group_index[CF_RT_CAP_COUNT];
    int cap_slot[CF_RT_CAP_COUNT];
    int ngroupsrc = 0;
    memset(group_index, 0, sizeof group_index);
    for (int i = 0; i < CF_RT_CAP_COUNT; i++) cap_slot[i] = -1;
    for (int i = CF_RT_CAP_NONE + 1; i < CF_RT_CAP_COUNT; i++) {
        CfRtCap cap = (CfRtCap)i;
        int cg = cf_rt_cap_group(cap);
        if (cf_rt_cap_kind(cap) != CF_RT_KIND_CORE ||
            cg < 0 || cg >= CF_RT_GROUP_COUNT ||
            !(groups & (1u << cg))) continue;
        const char *src = cf_rt_cap_source(cap);
        if (!src) continue;
        int slot = -1;
        for (int k = 0; k < ngroupsrc; k++) {
            if (group_sources[k] == src) { slot = k; break; }
        }
        if (slot < 0) {
            slot = ngroupsrc++;
            group_sources[slot] = src;
            core_index_build(&group_index[slot], src);
        }
        cap_slot[i] = slot;
    }

    const char *group_preludes[CF_RT_GROUP_COUNT];
    CoreDefIndex prelude_index[CF_RT_GROUP_COUNT];
    bool group_used[CF_RT_GROUP_COUNT];
    memset(group_preludes, 0, sizeof group_preludes);
    memset(prelude_index, 0, sizeof prelude_index);
    memset(group_used, 0, sizeof group_used);
    for (int g = 0; g < CF_RT_GROUP_COUNT; g++) {
        if (!(groups & (1u << g))) continue;
        const char *p = cf_rt_cap_group_prelude(g);
        if (p) {
            group_preludes[g] = p;
            core_index_build(&prelude_index[g], p);
        }
    }

#define CORE_SELECT_CAP(cap_) do { \
        const char *_src = cf_rt_cap_source((CfRtCap)(cap_)); \
        if (!_src) break; \
        int _cg = cf_rt_cap_group((CfRtCap)(cap_)); \
        if (_cg >= 0 && _cg < CF_RT_GROUP_COUNT) group_used[_cg] = true; \
        bool _dup = false; \
        for (int _k = 0; _k < nselected; _k++) \
            if (selected_sources[_k] == _src) { _dup = true; break; } \
        if (!_dup) { \
            selected_sources[nselected] = _src; \
            selected_index[nselected++] = cap_slot[(cap_)]; \
        } \
    } while (0)

    /* Roots: capability sources defining a name the program referenced. */
    for (int si = 0; si < nsymbols; si++) {
        const char *name = symbols[si];
        if (!name || !name[0]) continue;
        size_t name_len = strlen(name);
        for (int i = CF_RT_CAP_NONE + 1; i < CF_RT_CAP_COUNT; i++) {
            CfRtCap cap = (CfRtCap)i;
            int cg = cf_rt_cap_group(cap);
            if (cf_rt_cap_kind(cap) != CF_RT_KIND_CORE ||
                cg < 0 || cg >= CF_RT_GROUP_COUNT ||
                !(groups & (1u << cg))) continue;
            if (cap_slot[i] < 0) continue;
            if (core_index_find(&group_index[cap_slot[i]], name, name_len))
                CORE_SELECT_CAP(i);
        }
    }
    if (nselected == 0) {
        for (int k = 0; k < ngroupsrc; k++) core_index_clear(&group_index[k]);
        for (int g = 0; g < CF_RT_GROUP_COUNT; g++)
            if (group_preludes[g]) core_index_clear(&prelude_index[g]);
        return NULL;
    }

    /* Walk reachable function bodies rather than every declaration in the
     * shared prelude: prelude helpers call optional capabilities (for example
     * value formatting reaches bigint), and only the reachable chain should
     * pull those capability sources into a reduced unit. */
    const char *prefixes[3] = { NULL, NULL, NULL };
    int nprefixes = 0;
    if (groups & (1u << CF_RT_GROUP_TS)) {
        prefixes[nprefixes++] = "__cf_ts_";
        prefixes[nprefixes++] = "cf_ts_";
    }
    if (groups & ~(1u << CF_RT_GROUP_TS)) {
        prefixes[nprefixes++] = "cfrt_";
    }
    CoreSlice *queue = NULL;
    size_t qcap = 64, qhead = 0, qtail = 0;
    queue = calloc(qcap, sizeof(*queue));
    char (*seen_prelude)[CF_IDENT_SIZE] = calloc(256, CF_IDENT_SIZE);
    int nseen_prelude = 0;
    if (!queue || !seen_prelude) cf_die(0, "out of memory walking CORE dependencies");
    for (int i = 0; i < nselected; i++) {
        if (qtail == qcap) {
            qcap *= 2;
            queue = realloc(queue, qcap * sizeof(*queue));
            if (!queue) cf_die(0, "out of memory walking CORE dependencies");
        }
        queue[qtail++] = (CoreSlice){ selected_sources[i], strlen(selected_sources[i]) };
    }
    while (qhead < qtail) {
        CoreSlice slice = queue[qhead++];
        for (int pi = 0; pi < nprefixes; pi++) {
            const char *prefix = prefixes[pi];
            size_t plen = strlen(prefix);
            if (slice.n < plen) continue;
            for (size_t off = 0; off + plen <= slice.n; off++) {
                if (memcmp(slice.p + off, prefix, plen) != 0) continue;
                if (off > 0 && core_ident_char(slice.p[off - 1])) continue;
                size_t nn = plen;
                while (off + nn < slice.n && core_ident_char(slice.p[off + nn]) &&
                       nn + 1 < CF_IDENT_SIZE) nn++;
                char name[CF_IDENT_SIZE];
                memcpy(name, slice.p + off, nn);
                name[nn] = '\0';
                off += nn - 1;
                bool matched_prelude = false;
                for (int g = 0; g < CF_RT_GROUP_COUNT; g++) {
                    if (!group_preludes[g]) continue;
                    const CoreDef *def = core_index_find(&prelude_index[g], name, nn);
                    if (!def) continue;
                    group_used[g] = true;
                    matched_prelude = true;
                    bool seen = false;
                    for (int k = 0; k < nseen_prelude; k++)
                        if (!strcmp(seen_prelude[k], name)) { seen = true; break; }
                    if (!seen && nseen_prelude < 256) {
                        snprintf(seen_prelude[nseen_prelude++], CF_IDENT_SIZE, "%s", name);
                        if (qtail == qcap) {
                            qcap *= 2;
                            queue = realloc(queue, qcap * sizeof(*queue));
                            if (!queue) cf_die(0, "out of memory walking CORE dependencies");
                        }
                        queue[qtail++] = (CoreSlice){ def->body, def->body_len };
                    }
                    break;
                }
                if (matched_prelude) continue;
                bool covered = false;
                for (int k = 0; k < nselected; k++)
                    if (core_index_find(&group_index[selected_index[k]], name, nn)) {
                        covered = true;
                        break;
                    }
                if (covered) continue;
                for (int i = CF_RT_CAP_NONE + 1; i < CF_RT_CAP_COUNT; i++) {
                    CfRtCap cap = (CfRtCap)i;
                    int cg = cf_rt_cap_group(cap);
                    if (cf_rt_cap_kind(cap) != CF_RT_KIND_CORE ||
                        cg < 0 || cg >= CF_RT_GROUP_COUNT ||
                        !(groups & (1u << cg))) continue;
                    if (cap_slot[i] < 0) continue;
                    if (core_index_find(&group_index[cap_slot[i]], name, nn)) {
                        int before = nselected;
                        CORE_SELECT_CAP(i);
                        if (nselected > before) {
                            if (qtail == qcap) {
                                qcap *= 2;
                                queue = realloc(queue, qcap * sizeof(*queue));
                                if (!queue) cf_die(0, "out of memory walking CORE dependencies");
                            }
                            queue[qtail++] = (CoreSlice){ selected_sources[nselected - 1],
                                                          strlen(selected_sources[nselected - 1]) };
                        }
                        break;
                    }
                }
            }
        }
    }
    free(queue);
    free(seen_prelude);
#undef CORE_SELECT_CAP
    for (int k = 0; k < ngroupsrc; k++) core_index_clear(&group_index[k]);
    for (int g = 0; g < CF_RT_GROUP_COUNT; g++)
        if (group_preludes[g]) core_index_clear(&prelude_index[g]);

    char *text = malloc(RT_CORE_SOURCE_MAX);
    if (!text) cf_die(0, "cannot allocate CORE runtime source");
    size_t used = 0;
    text[0] = '\0';
    for (int g = 0; g < CF_RT_GROUP_COUNT; g++) {
        if (!group_used[g] || !group_preludes[g]) continue;
        bool dup = false;
        for (int pg = 0; pg < g; pg++) {
            if (group_used[pg] && group_preludes[pg] == group_preludes[g]) {
                dup = true;
                break;
            }
        }
        if (!dup) used = append_text(text, used, group_preludes[g]);
    }
    for (int i = 0; i < nselected; i++)
        used = append_text(text, used, selected_sources[i]);
    if (!used) {
        free(text);
        return NULL;
    }
    return text;
}

char *cf_rt_core_symbols_text(int group, const char *const *symbols, int nsymbols) {
    if (group < 0 || group >= CF_RT_GROUP_COUNT) return NULL;
    return cf_rt_core_symbols_groups_text(1u << group, symbols, nsymbols);
}

char *cf_rt_core_groups_text(uint32_t groups) {
    char *text = malloc(RT_CORE_SOURCE_MAX);
    if (!text) cf_die(0, "cannot allocate CORE runtime source");
    size_t used = 0;
    bool prelude_done[CF_RT_GROUP_COUNT] = { false };
    text[0] = '\0';
    for (int i = CF_RT_CAP_NONE + 1; i < CF_RT_CAP_COUNT; i++) {
        CfRtCap cap = (CfRtCap)i;
        if (cf_rt_cap_kind(cap) != CF_RT_KIND_CORE) continue;
        int group = cf_rt_cap_group(cap);
        if (group < 0 || group >= CF_RT_GROUP_COUNT) continue;
        if (!(groups & (1u << group))) continue;
        used = append_cap(text, used, cap, prelude_done);
    }
    if (used == 0) {
        free(text);
        return NULL;
    }
    return text;
}

char *cf_rt_core_group_text(int group) {
    if (group < 0 || group >= CF_RT_GROUP_COUNT) return NULL;
    return cf_rt_core_groups_text(1u << group);
}

static int compile_unit(char *text, const char *unit_name) {
    if (cf_fabric_init() != 0) cf_die(0, "failed to initialize JIT fabric for a CORE capability");

    /* Save what the caller owns; a CORE unit is a nested compile. */
    uint32_t saved_flags = g_cf.cli_flags;
    int      saved_lib   = g_cf.lib_mode;
    uint8_t *saved_unit  = g_cf.jit_unit_data;
    int      saved_data0 = g_cf.data_base;
    uint8_t *saved_buf   = g_cf.jit_buf;
    int      saved_par   = g_cf.par_threads;
    int      saved_unr   = g_cf.par_unroll;
    jmp_buf  saved_jmp;
    memcpy(&saved_jmp, &g_cf.err_jmpbuf, sizeof(jmp_buf));

    /* The unit is catalog text, so a diagnostic here means a compiler bug. It
     * must still not longjmp into the caller with this frame's state live. */
    if (setjmp(g_cf.err_jmpbuf) != 0) {
        if (cf_safe_getenv("CF_RT_CORE_TRACE"))
            fprintf(stderr, "[rt-core] unit error: '%s'\n", g_cf.last_err);
        /* cf_die formats into last_err, so preserve the nested diagnostic first. */
        char error[sizeof(g_cf.last_err)];
        memcpy(error, g_cf.last_err, sizeof(error));
        const char *detail = !strncmp(error, "cfabric: ", 9) ? error + 9 : error;
        free(text);
        g_cf.jit_buf       = saved_buf;
        g_cf.jit_unit_data = saved_unit;
        g_cf.lib_mode      = saved_lib;
        g_cf.cli_flags     = saved_flags;
        g_cf.data_base     = saved_data0;
        g_cf.par_threads   = saved_par;
        g_cf.par_unroll    = saved_unr;
        memcpy(&g_cf.err_jmpbuf, &saved_jmp, sizeof(jmp_buf));
        cf_die(0, "the CORE runtime unit does not compile: %s", *detail ? detail : "syntax error");
    }

    g_cf.jit_buf       = g_cf.jit_slab_cur;
    g_cf.jit_len       = 0;
    g_cf.jit_unit_data = NULL;
    g_cf.lib_mode      = 1;            /* per-unit data block, as cf_compile() does */
    g_cf.data_base     = 0;
    /* Callers are compiled later. Keep every exported runtime symbol until
     * those callers can bind it, even when pruning the user's own program. */
    g_cf.cli_flags    &= ~(CLI_VERILOG | CLI_BARE_METAL | CLI_HOSTED |
                           CLI_EMIT_ONLY | CLI_GPU_DUMP | CLI_GC_FUNCTIONS);
    g_cf.par_threads   = 0;
    g_cf.par_unroll    = 0;

    if (cf_safe_getenv("CF_RT_CORE_DUMP")) {
        FILE *dump = fopen(cf_safe_getenv("CF_RT_CORE_DUMP"), "w");
        if (dump) { fputs(text, dump); fclose(dump); }
    }
    int64_t unit_t0 = cf_now_ns();
    /* The CORE unit is compiler-internal support code; its frontend steps
     * must not appear in the trace of the program the user asked to build. */
    const char *saved_trace = getenv("CF_JIT_TRACE");
    char *trace_copy = saved_trace ? strdup(saved_trace) : NULL;
    if (saved_trace) unsetenv("CF_JIT_TRACE");
    cf_frontend_compile(CF_LANG_C, text, unit_name);
    if (saved_trace) setenv("CF_JIT_TRACE", trace_copy ? trace_copy : "", 1);
    free(trace_copy);
    int64_t unit_ms = cf_now_ns() - unit_t0;
    s_unit_ns += unit_ms;
    cf_fabric_flush_icache(g_cf.jit_buf, g_cf.jit_len);
    bind_unit_symbols(g_cf.jit_buf);
    free(text);

    if (cf_safe_getenv("CF_RT_CORE_TRACE"))
        fprintf(stderr, "[rt-core] unit %s: %u bytes, %.2f ms\n",
                unit_name ? unit_name : "<program>", (unsigned)g_cf.jit_len,
                (double)unit_ms / 1e6);
    else if (g_cf.cli_flags & CLI_DUMP_STATS)
        /* --stats is the number a reader has without setting an env var. */
        fprintf(stderr, "[CFabric runtime] unit %s: %u bytes, %.2f ms\n",
                unit_name ? unit_name : "<program>", (unsigned)g_cf.jit_len,
                (double)unit_ms / 1e6);

    /* Advance the slab past the unit: the program compiles there next. */
    uint32_t adv = (g_cf.jit_len + 15u) & ~15u;
    g_cf.jit_slab_cur = g_cf.jit_buf + adv;
    g_cf.jit_buf      = g_cf.jit_slab_cur;
    g_cf.jit_len      = 0;
    g_cf.jit_unit_data = saved_unit;
    g_cf.lib_mode      = saved_lib;
    g_cf.cli_flags     = saved_flags;
    g_cf.data_base     = saved_data0;
    g_cf.par_threads   = saved_par;
    g_cf.par_unroll    = saved_unr;
    memcpy(&g_cf.err_jmpbuf, &saved_jmp, sizeof(jmp_buf));
    return 1;
}

int cf_rt_core_prepare(const char *source, const char *unit_name) {
    char *text = cf_rt_core_unit_text(source);
    return text ? compile_unit(text, unit_name) : 0;
}

int cf_rt_core_prepare_group(int group, const char *unit_name) {
    char *text = cf_rt_core_group_text(group);
    return text ? compile_unit(text, unit_name) : 0;
}

int cf_rt_core_prepare_groups(uint32_t groups, const char *unit_name) {
    char *text = cf_rt_core_groups_text(groups);
    return text ? compile_unit(text, unit_name) : 0;
}

int cf_rt_core_prepare_symbols(uint32_t groups, const char *const *symbols,
                               int nsymbols, const char *unit_name) {
    char *text = cf_rt_core_symbols_groups_text(groups, symbols, nsymbols);
    return text ? compile_unit(text, unit_name) : 0;
}
#endif
