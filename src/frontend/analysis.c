#include "analysis.h"
#include "api_internal.h"
#include "cfabric_ir.h"
#include "policy.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
    size_t offset, length;
    unsigned file, line;
} SourceSpan;

struct CfAnalysis {
    SourceSpan *spans;
    size_t count, capacity;
    CfOccurrenceVisitor occurrence;
    void *user;
};

/* The preprocessor emits these in increasing byte-offset order. No source
 * strings are searched for names; macro-expanded or spliced lines are skipped. */
void cf_analysis_span(size_t offset, size_t length, unsigned file, unsigned line) {
    struct CfAnalysis *a = CF_DEBUG->analysis;
    if (!length || !a->occurrence) return;
    if (a->count == a->capacity) {
        size_t cap = a->capacity ? a->capacity * 2 : 128;
        SourceSpan *p = realloc(a->spans, cap * sizeof(*p));
        if (!p) cf_die(0, "cannot allocate analysis source map");
        a->spans = p;
        a->capacity = cap;
    }
    a->spans[a->count++] = (SourceSpan){offset, length, file, line};
}

/* LSP positions use UTF-16 code units, not byte offsets. */
static unsigned utf16_length(const char *p, size_t n) {
    unsigned length = 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)p[i];
        if ((c & 0xc0) != 0x80) length += c >= 0xf0 ? 2 : 1;
    }
    return length;
}

void cf_analysis_occurrence(unsigned core, unsigned token, bool definition) {
    struct CfAnalysis *a = CF_DEBUG->analysis;
    if (!a->occurrence || token >= g_cf.tok_count || core >= g_cf.core_count ||
        !g_cf.cores[core].is_defined) return;
    const Token *t = &g_cf.tokens[token];
    if (t->kind != TOK_IDENT || t->val < 0) return;
    size_t offset = (size_t)t->val;
    size_t lo = 0, hi = a->count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (a->spans[mid].offset <= offset) lo = mid + 1;
        else hi = mid;
    }
    if (!lo) return;
    const SourceSpan *s = &a->spans[lo - 1];
    size_t col = offset - s->offset;
    if (col >= s->length || t->len > s->length - col) return;
    const char *p = g_cf.pp_buf + s->offset;
    unsigned start = utf16_length(p, col), end = start + utf16_length(p + col, t->len);
    a->occurrence(core, g_cf.cores[core].name, CF_DEBUG->files[s->file - 1],
                  s->line, start, end, definition, a->user);
}

bool cf_analysis_supported(CfLanguage language) {
#ifdef CF_EMBED
    /* The embedded runtime has no analysis worker. */
    (void)language;
    return false;
#else
    return (language == CF_LANG_C && CF_FRONTEND_C) ||
           (language == CF_LANG_TS && CF_FRONTEND_TS);
#endif
}

int cf_analyze_source(CfLanguage language, const char *source, const char *path,
                      const char *root, CfDiagnosticHandler diagnostic, CfFunctionVisitor function,
                      CfOccurrenceVisitor occurrence, void *user) {
#ifdef CF_EMBED
    /* No analysis worker, no diagnostic driver and no debug line table to
     * attribute occurrences to; report the stage as unsupported. */
    (void)language; (void)source; (void)path; (void)root;
    (void)diagnostic; (void)function; (void)occurrence; (void)user;
    return -1;
#else
    if (!cf_analysis_supported(language)) return -1;
    g_cf.target_arch = HOST_ARCH;
    g_cf.target_os = HOST_OS;
    cf_link_result->handler = diagnostic;
    cf_link_result->user = user;
    cf_diagnostic_begin(CF_DIAG_COMPILE, path);
    g_cf.diagnostic_file = path;
    /* The worker must not inherit compiler tracing, tool or loading policy. */
    g_cf.safe_mode = true;
    cf_safe_add_root(root);
    cf_safe_add_input(path);
    (void)source;
    (void)function;
    (void)occurrence;
#if CF_FRONTEND_C
    if (language == CF_LANG_C) {
        g_cf.analysis_only = true;
        const char *slash = strrchr(path, '/');
        size_t length = slash ? (size_t)(slash - path) : 0;
        if (slash == path) length = 1;
        if (length >= sizeof(g_cf.base_dir)) cf_die(0, "source path too long");
        memcpy(g_cf.base_dir, path, length);
        g_cf.base_dir[length] = 0;
        /* Synthesis can need scratch data but never an executable JIT slab. */
        g_cf.data_arena = calloc(1, DATA_ARENA_SIZE);
        if (!g_cf.data_arena) cf_die(0, "cannot allocate analysis data arena");
        struct CfAnalysis analysis = {.occurrence = occurrence, .user = user};
        cf_debug_begin(path);
        CF_DEBUG->analysis = &analysis;
        int rc = cf_analyze_c(source);
        if (!rc && function) cf_analyze_c_functions(function, user);
        free(analysis.spans);
        cf_debug_end();
        free(g_cf.data_arena);
        g_cf.data_arena = NULL;
        return cf_diagnostic_finish(rc);
    }
#endif
#if CF_FRONTEND_TS
    if (language == CF_LANG_TS) ts_parse_file(source, path);
#endif
    return cf_diagnostic_finish(0);
#endif /* CF_EMBED */
}
