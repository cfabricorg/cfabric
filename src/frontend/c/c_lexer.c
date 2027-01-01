/* ============================================================================
 * CFabric — C99 Preprocessor & Lexer
 * Handles:
 *   - Line and block comments, line continuations
 *   - #define (object-like macros), #undef, #ifdef/#ifndef/#if/#else/#endif
 *   - #include "local.h" and virtualized <stdint.h>/<math.h>/<stdio.h>/...
 *   - Tokenization with line tracking
 * ============================================================================ */
#include "c_preprocess.h"
#include "cf_str.h"
#include "c_extended.h"
#ifndef CF_EMBED
#include "frontend/analysis.h"
#endif
#include "policy.h"
#include "c_virtual_decls.h"
#include "s390x_ebcdic.h"
#include "util.h"

#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#ifndef CF_EMBED
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#if defined(__aarch64__) && (defined(__APPLE__) || defined(__linux__)) && !defined(CF_EMBED)
#include <sys/mman.h>
#define CF_LEX_PREFIX 1
#endif

#if defined(__aarch64__) && defined(__ARM_NEON) && defined(__BYTE_ORDER__) && \
    __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
#define PP_ARM_NEON 1
#include <arm_neon.h>
#endif

#define MAX_MACRO_PARAMS 127
#define MAX_MACRO_EXP_DEPTH 512
#define MAX_PP_EXPR_DEPTH 512
#define MAX_INC_DEPTH 128

/* Zero-malloc mode (the default): preprocessor text lives in one static arena
 * and each buffer gets a fixed slice on first use. Exhausting a slice is a
 * diagnostic, never an allocation. --grow-buffers keeps the realloc path. */
#define PP_STATIC_SLICE      (16u * 1024u)
#define PP_STATIC_OUTPUT     (4u * 1024u * 1024u)
#define PP_STATIC_MACRO_TEXT (256u * 1024u)
#define PP_STATIC_MACRO_PARAMS (256u * 1024u)
#define PP_STATIC_BUF_COUNT  (2u + MAX_INC_DEPTH + 2u * (MAX_INC_DEPTH + 1u) + \
                              MAX_MACRO_EXP_DEPTH + 2u)
#ifdef CF_EMBED
/* The embedded build always grows buffers on the heap. */
#define PP_STATIC_ARENA_SIZE 1
#else
#define PP_STATIC_ARENA_SIZE (PP_STATIC_OUTPUT + PP_STATIC_MACRO_TEXT + PP_STATIC_MACRO_PARAMS + \
                              PP_STATIC_BUF_COUNT * PP_STATIC_SLICE)
#endif
static char   s_pp_arena[PP_STATIC_ARENA_SIZE];
static size_t s_pp_arena_used;

/* Direct-mapped dedup for string literals: identical literals share one slot
 * in g_cf.str_pool (and therefore one data-arena copy and one address).
 * Best-effort - a collision only costs a missed dedup, never correctness. */
#define LITERAL_DEDUP_SLOTS 1024u
static struct { uint32_t off, hash, len; } s_literal_dedup[LITERAL_DEDUP_SLOTS];

typedef struct {
    char *data;
    size_t len;
    size_t cap;
    size_t static_size;  /* slice size in zero-malloc mode; 0 = PP_STATIC_SLICE */
    bool   on_heap;      /* data came from realloc; free when returning to static */
} PpBuffer;

static PpBuffer s_macro_text = { .static_size = PP_STATIC_MACRO_TEXT };
static PpBuffer s_macro_params = { .static_size = PP_STATIC_MACRO_PARAMS };
static PpBuffer s_pp_output  = { .static_size = PP_STATIC_OUTPUT };
static PpBuffer s_inc_text[MAX_INC_DEPTH];
static PpBuffer s_inc_paths[MAX_INC_DEPTH + 1];
static PpBuffer s_logical_lines[MAX_INC_DEPTH + 1];
static PpBuffer s_substitutions[MAX_MACRO_EXP_DEPTH];
static PpBuffer s_va_joins[MAX_MACRO_EXP_DEPTH];
static PpBuffer s_if_exp;
static PpBuffer s_pthread_initializer;

typedef struct {
    size_t offset, length;
    const VirtualDeclBlock *block;
} VirtualDeclSpan;

static VirtualDeclSpan s_vdecl_spans[128];
static size_t s_vdecl_span_count;

static bool pp_is_static(const char *p) {
    uintptr_t v = (uintptr_t)p;
    uintptr_t lo = (uintptr_t)s_pp_arena;
    return v >= lo && v < lo + sizeof(s_pp_arena);
}

static void pp_detach_heap(PpBuffer *buf) {
    if (!buf->on_heap) return;
    free(buf->data);
    buf->data = NULL;
    buf->len = 0;
    buf->cap = 0;
    buf->on_heap = false;
}

/* Drop buffers grown by a previous translation unit when returning to static mode. */
static void pp_apply_static_policy(void) {
    pp_detach_heap(&s_macro_text);
    pp_detach_heap(&s_macro_params);
    pp_detach_heap(&s_pp_output);
    pp_detach_heap(&s_if_exp);
    pp_detach_heap(&s_pthread_initializer);
    for (int i = 0; i < MAX_INC_DEPTH; i++) pp_detach_heap(&s_inc_text[i]);
    for (int i = 0; i <= MAX_INC_DEPTH; i++) {
        pp_detach_heap(&s_inc_paths[i]);
        pp_detach_heap(&s_logical_lines[i]);
    }
    for (int i = 0; i < MAX_MACRO_EXP_DEPTH; i++) pp_detach_heap(&s_substitutions[i]);
    for (int i = 0; i < MAX_MACRO_EXP_DEPTH; i++) pp_detach_heap(&s_va_joins[i]);
}

static bool pp_try_reserve(PpBuffer *buf, size_t extra) {
    if (extra > SIZE_MAX - buf->len) return false;
    size_t need = buf->len + extra;
    if (!g_cf.allow_buffer_growth) {
        pp_detach_heap(buf);
        if (!buf->data) {
            size_t slice = buf->static_size ? buf->static_size : PP_STATIC_SLICE;
            if (slice > sizeof(s_pp_arena) - s_pp_arena_used) return false;
            buf->data = s_pp_arena + s_pp_arena_used;
            buf->cap = slice;
            s_pp_arena_used += slice;
        }
        return need <= buf->cap;
    }
    size_t cap = buf->cap ? buf->cap : 256;
    while (cap < need && cap <= SIZE_MAX / 2) cap *= 2;
    if (cap < need) cap = need;
    /* Switching to growth mode must not realloc a pointer into the arena, and
     * must keep the text already accumulated there. */
    if (buf->data && pp_is_static(buf->data)) {
        size_t keep = buf->len;
        char *copy = malloc(cap);
        if (!copy) return false;
        if (keep) memcpy(copy, buf->data, keep);
        buf->data = copy;
        buf->len = keep;
        buf->cap = cap;
        buf->on_heap = true;
        return true;
    }
    char *data = realloc(buf->data, cap);
    if (!data) return false;
    buf->data = data;
    buf->cap = cap;
    buf->on_heap = true;
    return true;
}

static inline void pp_reserve(PpBuffer *buf, size_t extra) {
    if (extra > buf->cap - buf->len && !pp_try_reserve(buf, extra))
        cf_die(0, g_cf.allow_buffer_growth
                  ? "cannot grow preprocessor buffer"
                  : "preprocessor buffer exceeds the static capacity (use --grow-buffers)");
}

static inline void pp_append(PpBuffer *buf, CfStr text) {
    if (!text.len) return;
    pp_reserve(buf, text.len);
    char *dst = buf->data + buf->len;
    if (text.len == 1) *dst = *text.ptr;
    else memcpy(dst, text.ptr, text.len);
    buf->len += text.len;
}

typedef struct {
    char    text[31];
    uint8_t len;
} MacroParam;

typedef struct {
    char     name[63];
    uint8_t  name_len;
    CfStr    body;
    size_t   body_off;  /* into s_macro_text when body.ptr is NULL */
    size_t   params_off;
    int32_t  next;      /* hash chain index plus one */
    int8_t   num_params; /* -1 = object-like */
    int8_t   variadic_index; /* first pack parameter index, or -1 */
    bool     variadic;
} MacroDef;

#ifdef CF_EMBED
#define PP_STATIC_MACROS 1
#define PP_STATIC_MACRO_SAVES 8
#else
#define PP_STATIC_MACROS 4096
#define PP_STATIC_MACRO_SAVES 64
#endif
static MacroDef s_static_macros[PP_STATIC_MACROS];
static MacroDef *s_macros = s_static_macros;
static size_t s_macro_capacity = PP_STATIC_MACROS;
static uint32_t s_macro_count;

/* Saved definitions for #pragma push_macro / pop_macro.  Bodies and parameter
 * lists live in the append-only macro buffers, so a snapshot is a plain
 * MacroDef copy. */
typedef struct {
    char     name[63];
    uint8_t  name_len;
    bool     defined;
    MacroDef def;
} MacroSave;
static MacroSave s_static_macro_saves[PP_STATIC_MACRO_SAVES];
static MacroSave *s_macro_saves = s_static_macro_saves;
static size_t s_macro_save_capacity = PP_STATIC_MACRO_SAVES;
static uint32_t s_macro_save_count;

/* Open hash index over s_macros.  `find_macro` is called for every identifier
 * in the source, so a linear scan is O(identifiers x macros): with Doom's ~1000
 * headers macros that was most of the compile time.  Chains are index+1 (0 =
 * empty) so the tables stay zero-initialised. */
#define MACRO_HASH_SIZE 4096u
static int32_t s_macro_head[MACRO_HASH_SIZE];
/* Reject most non-macros before hashing the whole identifier. Undefining a
 * macro may leave a filter bit set, which only adds an ordinary lookup. */
static uint64_t s_macro_lengths[1024];
static bool s_macro_has_newlines;

static unsigned macro_length_bucket(CfStr name) {
    unsigned first = (uint8_t)name.ptr[0];
    unsigned second = name.len > 1 ? (uint8_t)name.ptr[1] : 0;
    return (first * 11u + second) & 1023u;
}

static uint32_t macro_bucket(CfStr name) {
    return cf_str_hash(name) & (MACRO_HASH_SIZE - 1u);
}

static uint32_t macro_def_bucket(const MacroDef *m) {
    return macro_bucket(cf_str(m->name, m->name_len));
}

static void macro_index_insert(uint32_t idx) {
    uint32_t b = macro_def_bucket(&s_macros[idx]);
    CfStr name = cf_str(s_macros[idx].name, s_macros[idx].name_len);
    s_macro_lengths[macro_length_bucket(name)] |= UINT64_C(1) << name.len;
    s_macros[idx].next = s_macro_head[b];
    s_macro_head[b] = (int32_t)idx + 1;
}
/* ---- pp_buf line -> original source line ----------------------------------
 * The preprocessor inlines #include bodies and virtual <stdio.h>-style headers
 * straight into pp_buf, so counting newlines in pp_buf -- which is all the
 * tokenizer did -- drifts from the real source line by the length of everything
 * inlined ahead of it: an error on line 2 of a file that includes <stdio.h>
 * reported "line 31", and one after a 40-line local header reported "line 43".
 *
 * The mapping is piecewise slope-1 (inside one file both counters advance
 * together) with jumps only at include boundaries and directives that swallow
 * source lines without emitting matching newlines.  So a checkpoint is recorded
 * whenever `src_line - pp_line` changes, and the tokenizer -- which walks
 * pp_buf strictly forward -- advances an index through them in O(1).
 * If the table fills we stop recording and diagnostics fall back to the old
 * pp-relative number rather than truncating the map. */
#define LINE_MAP_MAX 65536
typedef struct { uint32_t pp_line; int32_t delta; uint16_t file; } LineMapEntry;
static CF_SCRATCH(LineMapEntry, s_line_map, LINE_MAP_MAX);
#ifdef CF_EMBED
#include "embed/embed.h"
#define PP_CURRENT_FILE() cf_embed_current_file()
#else
#define PP_CURRENT_FILE() 0
#endif
static uint32_t s_line_map_n;
static uint32_t s_pp_line;   /* newlines written into pp_buf so far */
static uint32_t s_pp_counter;   /* __COUNTER__ expansions so far this TU */
static int s_source_line;

typedef struct {
    uint32_t nl, map_index, line;
    size_t span_index;
} LexerCursor;

#ifdef CF_LEX_PREFIX
static size_t s_lex_prefix_target;
static void try_lex_prefix(void);
#endif

#ifndef CF_EMBED
/* ---- Included-file text cache ---------------------------------------------
 * Doom's 82 translation units include the same ~40 headers, so a link run reads
 * the same small file 3,608 times: 37 ms of the 80 ms lex phase, all of it
 * open()/read()/close().  The text is kept and revalidated against (mtime, size)
 * from stat(), so editing a header between compiles is still picked up even in a
 * long-lived process.  There is no eviction: once the arena is full, further
 * files are just read the old way -- slower, never wrong. */
#define INC_CACHE_FILES 192
#define INC_CACHE_ARENA (2u * 1024u * 1024u)
#define INC_CACHE_MAX_FILE (256u * 1024u)

typedef struct {
    CfStr    path;
    int64_t  mtime_ns;
    int64_t  size;
    uint32_t off;
    /* Multiple-include optimisation: when the file is wrapped in a classic
     * include guard (or starts with #pragma once) a repeat include can be
     * skipped without reading or preprocessing it again.  guard_off/len name
     * the guard macro inside the arena; kind 2 = #pragma once and `seen`
     * records that it has been processed at least once. */
    uint32_t guard_off;
    uint16_t guard_len;
    uint8_t  guard_kind;
    uint8_t  seen;
} IncCacheFile;

static IncCacheFile s_inc_cache[INC_CACHE_FILES];
static uint32_t     s_inc_cache_count;
static char         s_inc_cache_arena[INC_CACHE_ARENA];
static uint32_t     s_inc_cache_used;

static int64_t inc_mtime_ns(const struct stat *st) {
#if defined(__APPLE__)
    return (int64_t)st->st_mtimespec.tv_sec * 1000000000 + st->st_mtimespec.tv_nsec;
#elif defined(_WIN32)
    return (int64_t)st->st_mtime * 1000000000LL;
#else
    return (int64_t)st->st_mtim.tv_sec * 1000000000 + st->st_mtim.tv_nsec;
#endif
}
#endif

static void pp_emit_char(char c) {
    pp_reserve(&s_pp_output, 1);
    s_pp_output.data[s_pp_output.len++] = c;
    if (c == '\n') s_pp_line++;
}

void cf_pp_emit_str(const char *s) {
    const char *end = s;
    while (*end) {
        if (*end++ == '\n') s_pp_line++;
    }
    pp_append(&s_pp_output, cf_str_between(s, end));
}

void cf_pp_emit_decls(CfStr text, const VirtualDeclBlock *block) {
    if (s_vdecl_span_count < sizeof(s_vdecl_spans) / sizeof(*s_vdecl_spans)) {
        s_vdecl_spans[s_vdecl_span_count++] = (VirtualDeclSpan){s_pp_output.len, text.len, block};
    }
    pp_append(&s_pp_output, text);
    s_pp_line += block->lines;
}

static int find_macro(CfStr name) {
    if (!name.len || name.len > sizeof(s_macros[0].name)) return -1;
    if (!(s_macro_lengths[macro_length_bucket(name)] & (UINT64_C(1) << name.len))) return -1;
    for (int32_t e = s_macro_head[macro_bucket(name)]; e; e = s_macros[e - 1].next) {
        const MacroDef *m = &s_macros[e - 1];
        if (cf_str_eq(cf_str(m->name, m->name_len), name)) return e - 1;
    }
    return -1;
}

void cf_pp_define_macro(CfStr name, CfStr body, const CfStr *params, int nparams,
                  bool variadic, bool stable) {
    if (!name.len) return;
    if (name.len > sizeof(s_macros[0].name))
        cf_die(0, "macro name too long (%zu bytes, max %zu)", name.len, sizeof(s_macros[0].name));
    if (!s_macro_has_newlines && body.len && memchr(body.ptr, '\n', body.len)) s_macro_has_newlines = true;
    int idx = find_macro(name);
    if (idx < 0) {
        if (s_macro_count == s_macro_capacity) {
            if (!g_cf.allow_buffer_growth)
                cf_die(0, "too many #define macros (max %d, use --grow-buffers)", PP_STATIC_MACROS);
            size_t capacity = s_macro_capacity ? 2 * s_macro_capacity : 256;
            if (capacity > INT32_MAX || capacity > SIZE_MAX / sizeof(*s_macros))
                cf_die(0, "macro table overflow");
            MacroDef *macros = realloc(s_macros, capacity * sizeof(*macros));
            if (!macros) cf_die(0, "cannot grow macro table");
            s_macros = macros;
            s_macro_capacity = capacity;
        }
        idx = (int)s_macro_count++;
        memcpy(s_macros[idx].name, name.ptr, name.len);
        s_macros[idx].name_len = (uint8_t)name.len;
        macro_index_insert((uint32_t)idx);
    }
    MacroDef *m = &s_macros[idx];
    m->body = body.len ? body : CF_STR_LIT("");
    if (!stable && body.len) {
        m->body_off = s_macro_text.len;
        pp_append(&s_macro_text, body);
        m->body.ptr = NULL;
    }
    m->num_params = (int8_t)nparams;
    m->variadic = variadic;
    m->variadic_index = variadic ? (int8_t)nparams : -1;
    m->params_off = s_macro_params.len;
    if (nparams > 0) pp_reserve(&s_macro_params, (size_t)nparams * sizeof(MacroParam));
    for (int i = 0; i < nparams; i++) {
        MacroParam *p = (MacroParam *)(s_macro_params.data + s_macro_params.len);
        memcpy(p->text, params[i].ptr, params[i].len);
        p->len = (uint8_t)params[i].len;
        s_macro_params.len += sizeof(*p);
    }
}

bool cf_pp_macro_defined(CfStr name) {
    return find_macro(name) >= 0;
}

void cf_pp_define_byte_initializer(CfStr name, const void *value, size_t size) {
    const unsigned char *bytes = value;
    while (size > 1 && bytes[size - 1] == 0) size--;
    PpBuffer *body = &s_pthread_initializer;
    body->len = 0;
    pp_append(body, CF_STR_LIT("{{"));
    for (size_t i = 0; i < size; i++) {
        char number[8];
        snprintf(number, sizeof(number), "%u,", bytes[i]);
        pp_append(body, cf_str_cstr(number));
    }
    pp_append(body, CF_STR_LIT("}}"));
    cf_pp_define_macro(name, cf_str(body->data, body->len), NULL, -1, false, false);
}

static void macro_index_unlink(uint32_t idx) {
    uint32_t b = macro_def_bucket(&s_macros[idx]);
    int32_t *p = &s_macro_head[b];
    while (*p && *p != (int32_t)idx + 1) p = &s_macros[*p - 1].next;
    if (*p) *p = s_macros[idx].next;
}

static void macro_table_grow(void) {
    if (s_macro_count < s_macro_capacity) return;
    if (!g_cf.allow_buffer_growth)
        cf_die(0, "too many #define macros (max %d, use --grow-buffers)", PP_STATIC_MACROS);
    size_t capacity = s_macro_capacity ? 2 * s_macro_capacity : 256;
    if (capacity > INT32_MAX || capacity > SIZE_MAX / sizeof(*s_macros))
        cf_die(0, "macro table overflow");
    MacroDef *macros = realloc(s_macros, capacity * sizeof(*macros));
    if (!macros) cf_die(0, "cannot grow macro table");
    s_macros = macros;
    s_macro_capacity = capacity;
}

static void macro_table_insert_copy(const MacroDef *def) {
    macro_table_grow();
    uint32_t idx = s_macro_count++;
    s_macros[idx] = *def;
    macro_index_insert(idx);
}

static void undef_macro(CfStr name);

static void push_macro(CfStr name) {
    if (!name.len) return;
    if (name.len > sizeof(s_macros[0].name))
        cf_die(0, "macro name too long (%zu bytes, max %zu)", name.len, sizeof(s_macros[0].name));
    if (s_macro_save_count == s_macro_save_capacity) {
        if (!g_cf.allow_buffer_growth)
            cf_die(0, "too many pushed macros (max %d, use --grow-buffers)", PP_STATIC_MACRO_SAVES);
        size_t capacity = s_macro_save_capacity ? 2 * s_macro_save_capacity : 16;
        if (capacity > INT32_MAX || capacity > SIZE_MAX / sizeof(*s_macro_saves))
            cf_die(0, "macro save stack overflow");
        MacroSave *saves = realloc(s_macro_saves, capacity * sizeof(*saves));
        if (!saves) cf_die(0, "cannot grow macro save stack");
        s_macro_saves = saves;
        s_macro_save_capacity = capacity;
    }
    MacroSave *s = &s_macro_saves[s_macro_save_count++];
    memset(s, 0, sizeof(*s));
    memcpy(s->name, name.ptr, name.len);
    s->name_len = (uint8_t)name.len;
    int idx = find_macro(name);
    if (idx >= 0) {
        s->defined = true;
        s->def = s_macros[idx];
    }
}

static void pop_macro(CfStr name) {
    if (!name.len) return;
    int found = -1;
    for (uint32_t i = s_macro_save_count; i > 0; i--) {
        MacroSave *s = &s_macro_saves[i - 1];
        if (s->name_len == name.len && memcmp(s->name, name.ptr, name.len) == 0) {
            found = (int)(i - 1);
            break;
        }
    }
    if (found < 0) return;
    MacroSave saved = s_macro_saves[found];
    /* Keep stack ordering: drop the matched entry and anything pushed after
     * it, as its contents were nested inside this one. */
    s_macro_save_count = (uint32_t)found;
    undef_macro(name);
    if (saved.defined) macro_table_insert_copy(&saved.def);
}

static void macro_pragma(const char *p, const char *end, bool push) {
    while (p < end && (*p == ' ' || *p == '\t')) p++;
    if (p >= end || *p != '(') return;
    p++;
    while (p < end && (*p == ' ' || *p == '\t')) p++;
    if (p >= end || *p != '"') return;
    const char *start = ++p;
    while (p < end && *p != '"') p++;
    if (p >= end) return;
    CfStr name = cf_str(start, (size_t)(p - start));
    if (push) push_macro(name);
    else      pop_macro(name);
}

static void undef_macro(CfStr name) {
    int idx = find_macro(name);
    if (idx < 0) return;
    uint32_t last = --s_macro_count;
    macro_index_unlink((uint32_t)idx);
    if ((uint32_t)idx != last) {
        /* swap-remove: move the last entry into the hole and re-index it */
        s_macros[idx] = s_macros[last];
        macro_index_unlink(last);
        macro_index_insert((uint32_t)idx);
    }
}

/* ASCII identifier bytes: 1 can continue a name, 2 can also start one. */
static const unsigned char ident_class[256] = {
    ['0'] = 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    ['A'] = 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2,
    ['N'] = 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2,
    ['_'] = 2,
    ['a'] = 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2,
    ['n'] = 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2
};

static bool is_ident_start(char c) {
    return ident_class[(unsigned char)c] == 2;
}

static bool is_ident_char(char c) {
    return ident_class[(unsigned char)c] != 0;
}

static void preprocess_text(const char *src, int depth, CfStr dir, bool stable);

static const char *skip_quoted(const char *p, const char *end) {
    char quote = *p++;
    while (p < end && *p != quote) {
        if (*p == '\\' && p + 1 < end) p++;
        p++;
    }
    return p < end ? p + 1 : p;
}

/* L"..." / L'...' (and u/U/u8 forms) are one preprocessing token, so an
 * identifier-like prefix must not be macro-expanded. */
static bool pp_skip_prefixed_literal(const char *p, const char *end, const char **next) {
    if (p >= end || (*p != 'L' && *p != 'u' && *p != 'U')) return false;
    size_t n = (*p == 'u' && p + 1 < end && p[1] == '8') ? 2u : 1u;
    if (p + n >= end || (p[n] != '"' && p[n] != '\'')) return false;
    *next = skip_quoted(p + n, end);
    return true;
}

static const char *pp_number_end(const char *p, const char *end) {
    const char *digit = p + (*p == '.');
    if (digit == end || *digit < '0' || *digit > '9') return p;
    p = digit + 1;
    while (p < end) {
        if (is_ident_char(*p) || *p == '.') p++;
        else if (*p == '\'' && g_cf.c_std == 23 && p + 1 < end && is_ident_char(p[1])) p++;
        else if ((*p == '+' || *p == '-') && strchr("eEpP", p[-1])) p++;
        else break;
    }
    return p;
}

static bool is_pp_space(char c) {
    return c == ' ' || c == '\t';
}

static bool is_pp_expr_space(char c) {
    return is_pp_space(c) || c == '\r' || c == '\n' || c == '\v' || c == '\f';
}

static const char *pp_expr_skip_space(const char *p, const char *end) {
    while (p < end && is_pp_expr_space(*p)) p++;
    return p;
}

/* Explicit requests for real-mode services before DOS32 enters protected mode. */
static void dos_pragma(const char *p, const char *end, int line) {
    const char *kw = pp_expr_skip_space(p, end);
    p = kw;
    while (p < end && !is_pp_expr_space(*p)) ++p;
    if (!cf_str_eq(cf_str_between(kw, p), CF_STR_LIT("dos"))) return;
    kw = p = pp_expr_skip_space(p, end);
    while (p < end && !is_pp_expr_space(*p)) ++p;
    CfStr service = cf_str_between(kw, p);
    p = pp_expr_skip_space(p, end);
    while (end > p && is_pp_expr_space(end[-1])) --end;
    if (cf_str_eq(service, CF_STR_LIT("vga13")) && p == end) {
        g_cf.dos_vga13 = true;
    } else if (cf_str_eq(service, CF_STR_LIT("preload"))) {
        if (end - p < 3 || *p != '"' || end[-1] != '"' ||
            memchr(p + 1, '"', end - p - 2) || (size_t)(end - p - 2) >= sizeof(g_cf.dos_preload))
            cf_die(line, "DOS preload expects a quoted path of 1 to 63 bytes");
        if (g_cf.dos_preload[0]) cf_die(line, "only one DOS preload is supported");
        memcpy(g_cf.dos_preload, p + 1, end - p - 2);
        g_cf.dos_preload[end - p - 2] = 0;
    } else cf_die(line, "expected #pragma cf dos vga13 or #pragma cf dos preload \"path\"");
}

static void append_macro_chunk(PpBuffer *out, CfStr text, bool separate) {
    if (separate && out->len && text.len) {
        char left = out->data[out->len - 1], right = text.ptr[0];
        if ((is_ident_char(left) && is_ident_char(right)) ||
            (left == '.' && (right == '.' || (right >= '0' && right <= '9'))) ||
            (right == '.' && left >= '0' && left <= '9') ||
            (right == '=' && strchr("+-*/%&|^!=<>", left)) ||
            (left == right && strchr("+-&|<>#", left)) ||
            (left == '-' && right == '>') || (left == '/' && (right == '/' || right == '*')) ||
            (left == '<' && (right == ':' || right == '%')) ||
            (left == '%' && (right == ':' || right == '>')) || (left == ':' && right == '>'))
            pp_append(out, CF_STR_LIT(" "));
    }
    pp_append(out, text);
}

static int macro_param_index(const MacroDef *m, CfStr name) {
    if (m->variadic && cf_str_eq(name, CF_STR_LIT("__VA_ARGS__")))
        return m->variadic_index >= 0 ? m->variadic_index : m->num_params;
    for (int i = 0; i < m->num_params; i++) {
        const MacroParam *p = (const MacroParam *)(s_macro_params.data + m->params_off) + i;
        if (cf_str_eq(cf_str(p->text, p->len), name)) return i;
    }
    return -1;
}

static const char *macro_args(const char *p, const char *end, const MacroDef *m,
                              CfStr *args, int *nargs) {
    const char *start = p;
    int depth = 0;
    while (p < end) {
        if (*p == '"' || *p == '\'') {
            p = skip_quoted(p, end);
            continue;
        }
        if (depth == 0 && (*p == ')' || (*p == ',' && (!m->variadic || *nargs < m->num_params)))) {
            const char *tail = p;
            while (start < tail && is_pp_space(*start)) start++;
            while (tail > start && is_pp_space(tail[-1])) tail--;
            CfStr arg = cf_str_between(start, tail);
            /* A () invocation of a pure-pack macro (COUNT_ARGS()) has an
             * empty pack, not one empty argument: only collect the phantom
             * empty argument when the macro has fixed parameters. */
            int fixed_params = m->variadic
                ? (m->variadic_index >= 0 ? (int)m->variadic_index : (int)m->num_params)
                : (int)m->num_params;
            if (*p == ',' || *nargs || arg.len || fixed_params > 0) {
                if (*nargs >= MAX_MACRO_PARAMS + m->variadic)
                    cf_die(0, "too many macro arguments (max %d)", MAX_MACRO_PARAMS);
                args[(*nargs)++] = arg;
            }
            if (*p == ')') return p + 1;
            start = p + 1;
        } else if (*p == '(') {
            depth++;
        } else if (*p == ')') {
            depth--;
        }
        p++;
    }
    return p;
}

static void stringify_arg(PpBuffer *out, CfStr arg) {
    /* Standard whitespace rule: each whitespace run between tokens becomes
     * one space, leading/trailing runs are deleted.  A run we inserted
     * ourselves purely to stop re-lexing from forming a line or block
     * comment (append_macro_chunk) must not survive: the original tokens
     * were adjacent. */
    pp_append(out, CF_STR_LIT("\""));
    const char *p = arg.ptr;
    const char *end = arg.ptr + arg.len;
    bool pending_space = false;
    char prev = 0;
    while (p < end) {
        char ch = *p;
        if (ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r' || ch == '\v' || ch == '\f') {
            pending_space = true;
            p++;
            continue;
        }
        if (pending_space && prev) {
            bool comment_pair = prev == '/' && (ch == '/' || ch == '*');
            if (!comment_pair) pp_append(out, CF_STR_LIT(" "));
        }
        pending_space = false;
        if (ch == '"' || ch == '\\') pp_append(out, CF_STR_LIT("\\"));
        pp_append(out, cf_str_between(p, p + 1));
        prev = ch;
        p++;
    }
    pp_append(out, CF_STR_LIT("\""));
}

typedef struct MacroTail {
    const char *pos, *end;
    struct MacroTail *outer;
} MacroTail;

typedef struct MacroExpansion {
    int index;
    const struct MacroExpansion *outer;
} MacroExpansion;

enum MacroExpandFlags { EXPAND_SEPARATE = 1, EXPAND_CONDITION = 2 };

/* Arguments of the macro invocations and parameters of the #defines being
 * processed, one block each, innermost first.  Expansion and #include
 * recurse, so the blocks are kept off the stack, and spare ones are reused. */
typedef struct MacroArgBlock {
    struct MacroArgBlock *next;
    CfStr args[MAX_MACRO_PARAMS + 1];
} MacroArgBlock;

static MacroArgBlock *s_macro_arg_blocks, *s_spare_macro_arg_blocks;

static CfStr *acquire_macro_args(void) {
    MacroArgBlock *block = s_spare_macro_arg_blocks;
    if (block) {
        s_spare_macro_arg_blocks = block->next;
    } else {
        block = malloc(sizeof(*block));
        if (!block) cf_die(0, "cannot allocate macro arguments");
    }
    block->next = s_macro_arg_blocks;
    s_macro_arg_blocks = block;
    return block->args;
}

static void release_macro_args(void) {
    MacroArgBlock *block = s_macro_arg_blocks;
    s_macro_arg_blocks = block->next;
    block->next = s_spare_macro_arg_blocks;
    s_spare_macro_arg_blocks = block;
}

static bool expand_to_buf(CfStr input, int depth, PpBuffer *out, MacroTail *tail,
                          const MacroExpansion *active, unsigned flags);

static bool next_to_paste(const char *start, const char *end, const char *left, const char *right) {
    while (left > start && is_pp_space(left[-1])) left--;
    while (right < end && is_pp_space(*right)) right++;
    return (left - start >= 2 && left[-2] == '#' && left[-1] == '#') ||
           (end - right >= 2 && right[0] == '#' && right[1] == '#');
}

static CfStr substitute_macro(const MacroDef *m, CfStr body, const CfStr *args, int nargs,
                              int depth, const MacroExpansion *active, unsigned condition) {
    const char *p = body.ptr;
    const char *end = p + body.len;
    const char *segment = p;
    PpBuffer *out = &s_substitutions[depth];
    out->len = 0;
    /* Per-parameter __COUNTER__ snapshot: an argument mentioning
     * __COUNTER__ must expand identically at every substitution site
     * in this body (e.g. __rcu_dereference_check declares and uses a
     * __UNIQUE_ID(rcu) variable), so re-expansions replay the counter
     * from the first expansion's start and restore its end state. */
    uint32_t arg_ctr_start[MAX_MACRO_PARAMS + 2] = {0};
    uint32_t arg_ctr_delta[MAX_MACRO_PARAMS + 2] = {0};
    bool arg_ctr_seen[MAX_MACRO_PARAMS + 2] = {0};
    bool separate = false;
    bool empty_operand = false;
    enum { NO_PASTE, PASTE_TOKEN, PASTE_EMPTY } pending = NO_PASTE;
    while (p < end) {
        if (is_pp_space(*p)) { p++; continue; }
        bool placemarker = false;
        const char *start = p;
        const char *number_end = pp_number_end(p, end);
        const char *pref_end;
        if (pp_skip_prefixed_literal(p, end, &pref_end)) {
            p = pref_end;
        } else if (*p == '"' || *p == '\'') {
            p = skip_quoted(p, end);
        } else if (number_end != p) {
            p = number_end;
        } else if (*p == '#' && p + 1 < end && p[1] == '#') {
            append_macro_chunk(out, cf_str_between(segment, start), separate);
            /* An empty left operand never pastes with an earlier source token. */
            if (!empty_operand)
                while (out->len && is_pp_space(out->data[out->len - 1])) out->len--;
            p += 2;
            while (p < end && is_pp_space(*p)) p++;
            /* GNU , ## __VA_ARGS__ elides the comma only for an omitted pack.
             * Named packs (`## input`) behave the same. */
            {
                const char *pk_end = p;
                while (pk_end < end && is_ident_char(*pk_end)) pk_end++;
                CfStr pkname = cf_str_between(p, pk_end);
                bool is_va = m->variadic && pkname.len &&
                    ((m->variadic_index < 0 && cf_str_eq(pkname, CF_STR_LIT("__VA_ARGS__"))) ||
                     (m->variadic_index >= 0 && macro_param_index(m, pkname) == m->variadic_index));
                bool pack_empty = m->variadic_index >= 0 ? (nargs <= m->variadic_index)
                                                         : (nargs == m->num_params);
                if (!empty_operand && is_va && out->len && out->data[out->len - 1] == ',') {
                    if (pack_empty) out->len--;
                    else pp_append(out, CF_STR_LIT(" "));
                }
            }
            segment = p;
            separate = empty_operand;
            pending = empty_operand ? PASTE_EMPTY : PASTE_TOKEN;
            continue;
        } else if (*p == '#' || is_ident_start(*p)) {
            bool stringify = *p == '#';
            if (stringify) {
                p++;
                while (p < end && is_pp_space(*p)) p++;
            }
            const char *id = p;
            while (p < end && is_ident_char(*p)) p++;
            if (!stringify && m->variadic && cf_str_eq(cf_str_between(id, p), CF_STR_LIT("__VA_OPT__"))) {
                const char *q = p;
                while (q < end && is_pp_space(*q)) q++;
                if (q < end && *q == '(') {
                    q++;
                    const char *opt_start = q;
                    int paren = 1;
                    while (q < end && paren > 0) {
                        if (*q == '"' || *q == '\'') {
                            char quote = *q++;
                            while (q < end && *q != quote) {
                                if (*q == '\\' && q + 1 < end) q++;
                                q++;
                            }
                            if (q < end) q++;
                            continue;
                        }
                        if (*q == '(') paren++;
                        else if (*q == ')') {
                            paren--;
                            if (paren == 0) break;
                        }
                        q++;
                    }
                    const char *opt_end = q;
                    if (q < end && *q == ')') q++;
                    append_macro_chunk(out, cf_str_between(segment, start), separate);
                    bool has_va = m->variadic_index >= 0 && m->variadic_index < m->num_params
                        ? (nargs > m->variadic_index && args[m->variadic_index].len > 0)
                        : (nargs > m->num_params && args[m->num_params].len > 0);
                    if (has_va) {
                        expand_to_buf(cf_str_between(opt_start, opt_end), depth + 1, out,
                                      NULL, active, EXPAND_SEPARATE | condition);
                    }
                    p = q;
                    segment = p;
                    separate = true;
                    continue;
                }
            }
            int idx = macro_param_index(m, cf_str_between(id, p));
            if (idx >= 0 && (idx < nargs || (m->variadic && (idx == m->num_params ||
                        (m->variadic_index >= 0 && idx == m->variadic_index))))) {
                CfStr arg = idx < nargs ? args[idx] : CF_STR_LIT("");
                if (m->variadic && m->variadic_index >= 0 && idx == m->variadic_index &&
                    nargs > idx + 1) {
                    /* Named variadic parameter: the pack is every remaining
                     * argument, rejoined with commas. */
                    PpBuffer *jb = &s_va_joins[depth];
                    jb->len = 0;
                    for (int j = idx; j < nargs; j++) {
                        if (j > idx) pp_append(jb, CF_STR_LIT(","));
                        pp_append(jb, args[j]);
                    }
                    arg = cf_str(jb->data, jb->len);
                }
                append_macro_chunk(out, cf_str_between(segment, start), separate);
                bool paste = next_to_paste(body.ptr, end, start, p);
                if (stringify) stringify_arg(out, arg);
                /* AUDIT[RED] C-05 (source): ## token pasting pre-expands function-like args and injects space */
                else if (paste) {
                    /* Paste operands that are themselves macro invocations
                     * (the two-level __PASTE(__PASTE(...), __COUNTER__)
                     * idiom) must expand first: after substitution the
                     * rescan would paint the inner macro as active and
                     * leave it unexpanded. */
                    /* An operand adjacent to ## substitutes its argument
                     * unexpanded: expanding a lone identifier naming an
                     * object-like macro (READ -> 0) would paste the
                     * expansion (`REQ_OP_ 0`) instead of the name
                     * (`REQ_OP_READ`).  Invocation-shaped arguments still
                     * expand first for the two-level __PASTE idiom above. */
                    const char *a0 = arg.ptr, *a1 = arg.ptr + arg.len;
                    while (a0 < a1 && is_pp_space(*a0)) a0++;
                    while (a1 > a0 && is_pp_space(a1[-1])) a1--;
                    const char *a2 = a0;
                    while (a2 < a1 && is_ident_char(*a2)) a2++;
                    int mi = (a2 > a0 && a2 == a1 && is_ident_start(*a0))
                                 ? find_macro(cf_str_between(a0, a2)) : -1;
                    if (mi >= 0 && s_macros[mi].num_params < 0)
                        pp_append(out, cf_str_between(a0, a2));
                    else
                        expand_to_buf(arg, depth + 1, out, NULL, active, condition);
                    placemarker = !arg.len && pending != PASTE_TOKEN;
                } else {
                    if (idx >= 0 && idx <= MAX_MACRO_PARAMS && arg_ctr_seen[idx]) {
                        s_pp_counter = arg_ctr_start[idx];
                        expand_to_buf(arg, depth + 1, out, NULL, active, EXPAND_SEPARATE | condition);
                        s_pp_counter = arg_ctr_start[idx] + arg_ctr_delta[idx];
                    } else {
                        uint32_t ctr0 = s_pp_counter;
                        expand_to_buf(arg, depth + 1, out, NULL, active, EXPAND_SEPARATE | condition);
                        if (idx >= 0 && idx <= MAX_MACRO_PARAMS) {
                            arg_ctr_start[idx] = ctr0;
                            arg_ctr_delta[idx] = s_pp_counter - ctr0;
                            arg_ctr_seen[idx] = true;
                        }
                    }
                }
                segment = p;
                /* The substituted argument is a complete preprocessing token;
                 * tokens that follow it in the body must not merge with it
                 * (e.g. `+` pasted from an empty operand followed by `+`). */
                separate = true;
            } else if (stringify) {
                append_macro_chunk(out, cf_str_between(segment, start), separate);
                segment = p;
            }
        } else {
            p++;
        }
        empty_operand = placemarker;
        pending = NO_PASTE;
    }
    if (segment == body.ptr) return body;
    append_macro_chunk(out, cf_str_between(segment, end), separate);
    return out->len ? cf_str(out->data, out->len) : CF_STR_LIT("");
}

static bool macro_is_active(int index, const MacroExpansion *active) {
    for (; active; active = active->outer) {
        if (index == active->index) return true;
    }
    return false;
}

static const char *pp_defined_operand(const char *p, const char *end, CfStr *operand) {
    p = pp_expr_skip_space(p, end);
    bool paren = p < end && *p == '(';
    if (paren) p = pp_expr_skip_space(p + 1, end);
    const char *name = p;
    if (p == end || !is_ident_start(*p)) cf_die(s_source_line, "expected identifier after defined");
    do { p++; } while (p < end && is_ident_char(*p));
    if (operand) *operand = cf_str_between(name, p);
    if (paren) {
        p = pp_expr_skip_space(p, end);
        if (p == end || *p != ')') cf_die(s_source_line, "expected ')' after defined operand");
        p++;
    }
    return p;
}

/* A top-level condition without substitutions can keep its source slice. */
static bool expand_to_buf(CfStr input, int exp_depth, PpBuffer *out, MacroTail *tail,
                          const MacroExpansion *active, unsigned flags) {
    CF_CHECK_STACK();
    if (exp_depth == MAX_MACRO_EXP_DEPTH) cf_die(0, "macro expansion is too deep");
    bool separate = flags & EXPAND_SEPARATE;
    unsigned condition = flags & EXPAND_CONDITION;
    const char *p = input.ptr;
    const char *end = p + input.len;
    const char *segment = p;
    while (p < end) {
        const char *start = p;
        const char *pref_end;
        if (pp_skip_prefixed_literal(p, end, &pref_end)) {
            p = pref_end;
            continue;
        }
        if (is_ident_start(*p)) {
            do { p++; } while (p < end && is_ident_char(*p));
            CfStr name = cf_str_between(start, p);
            if (condition && cf_str_eq(name, CF_STR_LIT("defined"))) {
                /* Leave the operand for the evaluator without expanding it. */
                p = pp_defined_operand(p, end, NULL);
                continue;
            }
            int idx = find_macro(name);
            if (idx >= 0 && !macro_is_active(idx, active)) {
                if (cf_str_eq(name, CF_STR_LIT("__COUNTER__"))) {
                    char number[16];
                    snprintf(number, sizeof(number), "%u", s_pp_counter++);
                    append_macro_chunk(out, cf_str_between(segment, start), separate);
                    append_macro_chunk(out, cf_str_cstr(number), separate);
                    segment = p;
                    separate = true;
                    continue;
                }
                if (cf_str_eq(name, CF_STR_LIT("__LINE__"))) {
                    char number[16];
                    snprintf(number, sizeof(number), "%d", s_source_line);
                    append_macro_chunk(out, cf_str_between(segment, start), separate);
                    append_macro_chunk(out, cf_str_cstr(number), separate);
                    segment = p;
                    separate = true;
                    continue;
                }
                const MacroDef *m = &s_macros[idx];
                CfStr text = m->body;
                if (!text.ptr) text.ptr = s_macro_text.data + m->body_off;
                bool args_from_tail = false;
                if (m->num_params >= 0) {
                    const char *q = p;
                    const char *args_end = end;
                    MacroTail *caller = NULL;
                    for (;;) {
                        while (q < args_end && is_pp_space(*q)) q++;
                        if (q < args_end) break;
                        caller = caller ? caller->outer : tail;
                        if (!caller) break;
                        q = caller->pos;
                        args_end = caller->end;
                    }
                    if (q == args_end || *q != '(') continue;
                    CfStr *args = acquire_macro_args();
                    int nargs = 0;
                    q = macro_args(q + 1, args_end, m, args, &nargs);
                    if (caller) caller->pos = q;
                    else p = q;
                    args_from_tail = caller != NULL;
                    text = substitute_macro(m, text, args, nargs, exp_depth, active, condition);
                    release_macro_args();
                }
                append_macro_chunk(out, cf_str_between(segment, start), separate);
                MacroTail next = {p, end, tail};
                MacroExpansion expansion = {idx, active};
                /* When the argument list comes from the surrounding token
                 * stream, its tokens are not hidden by the macros being
                 * expanded here: the replacement list can bring an outer
                 * macro name back and that name is then expandable. */
                if (args_from_tail) expansion.outer = NULL;
                expand_to_buf(text, exp_depth + 1, out, &next, &expansion, EXPAND_SEPARATE | condition);
                segment = p = next.pos;
                separate = true;
            }
        } else if (*p == '"' || *p == '\'') {
            p = skip_quoted(p, end);
        } else {
            const char *next = pp_number_end(p, end);
            p = next != p ? next : p + 1;
        }
    }
    if (condition && !exp_depth && segment == input.ptr) return false;
    append_macro_chunk(out, cf_str_between(segment, end), separate);
    return true;
}

/* Expand straight into pp_buf, which backs identifier tokens. */
static void expand_line_with_macros(CfStr line) {
    size_t start = s_pp_output.len;
    expand_to_buf(line, 0, &s_pp_output, NULL, NULL, 0);
    /* A logical line has no newline of its own. Multiline macro bodies can
     * still introduce them, for example through a command-line definition. */
    if (s_macro_has_newlines) {
        const char *end = s_pp_output.data + s_pp_output.len;
        for (const char *p = s_pp_output.data + start; p < end; p++)
            if (*p == '\n') s_pp_line++;
    }
}

/* Preprocessor arithmetic uses the intmax_t and uintmax_t domains. */
typedef struct {
    uint64_t bits;
    bool is_unsigned;
} PpInt;

typedef struct {
    const char *pos, *end;
    CfStr dir;
} PpExpr;

static bool pp_has_include(CfStr name, CfStr dir, bool quoted);

typedef enum {
    PP_MUL, PP_DIV, PP_MOD, PP_ADD, PP_SUB, PP_AND, PP_XOR, PP_OR,
    PP_SHL, PP_SHR, PP_LT, PP_LE, PP_GT, PP_GE, PP_EQ, PP_NE, PP_LAND, PP_LOR
} PpOp;

typedef struct {
    PpOp op;
    unsigned prec, width;
} PpBinary;

static unsigned hex_digit(unsigned char c);
static int narrow_character(const char **pp, uint32_t line);
static PpInt pe_cond(PpExpr *expr, unsigned depth, bool evaluate);

static bool pe_take(PpExpr *expr, char c) {
    expr->pos = pp_expr_skip_space(expr->pos, expr->end);
    if (expr->pos == expr->end || *expr->pos != c) return false;
    expr->pos++;
    return true;
}

static PpInt pe_integer(PpExpr *expr) {
    const char *p = expr->pos, *end = expr->end;
    unsigned base = 10;
    if (*p == '0') {
        base = 8;
        if (end - p > 1) {
            char prefix = p[1] | 32;
            if (prefix == 'x' || prefix == 'b') {
                base = prefix == 'x' ? 16 : 2;
                p += 2;
            }
        }
    }
    const char *digits = p;
    uint64_t value = 0;
    while (p < end) {
        unsigned digit = hex_digit((unsigned char)*p);
        if (digit >= base) break;
        if (value > UINT64_MAX / 16 && value > (UINT64_MAX - digit) / base)
            cf_die(s_source_line, "integer too large in preprocessor expression");
        value = value * base + digit;
        p++;
        if (end - p > 1 && *p == '\'' && g_cf.c_std == 23 && hex_digit((unsigned char)p[1]) < base)
            p++;
    }
    if (p == digits) cf_die(s_source_line, "expected digits in preprocessor integer");
    bool uns = p < end && (*p | 32) == 'u';
    if (uns) p++;
    if (p < end && (*p | 32) == 'l') {
        char suffix = *p++;
        if (p < end && *p == suffix) p++;
    }
    if (!uns && p < end && (*p | 32) == 'u') {
        uns = true;
        p++;
    }
    if (p < end && (is_ident_char(*p) || *p == '.' ||
                    ((*p == '+' || *p == '-') && strchr("eEpP", p[-1]))))
        cf_die(s_source_line, "invalid preprocessor integer");
    expr->pos = p;
    return (PpInt){value, uns || value > INT64_MAX};
}

/* __has_attribute(x): 1 for attributes the declaration parser honors. */
static bool pp_has_attribute(CfStr name) {
    if (name.len > 4 && name.ptr[0] == '_' && name.ptr[1] == '_' &&
        name.ptr[name.len - 1] == '_' && name.ptr[name.len - 2] == '_')
        name = cf_str(name.ptr + 2, name.len - 4);
    static const char *const known[] = {
        "aligned", "packed", "visibility", "weak", "noinline", "always_inline",
        "dllimport", "nonnull", "returns_nonnull", "unused", "deprecated",
        "format", "noreturn", "used", "warn_unused_result", "malloc",
        "alloc_size", "pure", "regparm", "section", "dllexport", "nothrow",
        "const", "hot", "cold", "__const__", "may_alias", "warn_if_not_aligned",
    };
    for (size_t i = 0; i < sizeof(known) / sizeof(known[0]); i++)
        if (cf_str_eq(name, cf_str_cstr(known[i]))) return true;
    return false;
}

/* __has_builtin(x): 1 for builtins the expression synthesizer implements. */
static bool pp_has_builtin(CfStr name) {
    if (cf_str_eq(name, CF_STR_LIT("__builtin_cfabric_fp16")))
        return g_cf.target_arch == ARCH_ARM64 || g_cf.target_arch == ARCH_METAL ||
               g_cf.target_arch == ARCH_CUDA;
    if (CF_STR_PREFIX_GT_LIT(name.ptr, name.len, "__atomic_")) return true;
    if (CF_STR_PREFIX_GT_LIT(name.ptr, name.len, "__sync_")) return true;
    static const char *const known[] = {
        "__builtin_expect", "__builtin_offsetof", "__builtin_constant_p",
        "__builtin_choose_expr", "__builtin_types_compatible_p",
        "__builtin_unreachable", "__builtin_trap", "__builtin_frame_address",
        "__builtin_return_address", "__builtin_extract_return_addr",
        "__builtin_frob_return_addr", "__builtin_alloca",
        "__builtin_add_overflow", "__builtin_sub_overflow", "__builtin_mul_overflow",
        "__builtin_add_overflow_p", "__builtin_sub_overflow_p", "__builtin_mul_overflow_p",
        "__builtin_cfabric_bf16",
        "__builtin_bswap16", "__builtin_bswap32", "__builtin_bswap64",
        "__builtin_popcount", "__builtin_popcountl", "__builtin_popcountll",
        "__builtin_clz", "__builtin_clzl", "__builtin_clzll",
        "__builtin_ctz", "__builtin_ctzl", "__builtin_ctzll",
        "__builtin_memcpy", "__builtin_memmove", "__builtin_memset", "__builtin_memcmp",
        "__builtin_isinf", "__builtin_isnan", "__builtin_isfinite", "__builtin_signbit",
        "__builtin_complex", "__builtin_creal", "__builtin_cimag", "__builtin_conj",
        "__builtin_va_start", "__builtin_va_arg", "__builtin_va_end", "__builtin_va_copy",
    };
    for (size_t i = 0; i < sizeof(known) / sizeof(known[0]); i++)
        if (cf_str_eq(name, cf_str_cstr(known[i]))) return true;
    return false;
}

static PpInt pe_primary(PpExpr *expr, unsigned depth, bool evaluate) {
    const char *p = expr->pos, *end = expr->end;
    if (p < end) {
        if (*p >= '0' && *p <= '9') return pe_integer(expr);
        if (*p == '(') {
            expr->pos++;
            PpInt value = pe_cond(expr, depth + 1, evaluate);
            if (!pe_take(expr, ')')) cf_die(s_source_line, "expected ')' in preprocessor expression");
            return value;
        }
        if (*p == '\'' || *p == 'L' || *p == 'u' || *p == 'U') {
            size_t prefix = 0;
            if (*p != '\'') {
                prefix = (*p == 'u' && p + 1 < end && p[1] == '8') ? 2u : 1u;
                if (p + prefix >= end || p[prefix] != '\'') goto pp_not_char;
            }
            const char *quote = p + prefix;
            const char *next = skip_quoted(quote, end);
            if (next - quote < 3 || next[-1] != '\'')
                cf_die(s_source_line, "unterminated character constant in preprocessor expression");
            quote++;
            int value = narrow_character(&quote, (uint32_t)s_source_line);
            if (quote != next - 1)
                cf_die(s_source_line, "invalid character constant in preprocessor expression");
            expr->pos = next;
            return (PpInt){(uint64_t)value, false};
        }
        pp_not_char:;
        if (is_ident_start(*p)) {
            const char *start = p;
            do { p++; } while (p < end && is_ident_char(*p));
            expr->pos = p;
            CfStr name = cf_str_between(start, p);
            if (cf_str_eq(name, CF_STR_LIT("defined"))) {
                CfStr operand;
                expr->pos = pp_defined_operand(p, end, &operand);
                return (PpInt){evaluate && find_macro(operand) >= 0, false};
            }
            if (cf_str_eq(name, CF_STR_LIT("__has_include"))) {
                if (!pe_take(expr, '(')) cf_die(s_source_line, "expected '(' after __has_include");
                const char *q = pp_expr_skip_space(expr->pos, end);
                if (q == end || (*q != '<' && *q != '"')) cf_die(s_source_line, "expected header in __has_include");
                bool quoted = *q++ == '"';
                const char *header = q;
                while (q < end && *q != (quoted ? '"' : '>')) q++;
                if (q == end || q == header) cf_die(s_source_line, "invalid header in __has_include");
                expr->pos = q + 1;
                if (!pe_take(expr, ')')) cf_die(s_source_line, "expected ')' after header");
                return (PpInt){evaluate && pp_has_include(cf_str_between(header, q), expr->dir, quoted), false};
            }
            if (cf_str_eq(name, CF_STR_LIT("__has_attribute")) ||
                cf_str_eq(name, CF_STR_LIT("__has_builtin")) ||
                cf_str_eq(name, CF_STR_LIT("__has_feature")) ||
                cf_str_eq(name, CF_STR_LIT("__has_extension"))) {
                bool is_attr = cf_str_eq(name, CF_STR_LIT("__has_attribute"));
                bool is_builtin = cf_str_eq(name, CF_STR_LIT("__has_builtin"));
                const char *q = pp_expr_skip_space(p, end);
                if (q >= end || *q != '(')
                    cf_die(s_source_line, "expected '(' after __has_* in preprocessor expression");
                q = pp_expr_skip_space(q + 1, end);
                const char *arg = q;
                while (q < end && is_ident_char(*q)) q++;
                CfStr argname = cf_str_between(arg, q);
                q = pp_expr_skip_space(q, end);
                if (q >= end || *q != ')')
                    cf_die(s_source_line, "expected ')' after __has_* argument");
                expr->pos = q + 1;
                bool known = is_attr ? pp_has_attribute(argname)
                             : is_builtin ? pp_has_builtin(argname) : false;
                return (PpInt){evaluate && known, false};
            }
            /* After macro expansion, remaining identifiers are zero except C23 true. */
            return (PpInt){g_cf.c_std == 23 && cf_str_eq(name, CF_STR_LIT("true")), false};
        }
    }
    cf_die(s_source_line, "expected operand in preprocessor expression");
    return (PpInt){0};
}

static PpInt pe_unary(PpExpr *expr, unsigned depth, bool evaluate) {
    const char *start = pp_expr_skip_space(expr->pos, expr->end);
    const char *p = start;
    while (p < expr->end) {
        char op = *p;
        if (op != '!' && op != '~' && op != '-' && op != '+') break;
        if ((op == '+' || op == '-') && expr->end - p > 1 && p[1] == op)
            cf_die(s_source_line, "invalid increment or decrement in preprocessor expression");
        p = pp_expr_skip_space(p + 1, expr->end);
    }
    expr->pos = p;
    PpInt value = pe_primary(expr, depth, evaluate);
    while (p > start) {
        switch (*--p) {
        case '!': value = (PpInt){!value.bits, false}; break;
        case '~': value.bits = ~value.bits; break;
        case '-': value.bits = -value.bits; break;
        }
    }
    return value;
}

static inline PpBinary pe_operator(const char *p, const char *end) {
    if (p == end) return (PpBinary){0};
    char c = *p;
    switch (c) {
    case '*': return (PpBinary){PP_MUL, 10, 1};
    case '/': return (PpBinary){PP_DIV, 10, 1};
    case '%': return (PpBinary){PP_MOD, 10, 1};
    case '+': case '-':
        if (end - p > 1 && p[1] == c) break;
        return (PpBinary){c == '+' ? PP_ADD : PP_SUB, 9, 1};
    case '<': case '>': {
        char next = end - p > 1 ? p[1] : 0;
        if (next == c) return (PpBinary){c == '<' ? PP_SHL : PP_SHR, 8, 2};
        if (next == '=') return (PpBinary){c == '<' ? PP_LE : PP_GE, 7, 2};
        return (PpBinary){c == '<' ? PP_LT : PP_GT, 7, 1};
    }
    case '=': case '!':
        if (end - p > 1 && p[1] == '=') return (PpBinary){c == '=' ? PP_EQ : PP_NE, 6, 2};
        break;
    case '&':
        if (end - p > 1 && p[1] == '&') return (PpBinary){PP_LAND, 2, 2};
        return (PpBinary){PP_AND, 5, 1};
    case '^': return (PpBinary){PP_XOR, 4, 1};
    case '|':
        if (end - p > 1 && p[1] == '|') return (PpBinary){PP_LOR, 1, 2};
        return (PpBinary){PP_OR, 3, 1};
    }
    return (PpBinary){0};
}

static PpInt pe_binary(PpOp op, PpInt left, PpInt right, bool evaluate) {
    uint64_t a = left.bits, b = right.bits;
    bool uns = left.is_unsigned || right.is_unsigned;
    PpInt result = {0, op < PP_SHL ? uns : op <= PP_SHR && left.is_unsigned};
    if (!evaluate) return result;
    switch (op) {
    case PP_MUL: result.bits = a * b; break;
    case PP_DIV: case PP_MOD:
        if (!b) cf_die(s_source_line, "division by zero in preprocessor expression");
        /* Guard the one signed division that cannot be represented. */
        if (!uns && a == (uint64_t)INT64_MIN && b == UINT64_MAX)
            result.bits = op == PP_DIV ? a : 0;
        else if (op == PP_DIV)
            result.bits = uns ? a / b : (uint64_t)((int64_t)a / (int64_t)b);
        else
            result.bits = uns ? a % b : (uint64_t)((int64_t)a % (int64_t)b);
        break;
    case PP_ADD: result.bits = a + b; break;
    case PP_SUB: result.bits = a - b; break;
    case PP_AND: result.bits = a & b; break;
    case PP_XOR: result.bits = a ^ b; break;
    case PP_OR:  result.bits = a | b; break;
    case PP_SHL: case PP_SHR:
        if (b >= 64) cf_die(s_source_line, "shift count out of range in preprocessor expression");
        if (op == PP_SHL) result.bits = a << b;
        else result.bits = left.is_unsigned ? a >> b : (uint64_t)((int64_t)a >> b);
        break;
    case PP_LT: result.bits = uns ? a < b : (int64_t)a < (int64_t)b; break;
    case PP_LE: result.bits = uns ? a <= b : (int64_t)a <= (int64_t)b; break;
    case PP_GT: result.bits = uns ? a > b : (int64_t)a > (int64_t)b; break;
    case PP_GE: result.bits = uns ? a >= b : (int64_t)a >= (int64_t)b; break;
    case PP_EQ: result.bits = a == b; break;
    case PP_NE: result.bits = a != b; break;
    case PP_LAND: result.bits = a && b; break;
    case PP_LOR: result.bits = a || b; break;
    }
    return result;
}

static PpInt pe_prec(PpExpr *expr, unsigned min_prec, unsigned depth, bool evaluate) {
    PpInt left = pe_unary(expr, depth, evaluate);
    for (;;) {
        expr->pos = pp_expr_skip_space(expr->pos, expr->end);
        PpBinary op = pe_operator(expr->pos, expr->end);
        if (op.prec < min_prec) return left;
        expr->pos += op.width;
        bool eval_right = evaluate && (op.op != PP_LAND || left.bits) && (op.op != PP_LOR || !left.bits);
        PpInt right = pe_prec(expr, op.prec + 1, depth, eval_right);
        left = pe_binary(op.op, left, right, evaluate);
    }
}

static PpInt pe_cond(PpExpr *expr, unsigned depth, bool evaluate) {
    CF_CHECK_STACK();
    if (depth == MAX_PP_EXPR_DEPTH) cf_die(s_source_line, "preprocessor expression is too deeply nested");
    PpInt condition = pe_prec(expr, 1, depth, evaluate);
    if (!pe_take(expr, '?')) return condition;
    PpInt yes = pe_cond(expr, depth + 1, evaluate && condition.bits != 0);
    if (!pe_take(expr, ':')) cf_die(s_source_line, "expected ':' in preprocessor expression");
    PpInt no = pe_cond(expr, depth + 1, evaluate && condition.bits == 0);
    return (PpInt){condition.bits ? yes.bits : no.bits, yes.is_unsigned || no.is_unsigned};
}

static bool pe_evaluate(CfStr condition, CfStr dir) {
    PpExpr expr = {condition.ptr, condition.ptr + condition.len, dir};
    PpInt value = pe_cond(&expr, 0, true);
    if (expr.pos != expr.end) cf_die(s_source_line, "unexpected token in preprocessor expression");
    return value.bits != 0;
}

static bool eval_pp_if_cond(CfStr condition, CfStr dir) {
    if (condition.len == 1 && condition.ptr[0] >= '0' && condition.ptr[0] <= '9')
        return condition.ptr[0] != '0';
    s_if_exp.len = 0;
    if (expand_to_buf(condition, 0, &s_if_exp, NULL, NULL, EXPAND_CONDITION))
        condition = s_if_exp.len ? cf_str(s_if_exp.data, s_if_exp.len) : CF_STR_LIT("");
    return pe_evaluate(condition, dir);
}

/* The dependency scan uses the same include lookup and conditional state as
 * compilation. Virtual headers live in the compiler and have no file path. */
static FILE *s_dependency_output;

static void write_make_word(FILE *out, CfStr word, bool target) {
    size_t backslashes = 0;
    for (size_t i = 0; i < word.len; i++) {
        char c = word.ptr[i];
        if (c == '\\') {
            backslashes++;
        } else {
            if (c == '\n' || c == '\r' || c == ':' || c == ';' || c == '|')
                cf_die(0, "cannot write path '%.*s' in a make dependency rule", CF_STR_FMT(word));
            if (c == '$') fputc('$', out);
            if (c == ' ' || c == '\t' || c == '#' || (target && c == '%')) {
                for (size_t j = 0; j <= backslashes; j++) fputc('\\', out);
            }
            backslashes = 0;
        }
        fputc(c, out);
    }
    for (size_t i = 0; i < backslashes; i++) fputc('\\', out);
}

static void write_make_dependency(FILE *out, const char *path) {
    fputc(' ', out);
    write_make_word(out, cf_str_cstr(path), false);
}

#ifdef CF_EMBED
#include "embed/c_include.inc"
#else
/* Negative include-probe cache: a kernel TU probes ~5k candidate
 * paths, most missing.  Remember misses (by full candidate path) for
 * the life of the process; files do not appear mid-compile. */
#define INC_MISS_BUCKETS 8192
#define INC_MISS_ARENA (512u * 1024u)
static uint32_t s_inc_miss[INC_MISS_BUCKETS];
static char s_inc_miss_arena[INC_MISS_ARENA];
static uint32_t s_inc_miss_used;
static uint32_t inc_miss_hash(const char *s, size_t n) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++) { h ^= (unsigned char)s[i]; h *= 16777619u; }
    return h;
}
static bool inc_miss_seen(const char *s, size_t n) {
    uint32_t b = inc_miss_hash(s, n) & (INC_MISS_BUCKETS - 1);
    for (uint32_t e = s_inc_miss[b]; e;) {
        uint32_t base = e - 1, nxt, len;
        memcpy(&nxt, s_inc_miss_arena + base, 4);
        memcpy(&len, s_inc_miss_arena + base + 4, 4);
        if (len == n && !memcmp(s_inc_miss_arena + base + 8, s, n)) return true;
        e = nxt;
    }
    return false;
}
static void inc_miss_remember(const char *s, size_t n) {
    uint32_t need = 8 + (uint32_t)n;
    if (s_inc_miss_used + need > INC_MISS_ARENA) return;
    uint32_t b = inc_miss_hash(s, n) & (INC_MISS_BUCKETS - 1);
    uint32_t at = s_inc_miss_used;
    *(uint32_t *)(s_inc_miss_arena + at) = s_inc_miss[b];
    *(uint32_t *)(s_inc_miss_arena + at + 4) = (uint32_t)n;
    memcpy(s_inc_miss_arena + at + 8, s, n);
    s_inc_miss_used += need;
    s_inc_miss[b] = at + 1;
}

static bool include_candidate(PpBuffer *path, CfStr dir, CfStr name, struct stat *st) {
    path->len = 0;
    pp_append(path, dir);
    if (dir.len && dir.ptr[dir.len - 1] != '/') pp_append(path, CF_STR_LIT("/"));
    pp_append(path, name);
    pp_reserve(path, 1);
    path->data[path->len] = '\0';
    if (inc_miss_seen(path->data, path->len)) return false;
    /* AUDIT[ORANGE] C-17 (source): calls stat() before cf_safe_read_allowed(); raw getenv() in 2 sites */
    if (!stat(path->data, st) && S_ISREG(st->st_mode))
        return cf_safe_read_allowed(path->data);
    inc_miss_remember(path->data, path->len);
    return false;
}

static ssize_t read_include_bytes(int fd, char *dst, size_t size) {
    size_t len = 0;
    while (len < size) {
        ssize_t n = read(fd, dst + len, size - len);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return -1;
        if (!n) break;
        len += (size_t)n;
    }
    return (ssize_t)len;
}

static bool read_include_text(int fd, PpBuffer *buf, CfStr prefix) {
    buf->len = 0;
    if (buf->cap <= prefix.len) pp_reserve(buf, prefix.len + 1);
    pp_append(buf, prefix);
    for (;;) {
        if (buf->len == buf->cap) pp_reserve(buf, 1);
        size_t room = buf->cap - buf->len;
        size_t chunk = room < 65536 ? room : 65536;
        ssize_t n = read_include_bytes(fd, buf->data + buf->len, chunk);
        if (n < 0) return false;
        buf->len += (size_t)n;
        if ((size_t)n < chunk) {
            buf->data[buf->len] = '\0';
            return true;
        }
    }
}

/* ---- Multiple-include optimisation --------------------------------------
 * A header wrapped in the classic guard
 *
 *     #ifndef FOO_H
 *     #define FOO_H
 *     ...
 *     #endif
 *
 * (or starting with #pragma once) is skipped on a repeat include once FOO_H
 * is defined.  Skipping the text keeps diagnostics correct: the line map is
 * anchored on (source line, pp line) deltas, and both counters simply advance
 * one for the directive line instead of the header's lines, so the delta is
 * unchanged and every later token maps to the same source line.
 *
 * Detection is deliberately conservative: the guard must be the first
 * directive, the #define must follow immediately, there must be no #else or
 * #elif at the guard's own level, and nothing but comments may follow the
 * closing #endif.  Anything else falls back to normal preprocessing. */
typedef struct {
    uint8_t     kind;      /* 0 none, 1 include guard, 2 #pragma once */
    const char *name;
    size_t      name_len;
} IncludeGuard;

static const char *scan_ws(const char *q, const char *end) {
    while (q < end && (*q == ' ' || *q == '\t' || *q == '\r')) q++;
    return q;
}

/* `!defined(NAME)` / `!defined NAME`, with an optional trailing comment. */
static bool scan_not_defined(const char *q, const char *end,
                             const char **name, size_t *name_len) {
    q = scan_ws(q, end);
    if (q >= end || *q != '!') return false;
    q = scan_ws(q + 1, end);
    if (end - q < 7 || memcmp(q, "defined", 7) != 0) return false;
    q = scan_ws(q + 7, end);
    bool paren = q < end && *q == '(';
    if (paren) q = scan_ws(q + 1, end);
    const char *s = q;
    while (q < end && is_ident_char(*q)) q++;
    if (q == s) return false;
    *name = s;
    *name_len = (size_t)(q - s);
    if (paren) {
        q = scan_ws(q, end);
        if (q >= end || *q != ')') return false;
        q++;
    }
    q = scan_ws(q, end);
    return q == end || (q + 1 < end && q[0] == '/' && (q[1] == '/' || q[1] == '*'));
}

static IncludeGuard scan_include_guard(const char *s, size_t n) {
    IncludeGuard g = {0};
    const char *p = s, *end = s + n;
    bool in_block = false, after_end = false, awaiting_define = false;
    int depth = 0;
    int directives = 0;
    const char *guard = NULL;
    size_t guard_len = 0;

    while (p < end) {
        const char *nl = memchr(p, '\n', (size_t)(end - p));
        const char *le = nl ? nl : end;
        const char *q = p;
        p = nl ? nl + 1 : end;

        for (;;) {  /* strip leading whitespace and comments */
            if (in_block) {
                while (q + 1 < le && !(q[0] == '*' && q[1] == '/')) q++;
                if (q + 1 < le) { in_block = false; q += 2; continue; }
                q = le;
                break;
            }
            q = scan_ws(q, le);
            if (q + 1 < le && q[0] == '/' && q[1] == '*') { in_block = true; q += 2; continue; }
            if (q + 1 < le && q[0] == '/' && q[1] == '/') { q = le; break; }
            break;
        }
        if (q >= le) continue;  /* blank or comment-only line */

        if (*q != '#') {
            if (directives == 0 || after_end) return (IncludeGuard){0};
            continue;  /* ordinary code inside the guard */
        }
        q++;
        q = scan_ws(q, le);
        const char *kw = q;
        while (q < le && is_ident_char(*q)) q++;
        size_t kw_len = (size_t)(q - kw);
        q = scan_ws(q, le);

        if (after_end) return (IncludeGuard){0};  /* content after #endif */

        if (directives++ == 0) {
            if (CF_STR_EQ_LIT(kw, kw_len, "pragma")) {
                if (CF_STR_PREFIX_LIT(q, (size_t)(le - q), "once") &&
                    (q + 4 == le || q[4] == ' ' || q[4] == '\t' ||
                     (q + 5 < le && q[4] == '/' && q[5] == '*'))) {
                    g.kind = 2;
                }
                return g;
            }
            if (CF_STR_EQ_LIT(kw, kw_len, "ifndef")) {
                const char *ns = q;
                while (q < le && is_ident_char(*q)) q++;
                if (q == ns) return (IncludeGuard){0};
                guard = ns;
                guard_len = (size_t)(q - ns);
            } else if (CF_STR_EQ_LIT(kw, kw_len, "if")) {
                if (!scan_not_defined(q, le, &guard, &guard_len)) return (IncludeGuard){0};
            } else {
                return (IncludeGuard){0};
            }
            depth = 1;
            awaiting_define = true;
            continue;
        }

        if (awaiting_define) {
            awaiting_define = false;
            const char *ns = q;
            while (q < le && is_ident_char(*q)) q++;
            if (!CF_STR_EQ_LIT(kw, kw_len, "define") ||
                (size_t)(q - ns) != guard_len || memcmp(ns, guard, guard_len) != 0)
                return (IncludeGuard){0};
            continue;
        }

        if (CF_STR_EQ_LIT(kw, kw_len, "if")) depth++;
        else if (CF_STR_EQ_LIT(kw, kw_len, "ifdef")) depth++;
        else if (CF_STR_EQ_LIT(kw, kw_len, "ifndef")) depth++;
        else if (CF_STR_EQ_LIT(kw, kw_len, "endif")) {
            if (--depth <= 0) { depth = 0; after_end = true; }
        } else if (depth == 1 &&
                   ((CF_STR_EQ_LIT(kw, kw_len, "else")) ||
                    (CF_STR_EQ_LIT(kw, kw_len, "elif")) ||
                    (CF_STR_EQ_LIT(kw, kw_len, "elifdef")) ||
                    (CF_STR_EQ_LIT(kw, kw_len, "elifndef")))) {
            return (IncludeGuard){0};
        }
    }

    if (after_end && !awaiting_define && guard) {
        g.kind = 1;
        g.name = guard;
        g.name_len = guard_len;
    }
    return g;
}

/* Installed libraries can share an include root with libc. For example,
 * Debian's libcurl.pc adds the multiarch directory containing sys/types.h. */
static const CfStr host_include_dirs[] = {
#if defined(__APPLE__) && defined(__aarch64__)
    CF_STR_INIT("/opt/homebrew/include"),
#endif
    CF_STR_INIT("/usr/local/include"),
#if defined(__linux__) && defined(__aarch64__)
    CF_STR_INIT("/usr/include/aarch64-linux-gnu"),
#elif defined(__linux__) && defined(__x86_64__)
    CF_STR_INIT("/usr/include/x86_64-linux-gnu"),
#elif defined(__linux__) && defined(__riscv) && __riscv_xlen == 64
    CF_STR_INIT("/usr/include/riscv64-linux-gnu"),
#endif
    CF_STR_INIT("/usr/include"),
};

static bool host_include_dir(CfStr dir) {
    while (dir.len && dir.ptr[dir.len - 1] == '/') dir.len--;
    for (size_t i = 0; i < sizeof(host_include_dirs) / sizeof(host_include_dirs[0]); i++)
        if (cf_str_eq(dir, host_include_dirs[i])) return true;
    return false;
}

/* Probe disk headers without injecting declarations or recording a dependency. */
static bool include_lookup(CfStr name, CfStr dir, bool quoted, int depth, int line, bool probe) {
    PpBuffer *path_buf = &s_inc_paths[depth];
    struct stat st;
    bool absolute = name.ptr[0] == '/';
    bool found = false;
    if (quoted && !absolute) {
        CfStr root = cf_str_cstr(g_cf.base_dir);
        found = dir.len && include_candidate(path_buf, dir, name, &st);
        if (!found && root.len && !cf_str_eq(dir, root))
            found = include_candidate(path_buf, root, name, &st);
    }
    if (!found && (quoted || absolute))
        found = include_candidate(path_buf, CF_STR_LIT(""), name, &st);
    bool native = !absolute && !g_cf.no_stdinc && !cf_safe_enabled() &&
                  g_cf.target_arch == HOST_ARCH && g_cf.target_os == HOST_OS &&
                  !(g_cf.cli_flags & (CLI_BARE_METAL | CLI_VERILOG));
    for (uint32_t i = 0; !absolute && !found && i < g_cf.inc_dir_count; i++) {
        CfStr search = cf_str_cstr(g_cf.inc_dirs[i]);
        found = include_candidate(path_buf, search, name, &st);
        /* Preserve project overrides, but use our ABI declarations for libc
         * even when a package explicitly adds a system directory with -I. */
        if (!probe && found && native && host_include_dir(search) && cf_pp_inject_virtual_header(name)) return true;
    }
    /* Only opt tested library headers into implicit host lookup. A blanket
     * fallback would import unsupported libc headers such as sys/epoll.h.
     * curl.h includes its version-matched siblings by relative path. */
    if (!found && native && !quoted && cf_str_eq(name, CF_STR_LIT("curl/curl.h"))) {
        for (size_t i = 0; !found && i < sizeof(host_include_dirs) / sizeof(host_include_dirs[0]); i++)
            found = include_candidate(path_buf, host_include_dirs[i], name, &st);
    }
    if (probe) return found;
    if (!found) return false;
    if (depth >= MAX_INC_DEPTH)
        cf_die(line, "#include nesting depth exceeded (%d)", MAX_INC_DEPTH);
    const char *path = path_buf->data;
    if (s_dependency_output) write_make_dependency(s_dependency_output, path);
    CfStr path_text = cf_str(path, path_buf->len);
    const char *slash = strrchr(path, '/');
    CfStr child_dir = slash ? cf_str_between(path, slash == path ? slash + 1 : slash) : CF_STR_LIT("");

    /* A cached file is only trusted at the (mtime, size) it was read at. */
    int64_t mt   = inc_mtime_ns(&st);
    int64_t size = (int64_t)st.st_size;
    for (uint32_t i = 0; !cf_safe_enabled() && i < s_inc_cache_count; i++) {
        IncCacheFile *e = &s_inc_cache[i];
        if (e->mtime_ns != mt || e->size != size || !cf_str_eq(e->path, path_text)) continue;
        if (e->guard_kind == 1 &&
            find_macro(cf_str(s_inc_cache_arena + e->guard_off, e->guard_len)) >= 0)
            return true;
        if (e->guard_kind == 2 && e->seen)
            return true;
        preprocess_text(s_inc_cache_arena + e->off, depth + 1, child_dir, true);
        return true;
    }

    int fd = cf_safe_open(path);
    if (fd < 0) {
        cf_die(line, "cannot open included file \"%.*s\"", CF_STR_FMT(name));
    }
    size_t cache_room = INC_CACHE_ARENA - s_inc_cache_used;
    CfStr prefix = CF_STR_LIT("");
    if (!cf_safe_enabled() && size >= 0 && (uint64_t)size < INC_CACHE_MAX_FILE && s_inc_cache_count < INC_CACHE_FILES &&
        path_text.len < cache_room && (uint64_t)size < cache_room - path_text.len) {
        char *dst = s_inc_cache_arena + s_inc_cache_used;
        ssize_t n = read_include_bytes(fd, dst, (size_t)size + 1);
        if (n < 0) {
            close(fd);
            cf_die(line, "cannot read included file \"%.*s\"", CF_STR_FMT(name));
        }
        if (n == size) {
            close(fd);
            dst[n] = '\0';
            IncCacheFile *e = &s_inc_cache[s_inc_cache_count++];
            e->mtime_ns = mt;
            e->size = size;
            e->off = s_inc_cache_used;
            s_inc_cache_used += (uint32_t)n + 1u;
            char *key = s_inc_cache_arena + s_inc_cache_used;
            memcpy(key, path, path_text.len);
            e->path = cf_str(key, path_text.len);
            s_inc_cache_used += (uint32_t)path_text.len;

            /* Record the guard once, then a repeat include is a lookup. */
            IncludeGuard guard = scan_include_guard(dst, (size_t)n);
            if (guard.kind) {
                uint32_t room = INC_CACHE_ARENA - s_inc_cache_used;
                uint32_t glen = guard.name_len > 255 ? 255u : (uint32_t)guard.name_len;
                if (guard.kind == 2 || glen < room) {
                    if (guard.kind == 1) {
                        memcpy(s_inc_cache_arena + s_inc_cache_used, guard.name, glen);
                        e->guard_off = s_inc_cache_used;
                        e->guard_len = (uint16_t)glen;
                        s_inc_cache_used += glen;
                    }
                    e->guard_kind = guard.kind;
                    if (guard.kind == 2) e->seen = 1;
                }
            }
            /* The guard can already be set on the first include (another file
             * defining it, or a recursive include). */
            if (e->guard_kind == 1 &&
                find_macro(cf_str(s_inc_cache_arena + e->guard_off, e->guard_len)) >= 0)
                return true;
            preprocess_text(dst, depth + 1, child_dir, true);
            return true;
        }
        prefix = cf_str(dst, (size_t)n);
    }
    PpBuffer *input = &s_inc_text[depth];
    bool ok = read_include_text(fd, input, prefix);
    close(fd);
    if (!ok) cf_die(line, "cannot read included file \"%.*s\"", CF_STR_FMT(name));
    preprocess_text(input->data, depth + 1, child_dir, false);
    return true;
}

static bool pp_has_include(CfStr name, CfStr dir, bool quoted) {
    return include_lookup(name, dir, quoted, MAX_INC_DEPTH, 0, true);
}

static bool include_file(CfStr name, CfStr dir, bool quoted, int depth, int line) {
    return include_lookup(name, dir, quoted, depth, line, false);
}
#endif

static bool starts_pp_directive(const char *p) {
    while (is_pp_space(*p) || *p == '\r') p++;
    return *p == '#';
}

static bool macro_continues_on_next_line(const char *begin, const char *newline) {
    const char *next = newline + 1;
    while (isspace((unsigned char)*next)) next++;
    if (*next != '(') return false;
    const char *end = newline;
    while (end > begin && isspace((unsigned char)end[-1])) end--;
    const char *start = end;
    while (start > begin && is_ident_char(start[-1])) start--;
    return find_macro(cf_str_between(start, end)) >= 0;
}

static bool consume_splice(const char **cursor, const char **segment, int *line, PpBuffer *buf) {
    const char *p = *cursor;
    if (*p != '\\' || (p[1] != '\n' && (p[1] != '\r' || p[2] != '\n'))) return false;
    pp_append(buf, cf_str_between(*segment, p));
    *cursor = *segment = p + (p[1] == '\r' ? 3 : 2);
    (*line)++;
    return true;
}

static const char *line_special(const char *p, const char *end) {
#ifdef PP_ARM_NEON
    /* Skip up to 16 ordinary source bytes per step. Pack the comparison
     * result into one nibble per byte to locate the first special byte. */
    while (end - p >= 16) {
        uint8x16_t bytes = vld1q_u8((const uint8_t *)p);
        uint8x16_t split = vceqq_u8(bytes, vdupq_n_u8('\n'));
        split = vorrq_u8(split, vceqq_u8(bytes, vdupq_n_u8('"')));
        split = vorrq_u8(split, vceqq_u8(bytes, vdupq_n_u8('\'')));
        split = vorrq_u8(split, vceqq_u8(bytes, vdupq_n_u8('\\')));
        split = vorrq_u8(split, vceqq_u8(bytes, vdupq_n_u8('/')));
        split = vorrq_u8(split, vceqq_u8(bytes, vdupq_n_u8('(')));
        split = vorrq_u8(split, vceqq_u8(bytes, vdupq_n_u8(')')));
        uint8x8_t positions = vshrn_n_u16(vreinterpretq_u16_u8(split), 4);
        uint64_t mask = vget_lane_u64(vreinterpret_u64_u8(positions), 0);
        if (mask) return p + __builtin_ctzll(mask) / 4;
        p += 16;
    }
#else
    (void)end;
#endif
    return p + strcspn(p, "\n\"'\\/()");
}

/* Apply one conditional directive (#if/#ifdef/.../#endif) to the shared
 * conditional state. `q` is just past the directive keyword, `lend` the
 * end of the line. Returns false for non-conditional directives. Mirrors
 * the main preprocess loop's handling. */
static bool pp_apply_conditional(CfStr dir, CfStr dname, const char *q, const char *lend,
                                 int *cond_stack, int *cond_sp, bool *active, int line) {
    if (cf_str_eq(dname, CF_STR_LIT("ifdef")) || cf_str_eq(dname, CF_STR_LIT("ifndef"))) {
        bool is_ndef = cf_str_eq(dname, CF_STR_LIT("ifndef"));
        const char *id = q;
        while (q < lend && is_ident_char(*q)) q++;
        bool defined = find_macro(cf_str_between(id, q)) >= 0;
        bool ok = *active && (is_ndef ? !defined : defined);
        if (*cond_sp >= 256)
            cf_die(line, "nested #if exceeds %d (conditional stack full)", 256);
        cond_stack[(*cond_sp)++] = (*active ? 2 : 0) | (ok ? 1 : 0);
        *active = ok;
        return true;
    }
    if (cf_str_eq(dname, CF_STR_LIT("if"))) {
        bool ok = *active && eval_pp_if_cond(cf_str_between(q, lend), dir);
        if (*cond_sp >= 256)
            cf_die(line, "nested #if exceeds %d (conditional stack full)", 256);
        cond_stack[(*cond_sp)++] = (*active ? 2 : 0) | (ok ? 1 : 0);
        *active = ok;
        return true;
    }
    if (cf_str_eq(dname, CF_STR_LIT("elif")) || cf_str_eq(dname, CF_STR_LIT("elifdef")) ||
        cf_str_eq(dname, CF_STR_LIT("elifndef"))) {
        if (*cond_sp > 0) {
            int prev = cond_stack[*cond_sp - 1];
            bool parent_active = (prev & 2) != 0;
            bool was_taken = (prev & 1) != 0;
            bool ok;
            if (cf_str_eq(dname, CF_STR_LIT("elif"))) {
                ok = parent_active && !was_taken && eval_pp_if_cond(cf_str_between(q, lend), dir);
            } else {
                bool is_ndef = cf_str_eq(dname, CF_STR_LIT("elifndef"));
                const char *id = q;
                while (q < lend && is_ident_char(*q)) q++;
                bool defined = find_macro(cf_str_between(id, q)) >= 0;
                ok = parent_active && !was_taken && (is_ndef ? !defined : defined);
            }
            *active = ok;
            if (ok) cond_stack[*cond_sp - 1] |= 1;
        }
        return true;
    }
    if (cf_str_eq(dname, CF_STR_LIT("else"))) {
        if (*cond_sp > 0) {
            int prev = cond_stack[*cond_sp - 1];
            bool parent_active = (prev & 2) != 0;
            bool was_taken = (prev & 1) != 0;
            *active = parent_active && !was_taken;
            cond_stack[*cond_sp - 1] = (prev & 2) | 1;
        }
        return true;
    }
    if (cf_str_eq(dname, CF_STR_LIT("endif"))) {
        if (*cond_sp > 0) {
            int prev = cond_stack[--(*cond_sp)];
            *active = (prev & 2) != 0;
        }
        return true;
    }
    return false;
}

/* Borrow unchanged lines. Copy only when comments or splices split the text. */
static CfStr collect_line(const char **src, const char *end, int *line, bool *in_comment, PpBuffer *buf,
                          int *cond_stack, int *cond_sp, bool *active, CfStr dir, int inc_depth) {
    const char *p = *src;
    const char *segment = p;
    const char *comment = NULL;
    buf->len = 0;
    bool directive = !*in_comment && starts_pp_directive(p);
    int depth = 0;
    while (*p) {
        if (!*in_comment) {
            const char *special = line_special(p, end);
            if (special != p) {
                p = special;
                continue;
            }
        }

        if (*p == '\n') {
            if (*in_comment) {
                segment = ++p;
                (*line)++;
                continue;
            }
            if (depth > 0 && *active && starts_pp_directive(p + 1)) {
                /* Parentheses also span ordinary calls with #include
                 * arguments. Let the outer preprocessor handle those. */
                const char *next = p + 1;
                while (is_pp_space(*next) || *next == '\r') next++;
                next++;
                while (is_pp_space(*next)) next++;
                if (CF_CSTR_PREFIX(next, "include") && !is_ident_char(next[7])) break;
                /* Directive inside a macro invocation's argument list
                 * (e.g. #ifdef inside struct_group(...)): process the
                 * conditional inline, joining the surviving lines. */
                pp_append(buf, cf_str_between(segment, p));
                pp_append(buf, CF_STR_LIT(" "));
                p++;
                (*line)++;
                for (;;) {
                    const char *lend = p;
                    while (*lend && *lend != '\n') lend++;
                    const char *q = p;
                    while (q < lend && (is_pp_space(*q) || *q == '\r')) q++;
                    q++;   /* the '#' */
                    while (q < lend && is_pp_space(*q)) q++;
                    const char *kw = q;
                    while (q < lend && is_ident_char(*q)) q++;
                    CfStr dname = cf_str_between(kw, q);
                    while (q < lend && is_pp_space(*q)) q++;
                    bool was_active = *active;
                    bool conditional = pp_apply_conditional(dir, dname, q, lend,
                                                            cond_stack, cond_sp, active, *line);
                    if (!conditional && was_active &&
                        cf_str_eq(dname, CF_STR_LIT("include"))) {
                        /* Splice the included file's preprocessed text into
                         * this segment (e.g. fputs(#include "x.inc" "\n", f)
                         * embedding source text): capture it via the global
                         * pp output, copy the segment out, then roll back. */
                        const char *np = q;
                        bool quoted = *np == '"';
                        if (!quoted && *np != '<')
                            cf_die(*line, "expected filename in #include");
                        char closech = quoted ? '"' : '>';
                        const char *ns = ++np;
                        while (np < lend && *np != closech) np++;
                        if (np >= lend)
                            cf_die(*line, "unterminated filename in #include");
                        CfStr iname = cf_str_between(ns, np);
                        size_t saved_len = s_pp_output.len;
                        if (!include_file(iname, dir, quoted, inc_depth + 1, *line))
                            cf_die(*line, "cannot open included file \"%.*s\"",
                                   CF_STR_FMT(iname));
                        if (s_pp_output.len > saved_len) {
                            pp_append(buf, cf_str_between(s_pp_output.data + saved_len,
                                                           s_pp_output.data + s_pp_output.len));
                            s_pp_output.len = saved_len;
                            if (s_pp_output.data) s_pp_output.data[saved_len] = '\0';
                        }
                        pp_append(buf, CF_STR_LIT(" "));
                    } else if (!conditional && was_active)
                        cf_die(*line, "preprocessing directive inside macro invocation");
                    p = lend;
                    if (*p == '\n') p++;
                    (*line)++;
                    if (*active && !starts_pp_directive(p)) break;
                    while (!*active && *p) {
                        const char *ls = p;
                        const char *le = ls;
                        while (*le && *le != '\n') le++;
                        if (starts_pp_directive(ls)) {
                            const char *cq = ls;
                            while (cq < le && (is_pp_space(*cq) || *cq == '\r')) cq++;
                            cq++;
                            while (cq < le && is_pp_space(*cq)) cq++;
                            const char *ckw = cq;
                            while (cq < le && is_ident_char(*cq)) cq++;
                            CfStr cname = cf_str_between(ckw, cq);
                            while (cq < le && is_pp_space(*cq)) cq++;
                            pp_apply_conditional(dir, cname, cq, le, cond_stack, cond_sp, active, *line);
                        }
                        p = le;
                        if (*p == '\n') p++;
                        (*line)++;
                    }
                    if (!starts_pp_directive(p)) break;
                }
                segment = p;
                if (depth > 64) break;
                continue;
            }
            if (starts_pp_directive(p + 1) ||
                (!depth && (directive || !macro_continues_on_next_line(*src, p)))) break;
            pp_append(buf, cf_str_between(segment, p));
            pp_append(buf, CF_STR_LIT(" "));
            segment = ++p;
            (*line)++;
            if (depth > 64) break;
            continue;
        }
        if (*in_comment) {
            if (p[0] == '*' && p[1] == '/') {
                pp_append(buf, CF_STR_LIT(" "));
                *in_comment = false;
                p += 2;
            } else {
                p++;
            }
            segment = p;
            continue;
        }
        if (consume_splice(&p, &segment, line, buf)) continue;
        if (*p == '"' || *p == '\'') {
            char quote = *p++;
            while (*p && *p != '\n' && *p != quote) {
                if (*p == '\\') {
                    if (consume_splice(&p, &segment, line, buf)) continue;
                    if (p[1]) p++;
                }
                p++;
            }
            if (*p == quote) p++;
            continue;
        }
        if (p[0] == '/' && p[1] == '/') {
            comment = p;
            p += strcspn(p, "\n");
            if (!depth) break;
            pp_append(buf, cf_str_between(segment, comment));
            segment = p;
            comment = NULL;
            continue;
        }
        if (p[0] == '/' && p[1] == '*') {
            pp_append(buf, cf_str_between(segment, p));
            pp_append(buf, CF_STR_LIT(" "));
            *in_comment = true;
            p += 2;
            segment = p;
            continue;
        }
        if (*p == '(' && !directive) depth++;
        else if (*p == ')' && depth > 0) depth--;
        p++;
    }

    CfStr text = cf_str_between(segment, comment ? comment : p);
    if (buf->len) {
        pp_append(buf, text);
        text = cf_str(buf->data, buf->len);
    }

    if (*p == '\n') {
        p++;
        (*line)++;
    }
    *src = p;
    return text;
}

#include "frontend/objc/cocoa.inc"

static void preprocess_text(const char *src, int depth, CfStr dir, bool stable) {
    CF_CHECK_STACK();
    const char *p = src;
    const char *src_end = src + strlen(src);
#ifdef CF_LEX_PREFIX
    size_t input_size = (size_t)(src_end - src);
    if (depth == 0 && !CF_DEBUG && !s_dependency_output && !g_cf.lib_mode &&
        cf_batches_object_ir() && input_size >= (1536u << 10)) {
        const char *jobs = cf_safe_getenv("CF_OBJECT_JOBS");
        if (jobs ? atoi(jobs) > 1 : cf_hw_threads() > 1)
            s_lex_prefix_target = input_size * 3 / 5;
    }
#endif
#ifndef CF_EMBED
    uint32_t file_id = 1;
    if (CF_DEBUG && depth) {
        file_id = cf_debug_file(s_inc_paths[depth - 1].data);
        cf_debug_mark(s_pp_line, file_id, 0);
    }
#endif
    int line = 1;
    int line_bias = 0;
    int cond_stack[256];
    int cond_sp = 0;
    bool active = true;
    bool in_block_comment = false;

    while (*p) {
        /* Anchor the pp-line -> source-line map.  At this point every source
         * line consumed so far has already had all of its pp output emitted, so
         * (s_pp_line, line) is an exact correspondence point.  Recording only
         * on a delta change is sound because the mapping between anchors is
         * linear: src = pp_line + delta. */
        {
            int32_t d = (int32_t)(line + line_bias) - (int32_t)s_pp_line;
            uint16_t file = PP_CURRENT_FILE();
            if (s_line_map_n == 0 || s_line_map[s_line_map_n - 1].delta != d ||
                s_line_map[s_line_map_n - 1].file != file) {
                if (s_line_map_n < LINE_MAP_MAX) {
                    s_line_map[s_line_map_n].pp_line = s_pp_line;
                    s_line_map[s_line_map_n].delta   = d;
                    s_line_map[s_line_map_n].file    = file;
                    s_line_map_n++;
                }
            }
        }
        /* Dead-region fast path.  While !active the only thing emitted is the
         * newline that keeps line numbers stable, so a line that cannot start a
         * directive, open or close a comment, splice the next line, or leave a
         * parenthesis open (the line collector joins those, and emits a single
         * newline for the pair -- even here, so that line numbers do not drift
         * differently in dead code than in live code) can be skipped whole
         * instead of being walked by the comment/string state machine. */
        if (!active && !in_block_comment) {
            const char *s = p;
            while (*s == ' ' || *s == '\t' || *s == '\r') s++;
            if (*s != '#') {
                const char *q = p;
                int depth = 0;
                for (;;) {
                    size_t n = strcspn(q, "\n/\\()");
                    q += n;
                    if (*q == '(') { depth++; q++; continue; }
                    if (*q == ')') { if (depth > 0) depth--; q++; continue; }
                    break;
                }
                if (depth == 0 && *q == '\n') {
                    p = q + 1;
                    line++;
                    pp_emit_char('\n');
                    continue;
                }
            }
        }

        PpBuffer *scratch = &s_logical_lines[depth];
        s_source_line = line + line_bias;
#ifndef CF_EMBED
        const char *physical = p;
        unsigned physical_line = (unsigned)line;
#endif
        CfStr text = collect_line(&p, src_end, &line, &in_block_comment, scratch, cond_stack, &cond_sp, &active, dir, depth);
        const char *q = text.ptr;
        const char *end = q + text.len;
        while (q < end && (is_pp_space(*q) || *q == '\r')) q++;

        if (q < end && *q == '#') {
            q++;
            while (q < end && is_pp_space(*q)) q++;
            const char *kw = q;
            while (q < end && is_ident_char(*q)) q++;
            CfStr directive = cf_str_between(kw, q);
            while (q < end && is_pp_space(*q)) q++;

            if (cf_str_eq(directive, CF_STR_LIT("ifdef"))) {
                const char *id = q;
                while (q < end && is_ident_char(*q)) q++;
                bool ok = active && (find_macro(cf_str_between(id, q)) >= 0);
                if (cond_sp >= 256)
                    cf_die(line, "nested #if exceeds %d (conditional stack full)", 256);
                cond_stack[cond_sp++] = (active ? 2 : 0) | (ok ? 1 : 0);
                active = ok;
            } else if (cf_str_eq(directive, CF_STR_LIT("ifndef"))) {
                const char *id = q;
                while (q < end && is_ident_char(*q)) q++;
                bool ok = active && (find_macro(cf_str_between(id, q)) < 0);
                if (cond_sp >= 256)
                    cf_die(line, "nested #if exceeds %d (conditional stack full)", 256);
                cond_stack[cond_sp++] = (active ? 2 : 0) | (ok ? 1 : 0);
                active = ok;
            } else if (cf_str_eq(directive, CF_STR_LIT("if"))) {
                bool ok = active && eval_pp_if_cond(cf_str_between(q, end), dir);
                if (cond_sp >= 256)
                    cf_die(line, "nested #if exceeds %d (conditional stack full)", 256);
                cond_stack[cond_sp++] = (active ? 2 : 0) | (ok ? 1 : 0);
                active = ok;
            } else if (cf_str_eq(directive, CF_STR_LIT("elif"))) {
                if (cond_sp > 0) {
                    int prev = cond_stack[cond_sp - 1];
                    bool parent_active = (prev & 2) != 0;
                    bool was_taken = (prev & 1) != 0;
                    bool ok = parent_active && !was_taken && eval_pp_if_cond(cf_str_between(q, end), dir);
                    active = ok;
                    if (ok) cond_stack[cond_sp - 1] |= 1;
                }
            } else if (cf_str_eq(directive, CF_STR_LIT("elifdef")) ||
                       cf_str_eq(directive, CF_STR_LIT("elifndef"))) {
                if (cond_sp > 0) {
                    bool is_ndef = cf_str_eq(directive, CF_STR_LIT("elifndef"));
                    const char *id = q;
                    while (q < end && is_ident_char(*q)) q++;
                    bool defined = find_macro(cf_str_between(id, q)) >= 0;
                    int prev = cond_stack[cond_sp - 1];
                    bool parent_active = (prev & 2) != 0;
                    bool was_taken = (prev & 1) != 0;
                    bool ok = parent_active && !was_taken && (is_ndef ? !defined : defined);
                    active = ok;
                    if (ok) cond_stack[cond_sp - 1] |= 1;
                }
            } else if (cf_str_eq(directive, CF_STR_LIT("else"))) {
                if (cond_sp > 0) {
                    int prev = cond_stack[cond_sp - 1];
                    bool parent_active = (prev & 2) != 0;
                    bool was_taken = (prev & 1) != 0;
                    active = parent_active && !was_taken;
                    cond_stack[cond_sp - 1] = (prev & 2) | 1;
                }
            } else if (cf_str_eq(directive, CF_STR_LIT("endif"))) {
                if (cond_sp > 0) {
                    int prev = cond_stack[--cond_sp];
                    active = (prev & 2) != 0;
                }
            } else if (active && cf_str_eq(directive, CF_STR_LIT("define"))) {
                const char *id = q;
                while (q < end && is_ident_char(*q)) q++;
                CfStr name = cf_str_clip(cf_str_between(id, q), sizeof(s_macros[0].name));
                CfStr *params = acquire_macro_args();
                int nparams = -1;
                int va_index = -1;
                bool variadic = false;
                if (q < end && *q == '(') {
                    nparams = 0;
                    q++;
                    while (q < end && *q != ')') {
                        while (q < end && (is_pp_space(*q) || *q == ',')) q++;
                        if (q == end || *q == ')') break;
                        if (CF_STR_PREFIX_LIT(q, (size_t)(end - q), "...")) {
                            q += 3;
                            while (q < end && is_pp_space(*q)) q++;
                            if (q == end || *q != ')')
                                cf_die(line, "expected ')' after variadic macro parameter");
                            variadic = true;
                            va_index = nparams;
                            break;
                        }
                        const char *ps = q;
                        while (q < end && is_ident_char(*q)) q++;
                        if (q == ps || nparams == MAX_MACRO_PARAMS)
                            cf_die(line, "invalid or too many macro parameters (max %d)", MAX_MACRO_PARAMS);
                        params[nparams++] = cf_str_clip(cf_str_between(ps, q),
                                                        sizeof(((MacroParam *)0)->text));
                        {
                            const char *r = q;
                            while (r < end && is_pp_space(*r)) r++;
                            if (CF_STR_PREFIX_LIT(r, (size_t)(end - r), "...")) {
                                /* Named variadic parameter: X... */
                                va_index = nparams - 1;
                                variadic = true;
                                q = r + 3;
                                while (q < end && is_pp_space(*q)) q++;
                                if (q == end || *q != ')')
                                    cf_die(line, "expected ')' after variadic macro parameter");
                                break;
                            }
                        }
                        while (q < end && *q != ',' && *q != ')') q++;
                    }
                    if (q < end && *q == ')') q++;
                }
                while (q < end && is_pp_space(*q)) q++;
                const char *tail = end;
                while (tail > q && (is_pp_space(tail[-1]) || tail[-1] == '\r')) tail--;
                cf_pp_define_macro(name, cf_str_between(q, tail), params, nparams, variadic, stable && !scratch->len);
                if (va_index >= 0) {
                    int mi = find_macro(name);
                    if (mi >= 0) s_macros[mi].variadic_index = (int8_t)va_index;
                }
                release_macro_args();
            } else if (active && cf_str_eq(directive, CF_STR_LIT("undef"))) {
                const char *id = q;
                while (q < end && is_ident_char(*q)) q++;
                undef_macro(cf_str_clip(cf_str_between(id, q), sizeof(s_macros[0].name)));
            } else if (active && (cf_str_eq(directive, CF_STR_LIT("include")) ||
                                  (g_cf.objc_mode && cf_str_eq(directive, CF_STR_LIT("import"))))) {
                bool quoted = q < end && *q == '"';
                if (!quoted && (q == end || *q != '<')) {
                    /* Computed include: macro-expand the rest of the line
                     * (e.g. #include TRACE_INCLUDE(TRACE_INCLUDE_FILE)). */
                    s_if_exp.len = 0;
                    expand_to_buf(cf_str_between(q, end), 0, &s_if_exp, NULL, NULL, EXPAND_CONDITION);
                    const char *lp = s_if_exp.data;
                    const char *le = lp + s_if_exp.len;
                    while (lp < le && is_pp_space(*lp)) lp++;
                    quoted = lp < le && *lp == '"';
                    if (lp == le || (*lp != '<' && *lp != '"'))
                        cf_die(line, "#include expects \"file\" or <file> "
                                     "(computed includes are not supported)");
                    char delim2 = quoted ? '"' : '>';
                    const char *st2 = ++lp;
                    while (lp < le && *lp != delim2) lp++;
                    if (lp == st2 || lp == le) cf_die(line - 1, "invalid #include header name");
                    CfStr name2 = cf_str_between(st2, lp);
                    bool required2 = quoted;
#ifdef CF_EMBED
                    required2 = true;
#endif
                    if (!include_file(name2, dir, quoted, depth, line - 1) &&
                        !cf_pp_inject_virtual_header(name2) && required2)
                        cf_die(line - 1, quoted ? "cannot open included file \"%.*s\""
                                             : "cannot open included file <%.*s>", CF_STR_FMT(name2));
                    if (CF_DEBUG) cf_debug_mark(s_pp_line, file_id, 0);
                    q = end;
                    goto include_done;
                }
                char delimiter = quoted ? '"' : '>';
                const char *start = ++q;
                while (q < end && *q != delimiter) q++;
                if (q == start || q == end) cf_die(line - 1, "invalid #include header name");
                CfStr name = cf_str_between(start, q);
                bool required = quoted || g_cf.objc_mode;
#ifdef CF_EMBED
                required = true;
#endif
                if (!(g_cf.objc_mode && (cf_str_eq(name, CF_STR_LIT("Foundation/Foundation.h")) || objc_framework_header(name))) &&
                    !include_file(name, dir, quoted, depth, line - 1) &&
                    !cf_pp_inject_virtual_header(name) && required)
                    cf_die(line - 1, quoted ? "cannot open included file \"%.*s\""
                                            : "cannot open included file <%.*s>", CF_STR_FMT(name));
                if (CF_DEBUG) cf_debug_mark(s_pp_line, file_id, 0);
                include_done:;
            } else if (active && cf_str_eq(directive, CF_STR_LIT("error"))) {
                /* C99 6.10.1 requires #error to issue a diagnostic.  It used to
                 * fall through to the blank-line emit below, so a translation
                 * unit that was *required* to fail compiled cleanly.  Guarded by
                 * `active` so a #error in a dead #if branch stays dead. */
                CfStr message = q < end ? cf_str_between(q, end) : CF_STR_LIT("(no message)");
                cf_die(line, "#error %.*s", CF_STR_FMT(message));
            } else if (active && cf_str_eq(directive, CF_STR_LIT("line"))) {
                /* The line number (and optional file name) is macro-expanded
                 * before it is interpreted (C99 6.10.4). */
                s_if_exp.len = 0;
                expand_to_buf(cf_str_between(q, end), 0, &s_if_exp, NULL, NULL, 0);
                const char *lp = s_if_exp.data;
                const char *le = lp + s_if_exp.len;
                while (lp < le && is_pp_space(*lp)) lp++;
                if (lp == le || *lp < '0' || *lp > '9')
                    cf_die(s_source_line, "#line requires a positive integer");
                long n = 0;
                while (lp < le && *lp >= '0' && *lp <= '9') {
                    n = n * 10 + (*lp - '0');
                    if (n > INT_MAX) cf_die(s_source_line, "#line number is too large");
                    lp++;
                }
                line_bias = (int)n - line;
            } else if (active && cf_str_eq(directive, CF_STR_LIT("pragma"))) {
                /* Generated frontends use a numeric file id so paths never
                 * have to be escaped into generated C. Keep diagnostic and
                 * macro line numbers independent of debug locations. */
                if (CF_DEBUG && CF_DEBUG->generated && CF_STR_PREFIX_GT_LIT(q, (size_t)(end - q), "cf line ")) {
                    unsigned file = 0, original = 0;
                    q += 8;
                    while (q < end && *q >= '0' && *q <= '9')
                        file = file * 10 + (unsigned)(*q++ - '0');
                    while (q < end && *q == ' ') q++;
                    while (q < end && *q >= '0' && *q <= '9')
                        original = original * 10 + (unsigned)(*q++ - '0');
                    cf_debug_mark(s_pp_line + 1, file, original);
                }
                const char *r = q;
                while (r < end && (*r == ' ' || *r == '\t')) r++;
                if ((size_t)(end - r) >= 10 && !memcmp(r, "push_macro", 10) &&
                    (r + 10 == end || r[10] == ' ' || r[10] == '\t' || r[10] == '('))
                    macro_pragma(r + 10, end, true);
                else if ((size_t)(end - r) >= 9 && !memcmp(r, "pop_macro", 9) &&
                         (r + 9 == end || r[9] == ' ' || r[9] == '\t' || r[9] == '('))
                    macro_pragma(r + 9, end, false);
                if (cf_target_dos32() && CF_STR_PREFIX_GT_LIT(r, (size_t)(end - r), "cf") && is_pp_space(r[2]))
                    dos_pragma(r + 2, end, line);
                if ((g_cf.cli_flags & CLI_VERILOG) && (size_t)(end - r) >= 2 && !memcmp(r, "cf", 2) &&
                    (r + 2 == end || r[2] == ' ' || r[2] == '\t')) {
                    r += 2;
                    while (r < end && (*r == ' ' || *r == '\t')) r++;
                    if ((size_t)(end - r) >= 3 && memcmp(r, "hls", 3) == 0 &&
                        (r + 3 == end || r[3] == ' ' || r[3] == '\t')) {
                        r += 3;
                        while (r < end && (*r == ' ' || *r == '\t')) r++;
                        const char *kw = r;
                        while (r < end && !(*r == ' ' || *r == '\t' || *r == '=' || *r == '(')) r++;
                        size_t kwlen = (size_t)(r - kw);
                        while (r < end && (*r == ' ' || *r == '\t' || *r == '=' || *r == '(')) r++;
                        if ((size_t)(end - r) >= 2 && memcmp(r, "II", 2) == 0) {
                            r += 2;
                            while (r < end && (*r == ' ' || *r == '\t' || *r == '=')) r++;
                        }
                        uint16_t val = 0;
                        while (r < end && *r >= '0' && *r <= '9') {
                            val = (uint16_t)(val * 10u + (uint16_t)(*r - '0'));
                            r++;
                        }
                        if (CF_STR_EQ_LIT(kw, kwlen, "kernel")) {
                            cf_hls_pragma_add((uint32_t)line, CF_HLS_PRAGMA_KERNEL, val);
                        } else if (CF_STR_EQ_LIT(kw, kwlen, "stream")) {
                            cf_hls_pragma_add((uint32_t)line, CF_HLS_PRAGMA_STREAM, 1u);
                        } else if (CF_STR_EQ_LIT(kw, kwlen, "pipeline")) {
                            cf_hls_pragma_add((uint32_t)line, CF_HLS_PRAGMA_PIPELINE, val ? val : 1u);
                        } else if (CF_STR_EQ_LIT(kw, kwlen, "unroll")) {
                            cf_hls_pragma_add((uint32_t)line, CF_HLS_PRAGMA_UNROLL, val ? val : 2u);
                        }
                    }
                }
                /* other pragmas accepted and ignored (tigr.h uses #pragma once) */
            } else if (active && (cf_str_eq(directive, CF_STR_LIT("warning")) ||
                                  cf_str_eq(directive, CF_STR_LIT("ident")))) {
                /* accepted and ignored (no warning infrastructure) */
            } else if (active && directive.len &&
                       find_macro(CF_STR_LIT("__ASSEMBLER__")) < 0) {
                /* In assembly mode a '#' comment line (e.g. "# Setup stack"
                 * in trampoline_64.S) reaches here; gcc -E accepts it as a
                 * null directive, so only C mode dies on unknown names. */
                directive = cf_str_clip(directive, 31);
                cf_die(line, "unknown preprocessing directive '#%.*s'", CF_STR_FMT(directive));
            }
            /* A bare '#' is a legal null directive. */
            /* Emit blank line to preserve line numbers */
            pp_emit_char('\n');
            continue;
        }

        if (active && !s_dependency_output) {
#ifndef CF_EMBED
            size_t start = s_pp_output.len;
#endif
            expand_line_with_macros(text);
#ifndef CF_EMBED
            /* Only borrowed, unchanged source has byte-exact provenance. */
            if (CF_DEBUG && CF_DEBUG->analysis && text.ptr == physical &&
                s_pp_output.len - start == text.len &&
                !memcmp(s_pp_output.data + start, text.ptr, text.len))
                cf_analysis_span(start, text.len, file_id, physical_line);
#endif
        }
        pp_emit_char('\n');
#ifdef CF_LEX_PREFIX
        if (depth == 0 && s_lex_prefix_target && s_pp_output.len >= s_lex_prefix_target)
            try_lex_prefix();
#endif
    }
}

/* ============================================================================
 * C99 Tokenizer
 * ============================================================================ */
#define TOKEN_INITIAL_CAPACITY 4096u
#define TOKEN_RESERVE_LIMIT 131072u
static size_t s_token_capacity;

#ifdef CF_LEX_PREFIX
static bool s_lex_prefix_worker;
static size_t s_mapped_tokens;
#endif

static bool try_reserve_tokens(size_t capacity) {
#ifdef CF_LEX_PREFIX
    if (s_mapped_tokens) {
        Token *tokens = malloc(capacity * sizeof(*tokens));
        if (!tokens) return false;
        memcpy(tokens, g_cf.tokens, g_cf.tok_count * sizeof(*tokens));
        munmap(g_cf.tokens, s_mapped_tokens);
        g_cf.tokens = tokens;
        s_token_capacity = capacity;
        s_mapped_tokens = 0;
        return true;
    }
#endif
    Token *tokens = realloc(g_cf.tokens, capacity * sizeof(*tokens));
    if (!tokens) return false;
    g_cf.tokens = tokens;
    s_token_capacity = capacity;
    return true;
}

static void grow_tokens(size_t needed, uint32_t line) {
#ifdef CF_LEX_PREFIX
    if (s_lex_prefix_worker) _exit(1);
#endif
    size_t next = s_token_capacity ? s_token_capacity * 2 : TOKEN_INITIAL_CAPACITY;
    if (next < s_token_capacity) cf_die((int)line, "token table overflow");
    if (next < needed) next = needed;
    if (next > UINT32_MAX || next > SIZE_MAX / sizeof(Token))
        cf_die((int)line, "token table overflow");
    if (!try_reserve_tokens(next)) cf_die((int)line, "cannot grow token table");
}

_Static_assert(TOK_VIRTUAL_EXTERN <= 255, "token kind needs more than eight bits");
_Static_assert(sizeof(Token) == 16, "keep lexer tokens compact");

static void emit_tok(uint16_t kind, uint32_t len, uint32_t line, int64_t val) {
    if (g_cf.tok_count == s_token_capacity) grow_tokens((size_t)g_cf.tok_count + 1, line);
    Token *t = &g_cf.tokens[g_cf.tok_count++];
    t->kind = kind;
    t->len  = len;
    t->line = line;
    t->val  = val;
}

#if CF_FRONTEND_CHECKED_C
static void check_integer_literal(const char *start, const char *suffix, const char *end,
                                  uint64_t value, uint32_t line) {
    if (value > INT64_MAX || (*start == '0' && suffix - start > 1))
        cf_die((int)line, "--checked C requires a signed decimal integer literal in range");
    for (const char *p = start; p < suffix; p++) {
        if (*p < '0' || *p > '9')
            cf_die((int)line, "--checked C requires a signed decimal integer literal");
    }
    if (suffix == end) return;
    if ((*suffix != 'l' && *suffix != 'L') || end - suffix > 2 ||
        (end - suffix == 2 && suffix[1] != *suffix))
        cf_die((int)line, "--checked C supports only the L and LL integer suffixes");
}
#endif

static void emit_virtual_tokens(const VirtualDeclSpan *span, uint32_t line) {
    const VirtualDeclBlock *block = span->block;
    size_t needed = (size_t)g_cf.tok_count + block->token_count;
    if (needed > s_token_capacity) grow_tokens(needed, line);
    Token *out = g_cf.tokens + g_cf.tok_count;
    for (uint16_t i = 0; i < block->token_count; i++) {
        const VirtualDeclToken *tok = &block->tokens[i];
        int64_t val = tok->offset;
        if (tok->kind == TOK_IDENT || (tok->kind >= TOK_KW_VOID && tok->kind <= TOK_KW_NULL) ||
            tok->kind == TOK_KW_ATOMIC) val += (int64_t)span->offset;
        if (tok->prototype) val = (int64_t)(uintptr_t)&block->prototypes[tok->prototype - 1];
        out[i] = (Token){tok->kind, tok->length, line + tok->line, val};
    }
    g_cf.tok_count = (uint32_t)needed;
}

static inline uint32_t pp_source_line(uint32_t nl, uint32_t *map_index) {
    if (CF_DEBUG) cf_debug_token(nl);
    while (*map_index + 1 < s_line_map_n && s_line_map[*map_index + 1].pp_line <= nl)
        (*map_index)++;
#ifdef CF_EMBED
    if (s_line_map_n) cf_embed_note_token_file(g_cf.tok_count, s_line_map[*map_index].file);
#endif
    return s_line_map_n ? (uint32_t)((int32_t)nl + s_line_map[*map_index].delta) : nl + 1u;
}

static uint16_t lookup_keyword(const char *s, size_t len) {
    static const struct {
        CfStr kw;
        uint16_t kind;
        bool c23_only;
    } k_keywords[] = {
        { CF_STR_INIT("if"),           TOK_KW_IF,       false },
        { CF_STR_INIT("do"),           TOK_KW_DO,       false },
        { CF_STR_INIT("int"),          TOK_KW_INT,      false },
        { CF_STR_INIT("for"),          TOK_KW_FOR,      false },
        { CF_STR_INIT("void"),         TOK_KW_VOID,     false },
        { CF_STR_INIT("char"),         TOK_KW_CHAR,     false },
        { CF_STR_INIT("long"),         TOK_KW_LONG,     false },
        { CF_STR_INIT("else"),         TOK_KW_ELSE,     false },
        { CF_STR_INIT("case"),         TOK_KW_CASE,     false },
        { CF_STR_INIT("enum"),         TOK_KW_ENUM,     false },
        { CF_STR_INIT("goto"),         TOK_KW_GOTO,     false },
        { CF_STR_INIT("true"),         TOK_KW_TRUE,     false },
        { CF_STR_INIT("NULL"),         TOK_KW_NULL,     false },
        { CF_STR_INIT("bool"),         TOK_KW_BOOL,     true  },
        { CF_STR_INIT("short"),        TOK_KW_SHORT,    false },
        { CF_STR_INIT("float"),        TOK_KW_FLOAT,    false },
        { CF_STR_INIT("const"),        TOK_KW_CONST,    false },
        { CF_STR_INIT("while"),        TOK_KW_WHILE,    false },
        { CF_STR_INIT("break"),        TOK_KW_BREAK,    false },
        { CF_STR_INIT("union"),        TOK_KW_UNION,    false },
        { CF_STR_INIT("false"),        TOK_KW_FALSE,    false },
        { CF_STR_INIT("_Bool"),        TOK_KW_BOOL,     false },
        { CF_STR_INIT("double"),       TOK_KW_DOUBLE,   false },
        { CF_STR_INIT("signed"),       TOK_KW_SIGNED,   false },
        { CF_STR_INIT("struct"),       TOK_KW_STRUCT,   false },
        { CF_STR_INIT("static"),       TOK_KW_STATIC,   false },
        { CF_STR_INIT("extern"),       TOK_KW_EXTERN,   false },
        { CF_STR_INIT("inline"),       TOK_KW_INLINE,   false },
        { CF_STR_INIT("return"),       TOK_KW_RETURN,   false },
        { CF_STR_INIT("switch"),       TOK_KW_SWITCH,   false },
        { CF_STR_INIT("sizeof"),       TOK_KW_SIZEOF,   false },
        { CF_STR_INIT("_Atomic"),      TOK_KW_ATOMIC,   false },
        { CF_STR_INIT("typedef"),      TOK_KW_TYPEDEF,  false },
        { CF_STR_INIT("alignof"),      TOK_KW_ALIGNOF,  true  },
        { CF_STR_INIT("alignas"),      TOK_KW_ALIGNAS,  true  },
        { CF_STR_INIT("nullptr"),      TOK_KW_NULL,     true  },
        { CF_STR_INIT("default"),      TOK_KW_DEFAULT,  false },
        { CF_STR_INIT("_Complex"),     TOK_KW_COMPLEX,  false },
        { CF_STR_INIT("__inline"),     TOK_KW_INLINE,   false },
        { CF_STR_INIT("_Alignof"),     TOK_KW_ALIGNOF,  false },
        { CF_STR_INIT("_Alignas"),     TOK_KW_ALIGNAS,  false },
        { CF_STR_INIT("unsigned"),     TOK_KW_UNSIGNED, false },
        { CF_STR_INIT("continue"),     TOK_KW_CONTINUE, false },
        { CF_STR_INIT("restrict"),     TOK_KW_RESTRICT, false },
        { CF_STR_INIT("register"),     TOK_KW_REGISTER, false },
        { CF_STR_INIT("volatile"),     TOK_KW_VOLATILE, false },
        { CF_STR_INIT("__alignof"),    TOK_KW_ALIGNOF,  false },
        { CF_STR_INIT("__complex"),    TOK_KW_COMPLEX,  false },
        { CF_STR_INIT("__const__"),    TOK_KW_CONST,    false },
        { CF_STR_INIT("__inline__"),   TOK_KW_INLINE,   false },
        { CF_STR_INIT("__signed__"),   TOK_KW_SIGNED,   false },
        { CF_STR_INIT("__restrict"),   TOK_KW_RESTRICT, false },
        { CF_STR_INIT("__alignof__"),  TOK_KW_ALIGNOF,  false },
        { CF_STR_INIT("__complex__"),  TOK_KW_COMPLEX,  false },
        { CF_STR_INIT("__volatile__"), TOK_KW_VOLATILE, false },
        { CF_STR_INIT("__restrict__"), TOK_KW_RESTRICT, false },
    };
    if (len < 2 || len > 12) return TOK_IDENT;
    static uint8_t s_slots[128];
    static bool s_ready = false;
    if (!s_ready) {
        cf_str_index_build(s_slots, sizeof(s_slots) - 1, k_keywords,
                           sizeof(k_keywords[0]),
                           sizeof(k_keywords) / sizeof(k_keywords[0]));
        s_ready = true;
    }
    int idx = cf_str_index_find(s_slots, sizeof(s_slots) - 1, k_keywords,
                                sizeof(k_keywords[0]), cf_str(s, len));
    if (idx >= 0 && (!k_keywords[idx].c23_only || g_cf.c_std == 23))
        return k_keywords[idx].kind;
    return TOK_IDENT;
}

static unsigned hex_digit(unsigned char c) {
    return c <= '9' ? c - '0' : (c | 32) - 'a' + 10;
}

static int parse_escape(const char **pp) {
    const char *p = *pp;
    char c = *p++;
    int val = 0;
    switch (c) {
    case 'n':  val = '\n'; break;
    case 'r':  val = '\r'; break;
    case 't':  val = '\t'; break;
    case '\\': val = '\\'; break;
    case '\'': val = '\''; break;
    case '"':  val = '"';  break;
    case '?':  val = '?';  break;
    case '`':  val = '`';  break;  /* V-generated C escapes backticks. */
    case 'a':  val = '\a'; break;
    case 'b':  val = '\b'; break;
    case 'f':  val = '\f'; break;
    case 'v':  val = '\v'; break;
    case 'x': {
        while (isxdigit((unsigned char)*p)) {
            val = ((unsigned)val << 4) | hex_digit(*p);
            p++;
        }
        break;
    }
    default:
        if (c >= '0' && c <= '7') {
            val = c - '0';
            for (int k = 0; k < 2 && *p >= '0' && *p <= '7'; k++) {
                val = (val << 3) | (*p++ - '0');
            }
        } else {
            val = (unsigned char)c;
        }
        break;
    }
    *pp = p;
    return val;
}

static bool numeric_escape(char c) {
    return c == 'x' || (c >= '0' && c <= '7');
}

/* Character constants in #if and in the token stream use the same execution
 * character set. Hex and octal escapes specify their code unit directly. */
static int narrow_character(const char **pp, uint32_t line) {
    const char *p = *pp;
    int value;
    if (*p == '\\') {
        *pp = p + 1;
        value = parse_escape(pp);
        if (numeric_escape(p[1])) return value;
    } else {
        if (!*p) cf_die((int)line, "unterminated character literal");
        value = (unsigned char)*p;
        *pp = p + 1;
    }
    return g_cf.target_os == CF_OS_ZOS ? cf_s390x_to_ebcdic((uint8_t)value) : value;
}

/* Store source text in the execution character set before deduplication. */
uint32_t cf_c_store_text(const char *text, size_t length) {
    if (g_cf.target_os != CF_OS_ZOS) return cf_store_literal(text, length);
    uint32_t off = cf_reserve_literal(length);
    for (size_t i = 0; i < length; i++)
        g_cf.str_pool[off + i] = (char)cf_s390x_to_ebcdic((uint8_t)text[i]);
    return off;
}

/* Attributes and assembler names are read by the compiler and linker.
 * Decode a separate copy because an identical runtime literal can share
 * the original pool slot, and assembler labels retain their pool offset. */
CfStr cf_c_metadata_text(const Token *token) {
    if (token->kind == TOK_META_STR)
        return cf_str(g_cf.meta_pool + (uint32_t)token->val, token->len);
    uint32_t src = (uint32_t)token->val;
    if (g_cf.target_os != CF_OS_ZOS) return cf_str(g_cf.str_pool + src, token->len);
    uint8_t ascii[256] = {0};
    for (unsigned c = 0; c < 128; c++) ascii[cf_s390x_to_ebcdic(c)] = (uint8_t)c;
    uint32_t dst = cf_reserve_literal(token->len + 1u);
    for (uint32_t i = 0; i < token->len; i++) {
        uint8_t byte = (uint8_t)g_cf.str_pool[src + i];
        g_cf.str_pool[dst + i] = (char)(ascii[byte] ? ascii[byte] : byte);
    }
    g_cf.str_pool[dst + token->len] = 0;
    return cf_str(g_cf.str_pool + dst, token->len);
}

/* \u or \U, at the u or U. */
static uint32_t parse_universal_character(const char **pp, uint32_t line) {
    const char *p = *pp;
    unsigned digits = *p++ == 'u' ? 4 : 8;
    uint32_t code = 0;
    for (unsigned i = 0; i < digits; i++, p++) {
        if (!isxdigit((unsigned char)*p))
            cf_die((int)line, "incomplete universal character escape");
        code = (code << 4) | hex_digit(*p);
    }
    if (code > 0x10ffff || (code >= 0xd800 && code <= 0xdfff) ||
        (code < 0xa0 && code != '$' && code != '@' && code != 0x60))
        cf_die((int)line, "invalid universal character U+%04X", code);
    *pp = p;
    return code;
}

static size_t string_escape(const char **pp, uint32_t line, char bytes[4]) {
    const char *p = *pp;
    if (*p != 'u' && *p != 'U') {
        bytes[0] = (char)parse_escape(pp);
        return 1;
    }
    uint32_t code = parse_universal_character(pp, line);

    size_t len = code < 0x80 ? 1 : code < 0x800 ? 2 : code < 0x10000 ? 3 : 4;
    static const unsigned lead[] = { 0, 0, 0xc0, 0xe0, 0xf0 };
    for (size_t i = len - 1; i > 0; i--) {
        bytes[i] = (char)(0x80 | (code & 0x3f));
        code >>= 6;
    }
    bytes[0] = (char)(lead[len] | code);
    return len;
}

/* ---- Prefixed character and string literals ---------------------------------
 * L (wchar_t), u (char16_t) and U (char32_t) take code units of their type:
 * UTF-16 for 16-bit units, UTF-32 for 32-bit ones.  u8 strings keep the
 * source UTF-8 encoding even on targets with a different execution charset. */

typedef enum { ENC_NONE, ENC_UTF8, ENC_WIDE, ENC_UTF16, ENC_UTF32 } Encoding;

static size_t encoding_prefix(const char *p, Encoding *encoding) {
    if (p[0] == 'L') *encoding = ENC_WIDE;
    else if (p[0] == 'U') *encoding = ENC_UTF32;
    else if (p[0] == 'u' && p[1] == '8') *encoding = ENC_UTF8;
    else if (p[0] == 'u') *encoding = ENC_UTF16;
    else *encoding = ENC_NONE;
    return *encoding == ENC_NONE ? 0 : *encoding == ENC_UTF8 ? 2 : 1;
}

static uint16_t encoding_base(Encoding encoding) {
    if (encoding == ENC_UTF16) return TY_U16;
    if (encoding == ENC_UTF32) return TY_U32;
    bool uns = cf_wchar_is_unsigned();
    return cf_wchar_size() == 2 ? (uns ? TY_U16 : TY_I16) : (uns ? TY_U32 : TY_I32);
}

static uint32_t encoding_unit_size(Encoding encoding) {
    return encoding == ENC_WIDE ? cf_wchar_size() : encoding == ENC_UTF16 ? 2u : encoding == ENC_UTF32 ? 4u : 1u;
}

/* Decodes one UTF-8 sequence of the source. */
static uint32_t decode_utf8(const char **pp, uint32_t line) {
    const unsigned char *p = (const unsigned char *)*pp;
    uint32_t code = *p++;
    unsigned extra = code < 0x80 ? 0 : (code & 0xE0) == 0xC0 ? 1 : (code & 0xF0) == 0xE0 ? 2 :
                     (code & 0xF8) == 0xF0 ? 3 : 4;
    if (extra == 4) cf_die((int)line, "invalid UTF-8 in a wide literal");
    if (extra) code &= 0x3Fu >> extra;
    for (unsigned i = 0; i < extra; i++, p++) {
        if ((*p & 0xC0) != 0x80) cf_die((int)line, "invalid UTF-8 in a wide literal");
        code = code << 6 | (*p & 0x3Fu);
    }
    if (code > 0x10FFFF || (code >= 0xD800 && code <= 0xDFFF))
        cf_die((int)line, "invalid UTF-8 in a wide literal");
    *pp = (const char *)p;
    return code;
}

/* The next character of a prefixed literal, as a code point (`*is_unit`
 * false) or, for \x and octal escapes, as a code unit. */
static uint32_t wide_character(const char **pp, uint32_t line, bool *is_unit) {
    const char *p = *pp;
    *is_unit = false;
    if (*p != '\\') return decode_utf8(pp, line);
    p++;
    if (*p == 'u' || *p == 'U') {
        *pp = p;
        return parse_universal_character(pp, line);
    }
    *is_unit = numeric_escape(*p);
    uint32_t value = 0;
    if (*p == 'x') {
        p++;
        if (!isxdigit((unsigned char)*p)) cf_die((int)line, "\\x used with no following hex digits");
        for (; isxdigit((unsigned char)*p); p++) {
            if (value >> 28) cf_die((int)line, "hex escape sequence out of range");
            value = value << 4 | hex_digit(*p);
        }
        *pp = p;
        return value;
    }
    *pp = p;
    return (uint32_t)parse_escape(pp);
}

static void check_unit(uint32_t value, uint32_t unit_size, uint32_t line) {
    if (unit_size < 4 && value >> (8 * unit_size))
        cf_die((int)line, "escape sequence out of range");
}

/* Wide strings are also read directly from the literal pool by target code. */
static void store_wide_unit(uint32_t value, uint32_t size) {
    uint32_t off = cf_reserve_literal(size);
    for (uint32_t i = 0; i < size; i++) {
        uint32_t byte = cf_target_big_endian() ? size - 1u - i : i;
        g_cf.str_pool[off + byte] = (char)(value >> (8u * i));
    }
}

/* Appends `code` as code units of `unit_size` bytes; returns their count. */
static uint32_t store_code_point(uint32_t code, uint32_t unit_size) {
    if (unit_size == 4 || code < 0x10000) {
        store_wide_unit(code, unit_size);
        return 1;
    }
    store_wide_unit(0xD800 + ((code - 0x10000) >> 10), 2);
    store_wide_unit(0xDC00 + (code & 0x3FF), 2);
    return 2;
}

/* A character literal with an L, u or U prefix, from its opening quote. */
static int64_t lex_wide_character(const char **pp, uint32_t line, Encoding encoding) {
    const char *p = *pp + 1;
    if (*p == '\'' || *p == '\n' || !*p) cf_die((int)line, "empty character literal");
    bool is_unit;
    uint32_t value = wide_character(&p, line, &is_unit);
    uint32_t unit_size = encoding_unit_size(encoding);
    if (is_unit) check_unit(value, unit_size, line);
    else if (unit_size == 2 && value > 0xFFFF)
        cf_die((int)line, "character U+%04X does not fit in a 16-bit character literal", value);
    if (*p != '\'') cf_die((int)line, "multi-character wide character literals are not supported");
    *pp = p + 1;
    uint16_t base = encoding_base(encoding);
    if (base == TY_I16) return (int16_t)value;
    if (base == TY_I32) return (int32_t)value;
    return value;
}

/* A prefix applies to the whole sequence of adjacent string literals. */
static Encoding string_sequence_encoding(const char *p, uint32_t line) {
    Encoding result = ENC_NONE;
    for (;;) {
        Encoding encoding;
        p += encoding_prefix(p, &encoding);
        if (*p != '"') return result;
        if (encoding != ENC_NONE) {
            if (result != ENC_NONE && result != encoding)
                cf_die((int)line, "concatenation of string literals with different prefixes");
            result = encoding;
        }
        for (p++; *p && *p != '"'; p++)
            if (*p == '\\' && p[1]) p++;
        if (*p) p++;
        while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;
    }
}

/* Whether a string literal, prefixed or not, starts at p. */
static bool string_literal_starts(const char *p) {
    Encoding encoding;
    return p[encoding_prefix(p, &encoding)] == '"';
}

/* Lexes adjacent string literals, one of them L, u or U prefixed, into a
 * TOK_WSTR. */
static const char *lex_wide_strings(const char *p, uint32_t *line_io, Encoding encoding) {
    uint32_t line = *line_io;
    uint32_t unit_size = encoding_unit_size(encoding);
    while (g_cf.str_used % unit_size) cf_store_literal("", 1);
    uint32_t off = g_cf.str_used, units = 0;
    for (;;) {
        Encoding piece;
        p += encoding_prefix(p, &piece);
        p++;
        while (*p != '"') {
            if (!*p) cf_die((int)line, "unterminated string literal");
            if (*p == '\n') { line++; p++; continue; }
            if (p[0] == '\\' && p[1] == '\n') { p += 2; line++; continue; }
            bool is_unit;
            uint32_t value = wide_character(&p, line, &is_unit);
            if (is_unit) {
                check_unit(value, unit_size, line);
                store_wide_unit(value, unit_size);
                units++;
            } else {
                units += store_code_point(value, unit_size);
            }
        }
        p++;
        const char *look = p;
        uint32_t look_line = line;
        while (*look == ' ' || *look == '\t' || *look == '\r' || *look == '\n') {
            if (*look == '\n') look_line++;
            look++;
        }
        if (!string_literal_starts(look)) break;
        p = look;
        line = look_line;
    }
    if (units > CF_TOKEN_MAX_LEN) cf_die((int)line, "string literal exceeds %u characters", CF_TOKEN_MAX_LEN);
    store_wide_unit(0, unit_size);
    emit_tok(TOK_WSTR, units, line, (int64_t)off | (int64_t)encoding_base(encoding) << 32);
    *line_io = line;
    return p;
}

/* Clang's __has_feature, true for pointer authentication where images
 * have it, with the macros arm64e code tests. */
static void define_features(void) {
    static const CfStr feature[] = { CF_STR_INIT("x") };
    cf_pp_define_macro(CF_STR_LIT("__has_feature"), CF_STR_LIT("__cf_feature_ ## x"), feature, 1, false, true);
#ifdef CF_EMBED
    if (g_cf.target_arch == ARCH_ARM64 && cf_embed_arm64_ptrauth()) {
        DEFINE_MACRO("__cf_feature_ptrauth_intrinsics", "1");
        DEFINE_MACRO("__cf_feature_ptrauth_calls", "1");
        DEFINE_MACRO("__cf_feature_ptrauth_returns", "1");
        DEFINE_MACRO("__arm64e__", "1");
        DEFINE_MACRO("__PTRAUTH__", "1");
        DEFINE_MACRO("__PTRAUTH_INTRINSICS__", "1");
        DEFINE_MACRO("__ptrauth_abi_version__", "0");
    }
#endif
}

/* GCC's generic atomic builtins, which pass values through pointers, in
 * terms of the _n ones. */
static void define_generic_atomics(void) {
    static const CfStr p[] = { CF_STR_INIT("p"), CF_STR_INIT("v"), CF_STR_INIT("r"), CF_STR_INIT("m") };
    static const CfStr load[] = { CF_STR_INIT("p"), CF_STR_INIT("r"), CF_STR_INIT("m") };
    static const CfStr cas[] = { CF_STR_INIT("p"), CF_STR_INIT("e"), CF_STR_INIT("d"), CF_STR_INIT("w"),
                                 CF_STR_INIT("s"), CF_STR_INIT("f") };
    cf_pp_define_macro(CF_STR_LIT("__atomic_load"), CF_STR_LIT("((void)(*(r) = __atomic_load_n((p), (m))))"),
                       load, 3, false, true);
    cf_pp_define_macro(CF_STR_LIT("__atomic_store"), CF_STR_LIT("__atomic_store_n((p), *(r), (m))"),
                       load, 3, false, true);
    cf_pp_define_macro(CF_STR_LIT("__atomic_exchange"),
                       CF_STR_LIT("((void)(*(r) = __atomic_exchange_n((p), *(v), (m))))"), p, 4, false, true);
    cf_pp_define_macro(CF_STR_LIT("__atomic_compare_exchange"),
                       CF_STR_LIT("__atomic_compare_exchange_n((p), (e), *(d), (w), (s), (f))"), cas, 6, false, true);
}

/* ---- Template-batch lexing ------------------------------------------
 * The template parent lexes+synths the forced-include prefix once.
 * Children (batch_child) append their TU's preprocessed text and
 * tokens after the template's, keeping the macro table, string pool,
 * line map, virtual spans and __COUNTER__ sequence intact, so synth
 * registries and token indices from the template stay valid. */
void cf_batch_reserve_pp(void) {
    /* Pre-grow pp output so appending TU text in children never
     * reallocates (template token text pointers must stay valid). */
    pp_reserve(&s_pp_output, 256u << 20);
}
void cf_batch_lex_snapshot(void) {
    g_cf.batch_pp_start = (uint32_t)s_pp_output.len;
    g_cf.batch_pp_lines = s_pp_line;
    g_cf.batch_map_start = s_line_map_n;
    g_cf.batch_span_start = (uint32_t)s_vdecl_span_count;
    g_cf.batch_tok_start = g_cf.tok_count;
    g_cf.batch_pp_base = s_pp_output.data;
    uint32_t mi = 0;
    g_cf.batch_line_start = pp_source_line(s_pp_line, &mi);
}
bool cf_batch_pp_base_ok(void) {
    return s_pp_output.data == g_cf.batch_pp_base;
}
static void preprocess_source_batch(const char *src) {
    while (s_macro_arg_blocks) release_macro_args();
    preprocess_text(src, 0, cf_str_cstr(g_cf.base_dir), true);
    pp_reserve(&s_pp_output, 1);
    s_pp_output.data[s_pp_output.len] = '\0';
    g_cf.pp_buf = s_pp_output.data;
}

static void preprocess_source(const char *src, bool use_cli_defines) {
    if (g_cf.batch_child) {
        preprocess_source_batch(src);
        return;
    }
    while (s_macro_arg_blocks) release_macro_args();
    if (g_cf.allow_buffer_growth) {
        if (s_macros == s_static_macros) {
            s_macros = NULL;
            s_macro_capacity = 0;
        }
        if (s_macro_saves == s_static_macro_saves) {
            s_macro_saves = NULL;
            s_macro_save_capacity = 0;
        }
    } else {
        if (s_macros != s_static_macros) {
            pp_apply_static_policy();
            free(s_macros);
            s_macros = s_static_macros;
            s_macro_capacity = PP_STATIC_MACROS;
        }
        if (s_macro_saves != s_static_macro_saves) {
            pp_apply_static_policy();
            free(s_macro_saves);
            s_macro_saves = s_static_macro_saves;
            s_macro_save_capacity = PP_STATIC_MACRO_SAVES;
        }
    }
    s_macro_count = 0;
    s_macro_save_count = 0;
    s_macro_text.len = 0;
    s_macro_params.len = 0;
    /* The first unit starts with a zeroed index. Mark it used before parsing. */
    static bool has_previous_unit;
    if (has_previous_unit) {
        memset(s_macro_head, 0, sizeof(s_macro_head));
        memset(s_macro_lengths, 0, sizeof(s_macro_lengths));
    }
    s_macro_has_newlines = false;
    has_previous_unit = true;
    g_cf.pp_buf = NULL;
    s_pp_output.len = 0;
    s_vdecl_span_count = 0;
    s_pp_line     = 0;
    s_pp_counter  = 0;
    s_line_map_n  = 0;
    cf_pp_reset_virtual_headers();
    g_cf.tok_count = 0;
    g_cf.str_used  = 0;
    g_cf.meta_used = 0;
    memset(s_literal_dedup, 0, sizeof(s_literal_dedup));

    if (g_cf.objc_mode) {
        g_cf.objc_appkit = g_cf.objc_webkit = false;
        DEFINE_MACRO("__OBJC__", "1");
        DEFINE_MACRO("NSUTF8StringEncoding", "4UL");
        DEFINE_MACRO("YES", "1");
        DEFINE_MACRO("NO", "0");
        DEFINE_MACRO("nil", "((void *)0)");
        cf_pp_emit_str("typedef unsigned char BOOL; typedef void *id; typedef void *instancetype; typedef void *Class; typedef void *SEL; "
                       "typedef void NSString; typedef void NSNumber; typedef void NSArray; typedef void NSObject; "
                       "typedef void NSDictionary; typedef void NSMutableDictionary; typedef void NSMutableArray;  "
                       "typedef long NSInteger; typedef unsigned long NSUInteger; typedef void NSValue; "
                       "typedef struct { double x, y; } NSPoint; typedef struct { double width, height; } NSSize; "
                       "typedef struct { NSPoint origin; NSSize size; } NSRect; "
                       "typedef struct { unsigned long location, length; } NSRange; ");
    }
    DEFINE_MACRO("__STDC__", "1");
    {
        int std = g_cf.c_std ? g_cf.c_std : 17;
        if (std == 99)      DEFINE_MACRO("__STDC_VERSION__", "199901L");
        else if (std == 11) DEFINE_MACRO("__STDC_VERSION__", "201112L");
        else if (std == 23) DEFINE_MACRO("__STDC_VERSION__", "202311L");
        else                DEFINE_MACRO("__STDC_VERSION__", "201710L");
    }
    if (cf_target_ilp32()) {
        /* ESP32 / Xtensa: ILP32. */
        DEFINE_MACRO("__SIZE_TYPE__", "unsigned int");
        DEFINE_MACRO("__PTRDIFF_TYPE__", "int");
        DEFINE_MACRO("__UINTPTR_TYPE__", "unsigned int");
        DEFINE_MACRO("__INTPTR_TYPE__", "int");
    } else if (cf_target_llp64()) {
        /* Windows x64: LLP64 -- 64-bit pointers and size_t, 32-bit long. */
        DEFINE_MACRO("__SIZE_TYPE__", "unsigned long long");
        DEFINE_MACRO("__PTRDIFF_TYPE__", "long long");
        DEFINE_MACRO("__UINTPTR_TYPE__", "unsigned long long");
        DEFINE_MACRO("__INTPTR_TYPE__", "long long");
    } else if (cf_target_int16() || cf_target_pdp11() || g_cf.target_arch == ARCH_6809) {
        /* 16-bit targets: 16-bit pointers and size_t. */
        DEFINE_MACRO("__SIZE_TYPE__", "unsigned short");
        DEFINE_MACRO("__PTRDIFF_TYPE__", "short");
        DEFINE_MACRO("__UINTPTR_TYPE__", "unsigned short");
        DEFINE_MACRO("__INTPTR_TYPE__", "short");
    } else {
        /* Every other CFabric target is LP64. */
        DEFINE_MACRO("__SIZE_TYPE__", "unsigned long");
        DEFINE_MACRO("__PTRDIFF_TYPE__", "long");
        DEFINE_MACRO("__UINTPTR_TYPE__", "unsigned long");
        DEFINE_MACRO("__INTPTR_TYPE__", "long");
        DEFINE_MACRO("__LP64__", "1");
        if (cf_uses_quad()) DEFINE_MACRO("__SIZEOF_LONG_DOUBLE__", "16");
        else                DEFINE_MACRO("__SIZEOF_LONG_DOUBLE__", "8");
    }
    if (cf_target_windows()) {
        DEFINE_MACRO("_WIN32", "1");
        DEFINE_MACRO("_WIN64", "1");
        DEFINE_MACRO("__SIZEOF_POINTER__", "8");
        DEFINE_MACRO("__SIZEOF_SIZE_T__", "8");
        DEFINE_MACRO("__SIZEOF_PTRDIFF_T__", "8");
        DEFINE_MACRO("__SIZEOF_LONG__", "4");
        DEFINE_MACRO("__SIZEOF_LONG_LONG__", "8");
        DEFINE_MACRO("__SIZEOF_INT__", "4");
        DEFINE_MACRO("__SIZEOF_SHORT__", "2");
        DEFINE_MACRO("__SIZEOF_WCHAR_T__", "2");
        DEFINE_MACRO("__SIZEOF_FLOAT__", "4");
        DEFINE_MACRO("__SIZEOF_DOUBLE__", "8");
        DEFINE_MACRO("__SIZEOF_LONG_DOUBLE__", "8");
        /* MSVC keywords: one calling convention on x64 and arm64, and
         * qualifiers with no effect there. */
        static const char *const no_ops[] = {
            "__cdecl", "__stdcall", "__fastcall", "__vectorcall", "__thiscall", "__clrcall",
            "_cdecl", "_stdcall", "_fastcall", "__ptr32", "__ptr64", "__unaligned", "__w64",
        };
        for (size_t i = 0; i < sizeof(no_ops) / sizeof(no_ops[0]); i++)
            cf_pp_define_macro(cf_str_cstr(no_ops[i]), CF_STR_LIT(""), NULL, -1, false, true);
        DEFINE_MACRO("__forceinline", "__inline");
        DEFINE_MACRO("__int8", "char");
        DEFINE_MACRO("__int16", "short");
        DEFINE_MACRO("__int32", "int");
        DEFINE_MACRO("__int64", "long long");
    }
    DEFINE_MACRO("__GNUC__", "4");
    DEFINE_MACRO("__GNUC_MINOR__", "2");
    DEFINE_MACRO("__GNUC_PATCHLEVEL__", "1");
    DEFINE_MACRO("__SIZEOF_INT128__", "16");
    if (g_cf.target_arch == ARCH_X64) DEFINE_MACRO("__GCC_ASM_FLAG_OUTPUTS__", "1");
    {
        static const CfStr pragma_arg = CF_STR_INIT("x");
        cf_pp_define_macro(CF_STR_LIT("_Pragma"), CF_STR_LIT(""), &pragma_arg, 1, false, true);
    }
    DEFINE_MACRO("__LINE__", "__LINE__");
    DEFINE_MACRO("__COUNTER__", "__COUNTER__");
    if (cf_char_is_unsigned()) DEFINE_MACRO("__CHAR_UNSIGNED__", "1");

    /* Built-in target identification macros */
    DEFINE_MACRO("__CFABRIC__", "1");
    /* The target ABI, for headers that must key on it even when the program is
     * compiled without --hosted (where __APPLE__ is not predefined). */
    if (g_cf.target_os == CF_OS_DARWIN) DEFINE_MACRO("__CF_TARGET_DARWIN__", "1");
    if (g_cf.cli_flags & CLI_VERILOG)
        DEFINE_MACRO("__VERILOG__", "1");
    if (g_cf.target_arch == ARCH_CUDA || g_cf.target_arch == ARCH_HIP ||
        g_cf.target_arch == ARCH_METAL)
        DEFINE_MACRO("__CF_GPU__", "1");
    if (g_cf.cli_flags & CLI_PIC) {
        DEFINE_MACRO("__PIC__", "2");
        DEFINE_MACRO("__pic__", "2");
        DEFINE_MACRO("__PIE__", "2");
        DEFINE_MACRO("__pie__", "2");
    }
    DEFINE_MACRO("__ATOMIC_RELAXED", "0");
    DEFINE_MACRO("__ATOMIC_CONSUME", "1");
    DEFINE_MACRO("__ATOMIC_ACQUIRE", "2");
    DEFINE_MACRO("__ATOMIC_RELEASE", "3");
    DEFINE_MACRO("__ATOMIC_ACQ_REL", "4");
    DEFINE_MACRO("__ATOMIC_SEQ_CST", "5");
    define_generic_atomics();
    define_features();
    if (g_cf.target_arch == ARCH_ARM64) {
        DEFINE_MACRO("__aarch64__", "1");
        DEFINE_MACRO("__AARCH64EL__", "1");
    } else if (g_cf.target_arch == ARCH_SBPF) {
        DEFINE_MACRO("__sbpf__", "1");
        DEFINE_MACRO("__solana__", "1");
    } else if (g_cf.target_arch == ARCH_BPF) {
        DEFINE_MACRO("__bpf__", "1");
        DEFINE_MACRO("__BPF__", "1");
    } else if (g_cf.target_arch == ARCH_RV64) {
        DEFINE_MACRO("__riscv", "1");
        DEFINE_MACRO("__riscv_xlen", "64");
        if (g_cf.cli_flags & CLI_ZBB) DEFINE_MACRO("__riscv_zbb", "1");
    } else if (g_cf.target_arch == ARCH_LOONGARCH64) {
        if (g_cf.la_linux) DEFINE_MACRO("__linux__", "1");
        DEFINE_MACRO("__loongarch__", "1");
        DEFINE_MACRO("__loongarch64", "1");
        DEFINE_MACRO("__loongarch_grlen", "64");
        DEFINE_MACRO("__loongarch_frlen", "64");
        DEFINE_MACRO("__loongarch_lp64", "1");
        DEFINE_MACRO("__loongarch_double_float", "1");
        DEFINE_MACRO("__loongarch_hard_float", "1");
        DEFINE_MACRO("__SIZEOF_SHORT__", "2");
        DEFINE_MACRO("__SIZEOF_LONG_LONG__", "8");
        DEFINE_MACRO("__SIZEOF_PTRDIFF_T__", "8");
        DEFINE_MACRO("__SIZEOF_FLOAT__", "4");
        DEFINE_MACRO("__SIZEOF_DOUBLE__", "8");
        DEFINE_MACRO("__SIZEOF_WCHAR_T__", "4");
        DEFINE_MACRO("__ORDER_BIG_ENDIAN__", "4321");
        DEFINE_MACRO("__SIZEOF_INT__", "4");
        DEFINE_MACRO("__SIZEOF_LONG__", "8");
        DEFINE_MACRO("__SIZEOF_POINTER__", "8");
        DEFINE_MACRO("__SIZEOF_SIZE_T__", "8");
        DEFINE_MACRO("__ORDER_LITTLE_ENDIAN__", "1234");
        DEFINE_MACRO("__BYTE_ORDER__", "__ORDER_LITTLE_ENDIAN__");
    } else if (g_cf.target_arch == ARCH_S390X) {
        DEFINE_MACRO("__s390__", "1");
        DEFINE_MACRO("__s390x__", "1");
        DEFINE_MACRO("__zarch__", "1");
        DEFINE_MACRO("_LP64", "1");
        DEFINE_MACRO("__BIG_ENDIAN__", "1");
        DEFINE_MACRO("__ORDER_BIG_ENDIAN__", "4321");
        DEFINE_MACRO("__ORDER_LITTLE_ENDIAN__", "1234");
        DEFINE_MACRO("__BYTE_ORDER__", "__ORDER_BIG_ENDIAN__");
        DEFINE_MACRO("__SIZEOF_SHORT__", "2");
        DEFINE_MACRO("__SIZEOF_INT__", "4");
        DEFINE_MACRO("__SIZEOF_LONG__", "8");
        DEFINE_MACRO("__SIZEOF_LONG_LONG__", "8");
        DEFINE_MACRO("__SIZEOF_POINTER__", "8");
        DEFINE_MACRO("__SIZEOF_SIZE_T__", "8");
        DEFINE_MACRO("__SIZEOF_PTRDIFF_T__", "8");
        DEFINE_MACRO("__SIZEOF_WCHAR_T__", "4");
        if (g_cf.target_os == CF_OS_ZOS) {
            DEFINE_MACRO("__MVS__", "1");
            DEFINE_MACRO("__TOS_MVS__", "1");
            DEFINE_MACRO("__TOS_390__", "1");
        } else if (g_cf.target_os == CF_OS_LINUX) {
            DEFINE_MACRO("__linux__", "1");
            DEFINE_MACRO("__linux", "1");
            DEFINE_MACRO("__unix__", "1");
            DEFINE_MACRO("__unix", "1");
            DEFINE_MACRO("__ELF__", "1");
        }
    } else if (g_cf.target_arch == ARCH_X86) {
        /* Intel IA-32: ILP32, little-endian, `char` is signed, `long double`
         * is the 80-bit x87 type (12 bytes at 4-byte alignment). */
        DEFINE_MACRO("__i386__", "1");
        DEFINE_MACRO("__i386", "1");
        if (g_cf.code16gcc) DEFINE_MACRO("__code16gcc__", "1");
        if (g_cf.target_cpu == CF_CPU_X86_I686) {
            DEFINE_MACRO("__i686__", "1");
            DEFINE_MACRO("__i686", "1");
        }
        DEFINE_MACRO("__ILP32__", "1");
        DEFINE_MACRO("__ATOMIC_RELAXED", "0");
        DEFINE_MACRO("__ATOMIC_CONSUME", "1");
        DEFINE_MACRO("__ATOMIC_ACQUIRE", "2");
        DEFINE_MACRO("__ATOMIC_RELEASE", "3");
        DEFINE_MACRO("__ATOMIC_ACQ_REL", "4");
        DEFINE_MACRO("__ATOMIC_SEQ_CST", "5");
        DEFINE_MACRO("__SIZEOF_INT__", "4");
        DEFINE_MACRO("__SIZEOF_LONG__", "4");
        DEFINE_MACRO("__SIZEOF_LONG_LONG__", "8");
        DEFINE_MACRO("__SIZEOF_POINTER__", "4");
        DEFINE_MACRO("__SIZEOF_SIZE_T__", "4");
        DEFINE_MACRO("__SIZEOF_PTRDIFF_T__", "4");
        DEFINE_MACRO("__SIZEOF_SHORT__", "2");
        DEFINE_MACRO("__SIZEOF_FLOAT__", "4");
        DEFINE_MACRO("__SIZEOF_DOUBLE__", "8");
        DEFINE_MACRO("__SIZEOF_LONG_DOUBLE__", "12");
        DEFINE_MACRO("__SIZEOF_WCHAR_T__", "4");
    } else if (g_cf.target_arch == ARCH_XTENSA) {
        /* Espressif ESP32 / ESP32-S2 / ESP32-S3: Xtensa LX6/LX7, little-endian,
         * ILP32, call0 ABI.  Plain `char` is unsigned. */
        DEFINE_MACRO("__xtensa__", "1");
        DEFINE_MACRO("__XTENSA__", "1");
        DEFINE_MACRO("__XTENSA_EL__", "1");
        DEFINE_MACRO("__XTENSA_CALL0_ABI__", "1");
        DEFINE_MACRO("__CHAR_UNSIGNED__", "1");
        DEFINE_MACRO("__SIZEOF_INT__", "4");
        DEFINE_MACRO("__SIZEOF_LONG__", "4");
        DEFINE_MACRO("__SIZEOF_LONG_LONG__", "8");
        DEFINE_MACRO("__SIZEOF_POINTER__", "4");
        DEFINE_MACRO("__SIZEOF_SIZE_T__", "4");
        DEFINE_MACRO("__SIZEOF_PTRDIFF_T__", "4");
        DEFINE_MACRO("__SIZEOF_SHORT__", "2");
        DEFINE_MACRO("__SIZEOF_FLOAT__", "4");
        DEFINE_MACRO("__SIZEOF_DOUBLE__", "8");
        DEFINE_MACRO("__SIZEOF_LONG_DOUBLE__", "8");
        DEFINE_MACRO("__SIZEOF_WCHAR_T__", "2");
    } else if (cf_target_int16()) {
        if (g_cf.target_arch == ARCH_AVR) {
            DEFINE_MACRO("__AVR__", "1");
            DEFINE_MACRO("__AVR_ARCH__", "5");
            DEFINE_MACRO("__AVR_ATmega328P__", "1");
        } else {
            DEFINE_MACRO("__i8086__", "1");
            DEFINE_MACRO("__i8086", "1");
            DEFINE_MACRO("__8086__", "1");
            DEFINE_MACRO("__MSDOS__", "1");
            DEFINE_MACRO("__DOS__", "1");
        }
        DEFINE_MACRO("__SIZEOF_INT__", "2");
        DEFINE_MACRO("__SIZEOF_LONG__", "4");
        DEFINE_MACRO("__SIZEOF_LONG_LONG__", "8");
        DEFINE_MACRO("__SIZEOF_POINTER__", "2");
        DEFINE_MACRO("__SIZEOF_SIZE_T__", "2");
        DEFINE_MACRO("__SIZEOF_PTRDIFF_T__", "2");
        DEFINE_MACRO("__SIZEOF_SHORT__", "2");
        DEFINE_MACRO("__SIZEOF_FLOAT__", "4");
        DEFINE_MACRO("__SIZEOF_DOUBLE__", "8");
        DEFINE_MACRO("__SIZEOF_LONG_DOUBLE__", "8");
        DEFINE_MACRO("__SIZEOF_WCHAR_T__", "2");
    } else if (g_cf.target_arch == ARCH_6809) {
        /* Motorola 6809 / Vectrex: 16-bit machine, 16-bit pointers, ILP16.
         * The frontend keeps its 32-bit `int` type, exactly as on the
         * PDP-11 and 8086; arithmetic is carried in the 16-bit D register. */
        DEFINE_MACRO("__6809__", "1");
        DEFINE_MACRO("__6809", "1");
        DEFINE_MACRO("__VECTREX__", "1");
        DEFINE_MACRO("__SIZEOF_INT__", "4");
        DEFINE_MACRO("__SIZEOF_LONG__", "4");
        DEFINE_MACRO("__SIZEOF_LONG_LONG__", "8");
        DEFINE_MACRO("__SIZEOF_POINTER__", "2");
        DEFINE_MACRO("__SIZEOF_SIZE_T__", "2");
        DEFINE_MACRO("__SIZEOF_PTRDIFF_T__", "2");
        DEFINE_MACRO("__SIZEOF_SHORT__", "2");
        DEFINE_MACRO("__SIZEOF_FLOAT__", "4");
        DEFINE_MACRO("__SIZEOF_DOUBLE__", "8");
        DEFINE_MACRO("__SIZEOF_LONG_DOUBLE__", "8");
        DEFINE_MACRO("__SIZEOF_WCHAR_T__", "2");
    } else if (g_cf.target_arch == ARCH_PDP11) {
        /* Digital PDP-11: word-addressed 16-bit pointers, ILP16.  `int` stays
         * the frontend's 32-bit type but arithmetic is carried in 16-bit
         * registers, exactly as on the 8086. */
        DEFINE_MACRO("__pdp11__", "1");
        DEFINE_MACRO("__pdp11", "1");
        DEFINE_MACRO("__SIZEOF_INT__", "4");
        DEFINE_MACRO("__SIZEOF_LONG__", "4");
        DEFINE_MACRO("__SIZEOF_LONG_LONG__", "8");
        DEFINE_MACRO("__SIZEOF_POINTER__", "2");
        DEFINE_MACRO("__SIZEOF_SIZE_T__", "2");
        DEFINE_MACRO("__SIZEOF_PTRDIFF_T__", "2");
        DEFINE_MACRO("__SIZEOF_SHORT__", "2");
        DEFINE_MACRO("__SIZEOF_FLOAT__", "4");
        DEFINE_MACRO("__SIZEOF_DOUBLE__", "8");
        DEFINE_MACRO("__SIZEOF_LONG_DOUBLE__", "8");
        DEFINE_MACRO("__SIZEOF_WCHAR_T__", "2");
    } else {
        DEFINE_MACRO("__x86_64__", "1");
    }

    /* Hosted compilations (including a Windows-hosted compiler targeting
     * Linux for the kernel build) identify the target OS to the preprocessor.
     * lib_mode strips CLI_HOSTED* from cli_flags but still needs these for
     * sources guarded by __linux__/__APPLE__. */
    if ((g_cf.analysis_only || g_cf.lib_mode || (g_cf.cli_flags & CLI_HOSTED)) &&
        g_cf.target_arch == HOST_ARCH) {
        if (g_cf.target_os == CF_OS_LINUX) {
            DEFINE_MACRO("__linux__", "1");
        } else if (g_cf.target_os == CF_OS_DARWIN) {
            DEFINE_MACRO("__APPLE__", "1");
            DEFINE_MACRO("__MACH__", "1");
        }
    }
    if (use_cli_defines) {
        for (uint32_t i = 0; i < g_cf.cli_undef_count; i++)
            undef_macro(cf_str_cstr(g_cf.cli_undefs[i]));
        for (uint32_t i = 0; i < g_cf.cli_def_count; i++) {
            cf_pp_define_macro(cf_str_cstr(g_cf.cli_defs_name[i]),
                               cf_str_cstr(g_cf.cli_defs_val[i]), NULL, -1, false, true);
        }
    }

    if (g_cf.objc_mode && find_macro(CF_STR_LIT("__CF_OBJC_ARC__")) >= 0) {
        DEFINE_MACRO("__cf_feature_objc_arc", "1");
        DEFINE_MACRO("__cf_feature_objc_arc_weak", "1");
    }
    if (cf_safe_getenv("CF_JIT_TRACE")) fprintf(stderr, "[step] pp start\n");
    preprocess_text(src, 0, cf_str_cstr(g_cf.base_dir), true);
    if (cf_safe_getenv("CF_JIT_TRACE")) {
        fprintf(stderr, "[step] pp done, pp_len=%zu\n", s_pp_output.len);
    }
    pp_reserve(&s_pp_output, 1);
    s_pp_output.data[s_pp_output.len] = '\0';
    g_cf.pp_buf = s_pp_output.data;

    if (cf_safe_getenv("CF_DUMP_PP")) {   /* debugging aid: text exactly as tokenized */
        FILE *df = fopen("/tmp/pp.txt", "w");
        if (df) { fputs(g_cf.pp_buf, df); fclose(df); }
    }
}

bool cf_write_dependencies(FILE *out, const char *src, const char *path, const char *target) {
    if (target) {
        fputs(target, out);
    } else {
        const char *base = strrchr(path, '/');
        base = base ? base + 1 : path;
        const char *suffix = strrchr(base, '.');
        write_make_word(out, suffix ? cf_str_between(base, suffix) : cf_str_cstr(base), true);
        fputs(".o", out);
    }
    fputc(':', out);
    write_make_dependency(out, path);
    s_dependency_output = out;
    preprocess_source(src, true);
    s_dependency_output = NULL;
    fputc('\n', out);
    return fflush(out) == 0 && !ferror(out);
}

static LexerCursor tokenize_text(const char *base, const char *p, const char *end, LexerCursor cursor) {
    /* Assembly preprocessing (-E on .S): the token stream is discarded,
     * but GAS syntax must not die here -- `@progbits`, `$imm` and friends
     * tokenize as inert punctuation/identifiers instead. */
    bool asm_mode = find_macro(CF_STR_LIT("__ASSEMBLER__")) >= 0;
    /* `nl` counts newlines consumed from pp_buf; `line` is the ORIGINAL source
     * line the token sits on, recovered from the map the preprocessor built.
     * Without it every diagnostic in a file that uses #include is off by the
     * length of everything inlined before it. */
    uint32_t nl = cursor.nl, mi = cursor.map_index, line = cursor.line;
    size_t span_index = cursor.span_index;
    const char *next_span = span_index < s_vdecl_span_count ? base + s_vdecl_spans[span_index].offset : end;

    while (*p) {
        if (p >= next_span) {
            const VirtualDeclSpan *span = &s_vdecl_spans[span_index++];
            if (p == next_span) {
                emit_virtual_tokens(span, line);
                p += span->length;
                nl += span->block->lines;
                line = pp_source_line(nl, &mi);
            }
            next_span = span_index < s_vdecl_span_count ? base + s_vdecl_spans[span_index].offset : end;
            continue;
        }
        if (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\v' || *p == '\f') {
            p++;
            continue;
        }
        if (*p == '\n') {
            nl++;
            line = pp_source_line(nl, &mi);
            p++;
            continue;
        }

        /* Prefixed character and string literals */
        Encoding encoding;
        size_t prefix = encoding_prefix(p, &encoding);
        bool is_string = p[prefix] == '"';
        if (prefix && p[prefix] == '\'' && encoding != ENC_UTF8) {
            p += prefix;
            int64_t value = lex_wide_character(&p, line, encoding);
            emit_tok(TOK_CHAR, (uint16_t)(encoding_base(encoding) + 1), line, value);
            continue;
        }

        /* Identifiers & Keywords */
        if (!is_string && (is_ident_start(*p) || (asm_mode && *p == '$'))) {
            const char *st = p;
            while (is_ident_char(*p)) p++;
            size_t len = (size_t)(p - st);
            if (len > UINT16_MAX) cf_die((int)line, "identifier exceeds %u bytes", (unsigned)UINT16_MAX);
            /* C99 predefined identifiers.  __FILE__ is only ever used in
             * diagnostics here, so a single '?' keeps it usable without
             * threading a file name through the preprocessor. */
            if (CF_STR_EQ_LIT(st, len, "__FILE__")) {
                uint32_t off = cf_c_store_text("?", 2);
                emit_tok(TOK_STR, 1, line, (int64_t)off);
                continue;
            }
            if (CF_STR_EQ_LIT(st, len, "__LINE__")) {
                emit_tok(TOK_INT, 0, line, (int64_t)line);
                continue;
            }
            /* Build stamps: deterministic strings derived from
             * SOURCE_DATE_EPOCH (UTC) when set, else the epoch.  They are
             * ordinary string tokens; concat_string_tokens() later joins them
             * with adjacent literals. */
            if (len == 8 && (memcmp(st, "__DATE__", 8) == 0 || memcmp(st, "__TIME__", 8) == 0)) {
                static const char *const kmon[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                                   "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
                unsigned long long epoch = 0;
                const char *sde = getenv("SOURCE_DATE_EPOCH");
                if (sde && *sde) {
                    unsigned long long v = 0;
                    int ok = 1;
                    for (const char *q = sde; *q; q++) {
                        if (*q < '0' || *q > '9') { ok = 0; break; }
                        v = v * 10 + (unsigned long long)(*q - '0');
                        if (v > 4102444800ULL) { ok = 0; break; }
                    }
                    if (ok) epoch = v;
                }
                time_t tt = (time_t)epoch;
                struct tm tmv;
                memset(&tmv, 0, sizeof(tmv));
#ifdef _WIN32
                gmtime_s(&tmv, &tt);
#else
                gmtime_r(&tt, &tmv);
#endif
                char buf[16];
                if (st[2] == 'D') {
                    snprintf(buf, sizeof(buf), "%s %02d %d",
                             kmon[tmv.tm_mon % 12], tmv.tm_mday, tmv.tm_year + 1900);
                    uint32_t off = cf_c_store_text(buf, strlen(buf) + 1);
                    emit_tok(TOK_STR, 11, line, (int64_t)off);
                } else {
                    snprintf(buf, sizeof(buf), "%02d:%02d:%02d",
                             tmv.tm_hour, tmv.tm_min, tmv.tm_sec);
                    uint32_t off = cf_c_store_text(buf, strlen(buf) + 1);
                    emit_tok(TOK_STR, 8, line, (int64_t)off);
                }
                continue;
            }
            if (CF_STR_EQ_LIT(st, len, "__VERSION__")) {
                uint32_t off = cf_c_store_text("CFabric C99", 12);
                emit_tok(TOK_STR, 11, line, (int64_t)off);
                continue;
            }
            CfStr name = cf_str(st, len);
            if (cf_str_eq(name, CF_STR_LIT("__cf_float_infinity")) ||
                cf_str_eq(name, CF_STR_LIT("__cf_float_nan"))) {
                int64_t bits = cf_str_eq(name, CF_STR_LIT("__cf_float_nan"))
                             ? INT64_C(0x7ff8000000000000) : INT64_C(0x7ff0000000000000);
                emit_tok(TOK_FLOAT, 1, line, bits);
                continue;
            }
            uint16_t kw = lookup_keyword(st, len);
            emit_tok(kw, (uint16_t)len, line, (int64_t)(st - base));
            continue;
        }

        /* Numeric literals (int or float) */
        if (isdigit((unsigned char)*p) || (*p == '.' && isdigit((unsigned char)p[1]))) {
            const char *st = p;
            bool is_float = false;
            bool hex = p[0] == '0' && (p[1] == 'x' || p[1] == 'X');
            if (p[0] == '0' && (p[1] == 'b' || p[1] == 'B')) {
                p += 2;
                while (*p == '0' || *p == '1' || *p == '\'') p++;
            } else {
                if (hex) p += 2;
                while ((hex ? isxdigit((unsigned char)*p) : isdigit((unsigned char)*p)) || *p == '\'') p++;
                if (*p == '.') {
                    is_float = true;
                    p++;
                    while ((hex ? isxdigit((unsigned char)*p) : isdigit((unsigned char)*p)) || *p == '\'') p++;
                }
                if (hex ? (*p == 'p' || *p == 'P') : (*p == 'e' || *p == 'E')) {
                    is_float = true;
                    p++;
                    if (*p == '+' || *p == '-') p++;
                    if (!isdigit((unsigned char)*p)) cf_die((int)line, "expected digits in floating exponent");
                    while (isdigit((unsigned char)*p) || *p == '\'') p++;
                } else if (hex && is_float) {
                    cf_die((int)line, "hexadecimal floating literal requires a binary exponent");
                }
            }
            char num_buf[128];
            const char *num_st = st;
            if (memchr(st, '\'', (size_t)(p - st))) {
                size_t ni = 0;
                for (const char *q = st; q < p && ni + 1 < sizeof(num_buf); q++) {
                    if (*q != '\'') num_buf[ni++] = *q;
                }
                num_buf[ni] = '\0';
                num_st = num_buf;
            }
            if (is_float) {
                /* The f/l and i/j suffixes may appear in either order:
                 * `1.0fi` and `1.0if` are both accepted by GCC. */
                bool imaginary = false, suffix_f = false, suffix_l = false;
                for (;;) {
                    if (!imaginary && (*p == 'i' || *p == 'j' || *p == 'I' || *p == 'J')) {
                        imaginary = true; p++; continue;
                    }
                    if (!suffix_f && !suffix_l && (*p == 'f' || *p == 'F')) { suffix_f = true; p++; continue; }
                    if (!suffix_f && !suffix_l && (*p == 'l' || *p == 'L')) { suffix_l = true; p++; continue; }
                    break;
                }
                if (suffix_l && cf_uses_quad()) {
                    unsigned char bits[16];
                    cf_pack_extended(bits, strtold(num_st, NULL));
                    uint32_t offset = cf_store_literal(bits, sizeof(bits));
                    emit_tok(imaginary ? TOK_IMAG : TOK_FLOAT, TOKEN_FLOAT128, line, offset);
                    continue;
                }
                double dv = suffix_f ? (double)strtof(num_st, NULL) : strtod(num_st, NULL);
                uint16_t kind = suffix_f ? 1
                              : (suffix_l && cf_long_double_unsupported()) ? TOKEN_FLOAT_LONG_DOUBLE : 0;
                int64_t bits = 0;
                memcpy(&bits, &dv, sizeof(double));
                emit_tok(imaginary ? TOK_IMAG : TOK_FLOAT, kind, line, bits);
            } else {
                uint64_t uv = 0;
                if (st[0] == '0' && (st[1] == 'b' || st[1] == 'B')) {
                    for (const char *q = st + 2; q < p; q++) {
                        if (*q == '\'') continue;
                        uv = (uv << 1) | (uint64_t)(*q - '0');
                    }
                } else {
                    uv = strtoull(num_st, NULL, 0);
                }
#if CF_FRONTEND_CHECKED_C
                const char *suffix = p;
#endif
                uint16_t sfx = 0;
                int lcount = 0;
                if (hex || (st[0] == '0' && p - st > 1)) sfx |= 4; /* hex/octal/binary */
                while (*p == 'u' || *p == 'U' || *p == 'l' || *p == 'L') {
                    if (*p == 'u' || *p == 'U') sfx |= 1;
                    if (*p == 'l' || *p == 'L') { lcount++; sfx |= 2; }
                    p++;
                }
                if (lcount >= 2) sfx |= 8;   /* long long (distinct from long on ILP32) */
#if CF_FRONTEND_CHECKED_C
                if (g_cf.cli_flags & CLI_CHECKED) check_integer_literal(st, suffix, p, uv, line);
#endif
                if (*p == 'i' || *p == 'j' || *p == 'I' || *p == 'J') {
                    /* GNU integer imaginary constant.  Integer complex is not
                     * modeled yet, so this is carried as _Complex double. */
                    double dv = (double)uv;
                    int64_t bits = 0;
                    memcpy(&bits, &dv, sizeof(double));
                    p++;
                    emit_tok(TOK_IMAG, 0, line, bits);
                    continue;
                }
                emit_tok(TOK_INT, sfx, line, (int64_t)uv);
            }
            continue;
        }

        /* Character literal */
        if (*p == '\'') {
            p++;
            uint64_t val = 0;
            int chars = 0;
            while (*p && *p != '\'') {
                val = (val << 8) | (uint64_t)(uint8_t)narrow_character(&p, line);
                chars++;
            }
            if (*p != '\'') {
                cf_die((int)line, "unterminated character literal");
            }
            p++;
            if (chars == 1 && !cf_char_is_unsigned()) val = (uint64_t)(int64_t)(signed char)val;
            emit_tok(TOK_CHAR, 1, line, (int64_t)val);
            continue;
        }

        /* String literal (automatically concatenates adjacent "..." "...") */
        if (is_string) {
            Encoding sequence = string_sequence_encoding(p, line);
            if (sequence != ENC_NONE && sequence != ENC_UTF8) {
                p = lex_wide_strings(p, &line, sequence);
                continue;
            }
            p += prefix;
            uint32_t off = g_cf.str_used;
            uint32_t lit_len = 0;
            while (*p == '"') {
                p++;
                for (;;) {
                    /* Copy an ordinary run in one go: strcspn skips to the next
                     * quote, backslash or raw newline, so a literal costs one
                     * cf_store_literal per run instead of one per byte. */
                    size_t run = strcspn(p, "\"\\\n");
                    if (run) {
                        if (sequence == ENC_UTF8) cf_store_literal(p, run);
                        else cf_c_store_text(p, run);
                        lit_len += (uint32_t)run;
                        p += run;
                    }
                    if (*p != '\\' && *p != '\n') break;  /* '"' or NUL */
                    if (*p == '\n') { line++; p++; continue; }
                    /* A backslash-newline inside a literal is line splicing
                     * (C99 5.1.1.2): it contributes no character. */
                    if (p[1] == '\n') { p += 2; line++; continue; }
                    char bytes[4];
                    p++;
                    bool raw = sequence == ENC_UTF8 || numeric_escape(*p);
                    size_t len = string_escape(&p, line, bytes);
                    if (raw) cf_store_literal(bytes, len);
                    else cf_c_store_text(bytes, len);
                    lit_len += (uint32_t)len;
                }
                if (*p != '"') {
                    cf_die((int)line, "unterminated string literal");
                }
                p++;
                /* Skip whitespace to check for adjacent string literal */
                const char *look = p;
                uint32_t look_line = line;
                while (*look == ' ' || *look == '\t' || *look == '\r' || *look == '\n') {
                    if (*look == '\n') look_line++;
                    look++;
                }
                if (string_literal_starts(look)) {
                    Encoding piece;
                    p = look + encoding_prefix(look, &piece);
                    line = look_line;
                }
            }
            if (lit_len > CF_TOKEN_MAX_LEN) cf_die((int)line, "string literal exceeds %u bytes", CF_TOKEN_MAX_LEN);
            /* Identical literals share one pool slot (and one runtime address,
             * which C permits).  The duplicate bytes are the tail of the pool,
             * so rolling str_used back is safe: nothing refers to them yet. */
            uint32_t hash = cf_str_hash(cf_str(g_cf.str_pool + off, lit_len));
            uint32_t slot = hash & (LITERAL_DEDUP_SLOTS - 1u);
            uint32_t use = off;
            if (lit_len && s_literal_dedup[slot].hash == hash &&
                s_literal_dedup[slot].len == lit_len &&
                memcmp(g_cf.str_pool + s_literal_dedup[slot].off,
                       g_cf.str_pool + off, lit_len) == 0) {
                g_cf.str_used = off;
                use = s_literal_dedup[slot].off;
            } else {
                s_literal_dedup[slot].off = off;
                s_literal_dedup[slot].hash = hash;
                s_literal_dedup[slot].len = lit_len;
                cf_store_literal("", 1);   /* keep the pool NUL-terminated */
            }
            emit_tok(TOK_STR, lit_len, line, (int64_t)use);
            continue;
        }

        /* 3-char operators */
        if (p[0] == '.' && p[1] == '.' && p[2] == '.') { emit_tok(TOK_ELLIPSIS, 3, line, 0); p += 3; continue; }
        if (p[0] == '<' && p[1] == '<' && p[2] == '=') { emit_tok(TOK_LSHIFTEQ, 3, line, 0); p += 3; continue; }
        if (p[0] == '>' && p[1] == '>' && p[2] == '=') { emit_tok(TOK_RSHIFTEQ, 3, line, 0); p += 3; continue; }

        /* 2-char operators */
        if (p[0] == '-' && p[1] == '>') { emit_tok(TOK_ARROW,     2, line, 0); p += 2; continue; }
        if (p[0] == '+' && p[1] == '+') { emit_tok(TOK_INC,       2, line, 0); p += 2; continue; }
        if (p[0] == '-' && p[1] == '-') { emit_tok(TOK_DEC,       2, line, 0); p += 2; continue; }
        if (p[0] == '<' && p[1] == '<') { emit_tok(TOK_LSHIFT,    2, line, 0); p += 2; continue; }
        if (p[0] == '>' && p[1] == '>') { emit_tok(TOK_RSHIFT,    2, line, 0); p += 2; continue; }
        if (p[0] == '<' && p[1] == '=') { emit_tok(TOK_LE,        2, line, 0); p += 2; continue; }
        if (p[0] == '>' && p[1] == '=') { emit_tok(TOK_GE,        2, line, 0); p += 2; continue; }
        if (p[0] == '=' && p[1] == '=') { emit_tok(TOK_EQ,        2, line, 0); p += 2; continue; }
        if (p[0] == '!' && p[1] == '=') { emit_tok(TOK_NE,        2, line, 0); p += 2; continue; }
        if (p[0] == '&' && p[1] == '&') { emit_tok(TOK_LAND,      2, line, 0); p += 2; continue; }
        if (p[0] == '|' && p[1] == '|') { emit_tok(TOK_LOR,       2, line, 0); p += 2; continue; }
        if (p[0] == '+' && p[1] == '=') { emit_tok(TOK_PLUSEQ,    2, line, 0); p += 2; continue; }
        if (p[0] == '-' && p[1] == '=') { emit_tok(TOK_MINUSEQ,   2, line, 0); p += 2; continue; }
        if (p[0] == '*' && p[1] == '=') { emit_tok(TOK_STAREQ,    2, line, 0); p += 2; continue; }
        if (p[0] == '/' && p[1] == '=') { emit_tok(TOK_SLASHEQ,   2, line, 0); p += 2; continue; }
        if (p[0] == '%' && p[1] == '=') { emit_tok(TOK_PERCENTEQ, 2, line, 0); p += 2; continue; }
        if (p[0] == '&' && p[1] == '=') { emit_tok(TOK_AMPEQ,     2, line, 0); p += 2; continue; }
        if (p[0] == '|' && p[1] == '=') { emit_tok(TOK_PIPEEQ,    2, line, 0); p += 2; continue; }
        if (p[0] == '^' && p[1] == '=') { emit_tok(TOK_CARETEQ,   2, line, 0); p += 2; continue; }

        /* 1-char punctuation & operators */
        char c = *p++;
        switch (c) {
        case '(': emit_tok(TOK_LPAREN,  1, line, 0); break;
        case ')': emit_tok(TOK_RPAREN,  1, line, 0); break;
        case '{': emit_tok(TOK_LBRACE,  1, line, 0); break;
        case '}': emit_tok(TOK_RBRACE,  1, line, 0); break;
        case '@':
            if (!g_cf.objc_mode && !asm_mode) cf_die((int)line, "unexpected character '@'");
            emit_tok(TOK_OBJC_AT, 1, line, 0);
            break;
        case '`':
            if (!asm_mode) cf_die((int)line, "unexpected character '`'");
            emit_tok(TOK_CARET, 1, line, 0);
            break;
        case '\\':
            if (!asm_mode) cf_die((int)line, "unexpected character '\\'");
            emit_tok(TOK_CARET, 1, line, 0);
            break;
        case '[': emit_tok(TOK_LBRACK,  1, line, 0); break;
        case ']': emit_tok(TOK_RBRACK,  1, line, 0); break;
        case ';': emit_tok(TOK_SEMI,    1, line, 0); break;
        case ',': emit_tok(TOK_COMMA,   1, line, 0); break;
        case '.': emit_tok(TOK_DOT,     1, line, 0); break;
        case ':': emit_tok(TOK_COLON,   1, line, 0); break;
        case '?': emit_tok(TOK_QUEST,   1, line, 0); break;
        case '+': emit_tok(TOK_PLUS,    1, line, 0); break;
        case '-': emit_tok(TOK_MINUS,   1, line, 0); break;
        case '*': emit_tok(TOK_STAR,    1, line, 0); break;
        case '/': emit_tok(TOK_SLASH,   1, line, 0); break;
        case '%': emit_tok(TOK_PERCENT, 1, line, 0); break;
        case '&': emit_tok(TOK_AMP,     1, line, 0); break;
        case '|': emit_tok(TOK_PIPE,    1, line, 0); break;
        case '^': emit_tok(TOK_CARET,   1, line, 0); break;
        case '~': emit_tok(TOK_TILDE,   1, line, 0); break;
        case '!': emit_tok(TOK_BANG,    1, line, 0); break;
        case '=': emit_tok(TOK_ASSIGN,  1, line, 0); break;
        case '<': emit_tok(TOK_LT,      1, line, 0); break;
        case '>': emit_tok(TOK_GT,      1, line, 0); break;
        default:
            cf_die((int)line, "unexpected character '%c' (0x%02x)", c, (unsigned char)c);
        }
    }

    return (LexerCursor){nl, mi, line, span_index};
}

#ifdef CF_LEX_PREFIX
#include "c_lexer_prefix.inc"
#endif

/* Translation phase 6: adjacent ordinary string literal tokens concatenate,
 * however they were produced.  Runs of plain "..." already merge while
 * lexing, but predefined identifiers (__DATE__, __FILE__, ...) and macro
 * expansions arrive as separate TOK_STR tokens, so `"built " __DATE__` used
 * to be a syntax error. */
/* Inline assembly template, constraint and clobber strings live in the
 * string pool because the lexer stores every string literal there, but only
 * the encoded instruction bytes are ever emitted.  Move them to the
 * non-emitted metadata pool (TOK_META_STR) and compact the emitted string
 * pool, so .rodata holds only runtime string literals. */
static uint32_t s_meta_cap;

static uint32_t meta_str_store(const char *src, uint32_t len) {
    uint32_t need = g_cf.meta_used + len + 1u;
    if (!g_cf.meta_pool) s_meta_cap = 0;
    if (need > s_meta_cap) {
        uint32_t nc = s_meta_cap ? s_meta_cap * 2u : 1024u;
        while (nc < need) nc *= 2u;
        char *np = realloc(g_cf.meta_pool, nc);
        if (!np) cf_die(0, "out of memory for asm metadata");
        g_cf.meta_pool = np;
        s_meta_cap = nc;
    }
    uint32_t off = g_cf.meta_used;
    memcpy(g_cf.meta_pool + off, src, len);
    g_cf.meta_pool[off + len] = '\0';
    g_cf.meta_used = need;
    return off;
}

static bool lex_tok_named(const Token *t, const char *name) {
    return t->kind == TOK_IDENT && t->len == strlen(name) &&
           memcmp(g_cf.pp_buf + t->val, name, t->len) == 0;
}

static bool lex_tok_is_asm(const Token *t) {
    return lex_tok_named(t, "asm") || lex_tok_named(t, "__asm") ||
           lex_tok_named(t, "__asm__");
}

typedef struct { uint32_t old_off, len, new_off; } LexPoolSpan;

static int lex_pool_span_cmp(const void *a, const void *b) {
    const LexPoolSpan *x = a, *y = b;
    if (x->old_off != y->old_off) return x->old_off < y->old_off ? -1 : 1;
    if (x->len != y->len) return x->len < y->len ? -1 : 1;
    return 0;
}

static void prune_asm_strings(void) {
    uint32_t count = g_cf.tok_count;
    if (!count || !g_cf.str_used) return;
    uint8_t *drop = calloc(count, 1);
    if (!drop) return;
    uint32_t ndropped = 0;
    for (uint32_t i = 0; i < count; i++) {
        Token *t = &g_cf.tokens[i];
        if (!lex_tok_is_asm(t)) continue;
        /* `register ... asm("reg")` and symbol asm labels follow an
         * identifier; only asm statements start with the keyword. */
        if (i > 0 && g_cf.tokens[i - 1].kind == TOK_IDENT) continue;
        uint32_t q = i + 1;
        while (q < count) {
            Token *mt = &g_cf.tokens[q];
            if (mt->kind == TOK_KW_VOLATILE || mt->kind == TOK_KW_GOTO ||
                mt->kind == TOK_KW_INLINE) { q++; continue; }
            if (lex_tok_named(mt, "volatile") || lex_tok_named(mt, "__volatile__") ||
                lex_tok_named(mt, "__volatile") || lex_tok_named(mt, "goto") ||
                lex_tok_named(mt, "inline") || lex_tok_named(mt, "__inline__") ||
                lex_tok_named(mt, "__inline")) { q++; continue; }
            break;
        }
        if (q >= count || g_cf.tokens[q].kind != TOK_LPAREN) continue;
        q++;
        /* template string(s) */
        while (q < count && g_cf.tokens[q].kind == TOK_STR) {
            drop[q] = 1;
            ndropped++;
            q++;
        }
        int colons = 0;
        while (q < count && g_cf.tokens[q].kind == TOK_COLON) {
            colons++;
            q++;
            if (colons <= 2) {
                /* output / input operand list: [[name]] "constraint" (expr) */
                for (;;) {
                    if (q < count && g_cf.tokens[q].kind == TOK_LBRACK) {
                        while (q < count && g_cf.tokens[q].kind != TOK_RBRACK) q++;
                        if (q < count) q++;
                        continue;
                    }
                    if (q >= count || g_cf.tokens[q].kind != TOK_STR) break;
                    drop[q] = 1;
                    ndropped++;
                    q++;
                    if (q >= count || g_cf.tokens[q].kind != TOK_LPAREN) break;
                    int depth = 0;
                    while (q < count) {
                        uint16_t kk = g_cf.tokens[q].kind;
                        if (kk == TOK_LPAREN) depth++;
                        else if (kk == TOK_RPAREN) {
                            depth--;
                            if (depth == 0) { q++; break; }
                        }
                        q++;
                    }
                    if (q < count && g_cf.tokens[q].kind == TOK_COMMA) { q++; continue; }
                    break;
                }
            } else {
                /* clobber list */
                while (q < count && g_cf.tokens[q].kind == TOK_STR) {
                    drop[q] = 1;
                    ndropped++;
                    q++;
                    if (q < count && g_cf.tokens[q].kind == TOK_COMMA) q++;
                    else break;
                }
                break;
            }
        }
    }
    if (ndropped == 0) { free(drop); return; }
    /* Move the dropped asm metadata text to the non-emitted pool. */
    for (uint32_t i = 0; i < count; i++) {
        if (!drop[i]) continue;
        Token *t = &g_cf.tokens[i];
        uint32_t old = (uint32_t)t->val;
        if (old + t->len <= g_cf.str_used) {
            uint32_t moff = meta_str_store(g_cf.str_pool + old, t->len);
            t->kind = TOK_META_STR;
            t->val = (int64_t)moff;
        }
    }
    LexPoolSpan *spans = NULL;
    uint32_t nspans = 0, cap_spans = 0;
    for (uint32_t i = 0; i < count; i++) {
        Token *t = &g_cf.tokens[i];
        if (t->kind == TOK_STR) {
            if (nspans == cap_spans) {
                cap_spans = cap_spans ? cap_spans * 2 : 1024;
                spans = realloc(spans, (size_t)cap_spans * sizeof(*spans));
                if (!spans) { free(drop); return; }
            }
            spans[nspans++] = (LexPoolSpan){ (uint32_t)t->val, t->len ? (uint32_t)t->len : 1u, 0 };
        } else if (t->kind == TOK_WSTR) {
            uint32_t base = (uint32_t)((uint64_t)t->val >> 32);
            uint32_t usz = (base == TY_U16 || base == TY_I16) ? 2u : 4u;
            if (nspans == cap_spans) {
                cap_spans = cap_spans ? cap_spans * 2 : 1024;
                spans = realloc(spans, (size_t)cap_spans * sizeof(*spans));
                if (!spans) { free(drop); return; }
            }
            spans[nspans++] = (LexPoolSpan){ (uint32_t)t->val, (t->len + 1u) * usz, 0 };
        } else if ((t->kind == TOK_FLOAT || t->kind == TOK_IMAG) && t->len == TOKEN_FLOAT128) {
            if (nspans == cap_spans) {
                cap_spans = cap_spans ? cap_spans * 2 : 1024;
                spans = realloc(spans, (size_t)cap_spans * sizeof(*spans));
                if (!spans) { free(drop); return; }
            }
            spans[nspans++] = (LexPoolSpan){ (uint32_t)t->val, 16u, 0 };
        }
    }
    qsort(spans, nspans, sizeof(*spans), lex_pool_span_cmp);
    /* deduplicate identical spans */
    uint32_t uniq = 0;
    for (uint32_t i = 0; i < nspans; i++) {
        if (uniq && spans[uniq - 1].old_off == spans[i].old_off &&
            spans[uniq - 1].len == spans[i].len) continue;
        spans[uniq++] = spans[i];
    }
    nspans = uniq;
    unsigned char *newpool = calloc(1, (size_t)g_cf.str_used + nspans + 16);
    if (!newpool) { free(spans); free(drop); return; }
    uint32_t newlen = 0;
    int overflow = 0;
    for (uint32_t i = 0; i < nspans; i++) {
        uint32_t old = spans[i].old_off;
        uint32_t len = spans[i].len;
        if (old + len > g_cf.str_used) { spans[i].len = 0; spans[i].new_off = 0; continue; }
        uint32_t align = 1;
        if (old != 0)
            while (align < 16 && (old % (align * 2)) == 0) align *= 2;
        newlen = (newlen + align - 1) & ~(align - 1);
        if (newlen + len + 1 > g_cf.str_used + nspans + 16) { overflow = 1; break; }
        spans[i].new_off = newlen;
        memcpy(newpool + newlen, g_cf.str_pool + old, len);
        newlen += len;
        newpool[newlen++] = 0;
    }
    if (overflow || newlen > g_cf.str_used) {
        free(newpool);
        free(spans);
        free(drop);
        return;
    }
    for (uint32_t i = 0; i < count; i++) {
        Token *t = &g_cf.tokens[i];
        uint32_t old = 0;
        if (t->kind == TOK_STR) old = (uint32_t)t->val;
        else if (t->kind == TOK_WSTR) old = (uint32_t)t->val;
        else if ((t->kind == TOK_FLOAT || t->kind == TOK_IMAG) && t->len == TOKEN_FLOAT128)
            old = (uint32_t)t->val;
        else continue;
        uint32_t lo = 0, hi = nspans;
        while (lo < hi) {
            uint32_t mid = lo + (hi - lo) / 2;
            if (spans[mid].old_off < old) lo = mid + 1;
            else hi = mid;
        }
        while (lo < nspans && spans[lo].old_off == old && spans[lo].len == 0) lo++;
        if (lo >= nspans || spans[lo].old_off != old) continue;
        if (t->kind == TOK_STR || t->kind == TOK_FLOAT || t->kind == TOK_IMAG) {
            t->val = (int64_t)spans[lo].new_off;
        } else if (t->kind == TOK_WSTR) {
            t->val = (int64_t)((((uint64_t)t->val) & 0xffffffff00000000ULL) |
                                (uint64_t)spans[lo].new_off);
        }
    }
    memcpy(g_cf.str_pool, newpool, newlen);
    g_cf.str_used = newlen;
    memset(s_literal_dedup, 0, sizeof(s_literal_dedup));
    free(newpool);
    free(spans);
    free(drop);
}

static void concat_string_tokens(void) {
    uint32_t out = 0;
    for (uint32_t i = 0; i < g_cf.tok_count; ) {
        if (g_cf.tokens[i].kind != TOK_STR) {
            g_cf.tokens[out++] = g_cf.tokens[i++];
            continue;
        }
        uint32_t j = i, total = 0;
        while (j < g_cf.tok_count && g_cf.tokens[j].kind == TOK_STR) {
            total += g_cf.tokens[j].len;
            j++;
        }
        if (j == i + 1) {   /* nothing to join */
            g_cf.tokens[out++] = g_cf.tokens[i];
            i = j;
            continue;
        }
        if (CF_DEBUG) cf_debug_join_tokens(out, out + j - i);
        if (total > CF_TOKEN_MAX_LEN)
            cf_die((int)g_cf.tokens[i].line, "string literal exceeds %u bytes", CF_TOKEN_MAX_LEN);
        /* Reserve the whole joined literal first: the reservation may move the
         * pool, and the source pieces are addressed by offset, not pointer. */
        uint32_t off = cf_reserve_literal(total + 1u);
        uint32_t at = off;
        for (uint32_t k = i; k < j; k++) {
            uint32_t at_src = (uint32_t)g_cf.tokens[k].val;
            memcpy(g_cf.str_pool + at, g_cf.str_pool + at_src, g_cf.tokens[k].len);
            at += g_cf.tokens[k].len;
        }
        g_cf.str_pool[at] = '\0';
        g_cf.tokens[out] = g_cf.tokens[i];
        g_cf.tokens[out].len = total;
        g_cf.tokens[out].val = (int64_t)off;
        out++;
        i = j;
    }
    g_cf.tok_count = out;
}

#include "frontend/objc/classes.inc"
#include "frontend/objc/enumeration.inc"
#include "frontend/objc/captures.inc"
#include "frontend/objc/types.inc"
#include "frontend/objc/arc.inc"
#include "frontend/objc/blocks.inc"

void cf_lex_and_preprocess(const char *src, bool use_cli_defines) {
    g_cf.dos_vga13 = false;
    g_cf.dos_preload[0] = 0;
    if (g_cf.cli_flags & CLI_VERILOG) cf_hls_pragma_take(UINT32_MAX, CF_HLS_PRAGMA_NONE, NULL);
    if (CF_DEBUG) CF_DEBUG->mark_count = CF_DEBUG->next_mark = 0;
    int64_t lex_t0 = cf_safe_getenv("CF_LEX_TRACE") ? cf_now_ns() : 0;
    preprocess_source(src, use_cli_defines);
    int64_t lex_t1 = lex_t0 ? cf_now_ns() : 0;
    if (CF_DEBUG) cf_debug_token(0);
#ifdef CF_EMBED
    uint32_t first_map_index = 0;
    (void)pp_source_line(0, &first_map_index);
#endif
    const char *base = g_cf.pp_buf;
    size_t start = 0;
    LexerCursor cursor = {.line = s_line_map_n ? (uint32_t)s_line_map[0].delta : 1u};
    if (g_cf.batch_child) {
        start = g_cf.batch_pp_start;
        cursor.nl = g_cf.batch_pp_lines;
        cursor.map_index = g_cf.batch_map_start;
        cursor.line = g_cf.batch_line_start;
        cursor.span_index = g_cf.batch_span_start;
    }
#ifdef CF_LEX_PREFIX
    s_lex_prefix_target = 0;
    start = join_lex_prefix(&cursor);
#endif
    if (!start) {
        /* Bound the initial estimate for sparse input. Dense input can grow. */
        size_t estimated_tokens = s_pp_output.len / 2;
        if (estimated_tokens > TOKEN_RESERVE_LIMIT) estimated_tokens = TOKEN_RESERVE_LIMIT;
        if (estimated_tokens >= TOKEN_INITIAL_CAPACITY && estimated_tokens > s_token_capacity)
            try_reserve_tokens(estimated_tokens);
    }
    if (g_cf.pp_only_no_tokens) {
        /* --preprocess-only consumes pp_buf text only; tokenizing (and
         * validating) it is wasted work that also dies on GAS syntax in
         * .S inputs and overflows on very large preprocessed outputs. */
        g_cf.tok_count = 0;
        emit_tok(TOK_EOF, 0, cursor.line, 0);
        return;
    }
    cursor = tokenize_text(base, base + start, base + s_pp_output.len, cursor);
    concat_string_tokens();
    prune_asm_strings();
    if (g_cf.objc_mode) {
        objc_prepare_types();
        if (find_macro(CF_STR_LIT("__CF_OBJC_ARC__")) >= 0) objc_expand_arc();
        objc_expand_classes();
        objc_expand_enumeration();
        objc_expand_captures();
        objc_lift_blocks();
    }
    if (lex_t0)
        fprintf(stderr, "[lex] preprocess %.2f tokenize %.2f ms (pp %zu bytes, %u tokens)\n",
                (double)(lex_t1 - lex_t0) / 1e6, (double)(cf_now_ns() - lex_t1) / 1e6,
                s_pp_output.len, g_cf.tok_count);
    /* Errors found at the end of input belong to the last token's line, not
     * to the one after the final newline. */
    uint32_t eof_line = g_cf.tok_count ? g_cf.tokens[g_cf.tok_count - 1].line : cursor.line;
#ifdef CF_EMBED
    cf_embed_note_eof_file();
#endif
    emit_tok(TOK_EOF, 0, eof_line, 0);
    cf_unit_transition(CF_UNIT_LEXED);
#ifdef CF_EMBED
    cf_embed_lexed();
#endif
}

#ifdef CF_EMBED
/* Returns the heap memory the lexer keeps between translation units. */
void cf_embed_lexer_release(void) {
    pp_apply_static_policy();
    if (s_macros != s_static_macros) free(s_macros);
    s_macros = NULL;
    s_macro_capacity = 0;
    s_token_capacity = 0;   /* g_cf.tokens goes with the compiler state */
    while (s_macro_arg_blocks) release_macro_args();
    while (s_spare_macro_arg_blocks) {
        MacroArgBlock *block = s_spare_macro_arg_blocks;
        s_spare_macro_arg_blocks = block->next;
        free(block);
    }
}
#endif

#ifdef CF_EMBED
const CfScratch cf_scratch_c_lexer[] = {
    CF_SCRATCH_ENTRY(s_line_map),
    {NULL, 0}
};
#endif
