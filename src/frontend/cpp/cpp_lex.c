#define _GNU_SOURCE 1
/* C++ lexer: tokens over frame stack (macro expansions), #include skipping,
 * #define (object/function-like), and #if-family conditionals (enough for
 * __cplusplus / defined() guards). */
#include "cpp.h"
#include "cf_str.h"
#include "frontend/diag.h"
#include "cpp_prelude.h"

#include <stdarg.h>

#define CPP_MAX_FRAMES 32
#define CPP_MAX_MACROS 8192
#define CPP_MAX_PARAMS_MACRO 32
#define CPP_MAX_CONDS 32

typedef struct {
    char name[128];
    char *repl;
    char params[CPP_MAX_PARAMS_MACRO][128];
    int nparams;
    bool function_like;
    bool variadic;
} CppMacro;

typedef struct {
    const char *p;
    int line;
    char *owned;
    char macro_name[128];
    char dir[1024]; /* directory of the file this frame came from */
    bool bol;
} LexFrame;

typedef struct {
    bool parent_active;
    bool active;
    bool taken;
} LexCond;

static LexFrame lex_frames[CPP_MAX_FRAMES];
static int lex_nframes;
static CppMacro lex_macros[CPP_MAX_MACROS];
static int lex_nmacros;
static LexCond lex_conds[CPP_MAX_CONDS];
static int lex_nconds;

void cpp_die(int line, const char *fmt, ...) __attribute__((noreturn));
void cpp_die(int line, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    cf_micro_diag_v_error_at(line > 0 ? line : 1, 0, fmt, ap);
    va_end(ap);
}

static bool lex_active(void) {
    return lex_nconds == 0 || lex_conds[lex_nconds - 1].active;
}

static LexFrame *lex_top(void) {
    return &lex_frames[lex_nframes - 1];
}

static void lex_push_frame_dir(const char *text, char *owned, const char *macro_name,
                               int line, const char *dir) {
    if (lex_nframes >= CPP_MAX_FRAMES)
        cpp_die(line, "macro expansion too deep");
    LexFrame *f = &lex_frames[lex_nframes++];
    f->p = text;
    f->line = line;
    f->owned = owned;
    f->bol = false;
    snprintf(f->macro_name, sizeof(f->macro_name), "%s", macro_name ? macro_name : "");
    snprintf(f->dir, sizeof(f->dir), "%s", dir ? dir : "");
}

static void lex_push_frame(const char *text, char *owned, const char *macro_name, int line) {
    lex_push_frame_dir(text, owned, macro_name, line,
                       lex_nframes > 0 ? lex_frames[lex_nframes - 1].dir : "");
}

static void lex_path_dir(const char *path, char *out, size_t cap) {
    out[0] = '\0';
    if (!path) return;
    const char *slash = strrchr(path, '/');
    if (slash && slash != path)
        snprintf(out, cap, "%.*s", (int)(slash - path), path);
    else if (slash == path)
        snprintf(out, cap, "%s", "/");
}

static char *lex_read_file(const char *path) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return NULL;
    size_t cap = 65536, len = 0;
    char *buf = malloc(cap);
    for (;;) {
        if (len + 8192 > cap) { cap *= 2; buf = realloc(buf, cap); }
        size_t n = fread(buf + len, 1, 8192, fp);
        len += n;
        if (n < 8192) break;
    }
    fclose(fp);
    buf[len] = '\0';
    return buf;
}

static void lex_pop_frame(void) {
    LexFrame *f = &lex_frames[--lex_nframes];
    free(f->owned);
    f->owned = NULL;
}

static CppMacro *macro_find(const char *name) {
    for (int i = lex_nmacros - 1; i >= 0; i--)
        if (!strcmp(lex_macros[i].name, name)) return &lex_macros[i];
    return NULL;
}

static void macro_set(const char *name, const char *repl, int nparams,
                      char params[][128], bool function_like, bool variadic) {
    CppMacro *old = macro_find(name);
    if (old) {
        free(old->repl);
        old->repl = strdup(repl);
        old->nparams = nparams;
        old->function_like = function_like;
        old->variadic = variadic;
        if (nparams > 0 && params) memcpy(old->params, params, (size_t)nparams * sizeof(old->params[0]));
        return;
    }
    if (lex_nmacros >= CPP_MAX_MACROS) cpp_die(0, "too many macros");
    CppMacro *m = &lex_macros[lex_nmacros++];
    memset(m, 0, sizeof(*m));
    snprintf(m->name, sizeof(m->name), "%s", name);
    m->repl = strdup(repl);
    m->nparams = nparams;
    m->function_like = function_like;
    m->variadic = variadic;
    if (nparams > 0 && params) memcpy(m->params, params, (size_t)nparams * sizeof(m->params[0]));
}

static void macro_undef(const char *name) {
    for (int i = 0; i < lex_nmacros; i++) {
        if (!strcmp(lex_macros[i].name, name)) {
            free(lex_macros[i].repl);
            memmove(&lex_macros[i], &lex_macros[i + 1],
                    (size_t)(lex_nmacros - i - 1) * sizeof(lex_macros[0]));
            lex_nmacros--;
            return;
        }
    }
}

/* #pragma push_macro/pop_macro save stack */
typedef struct {
    char name[128];
    char *repl;
    char params[CPP_MAX_PARAMS_MACRO][128];
    int nparams;
    bool function_like;
    bool variadic;
    bool exists;
} MacroSave;
#define CPP_MAX_MACRO_SAVES 1024
static MacroSave macro_saves[CPP_MAX_MACRO_SAVES];
static int n_macro_saves;

static void macro_push_save(const char *name) {
    if (n_macro_saves >= CPP_MAX_MACRO_SAVES) cpp_die(0, "macro push stack too deep");
    MacroSave *s = &macro_saves[n_macro_saves++];
    memset(s, 0, sizeof(*s));
    snprintf(s->name, sizeof(s->name), "%s", name);
    CppMacro *m = macro_find(name);
    if (m) {
        s->exists = true;
        s->repl = strdup(m->repl ? m->repl : "");
        s->nparams = m->nparams;
        if (m->nparams > 0) memcpy(s->params, m->params, (size_t)m->nparams * sizeof(s->params[0]));
        s->function_like = m->function_like;
        s->variadic = m->variadic;
    }
}

static void macro_pop_save(const char *name, int line) {
    (void)line;
    for (int i = n_macro_saves - 1; i >= 0; i--) {
        if (strcmp(macro_saves[i].name, name)) continue;
        MacroSave s = macro_saves[i];
        memmove(&macro_saves[i], &macro_saves[i + 1],
                (size_t)(n_macro_saves - i - 1) * sizeof(macro_saves[0]));
        n_macro_saves--;
        macro_undef(name);
        if (s.exists) macro_set(name, s.repl, s.nparams, s.params, s.function_like, s.variadic);
        free(s.repl);
        return;
    }
    /* pop without a matching push: tolerated as a no-op */
}

static bool macro_is_expanding(const char *name) {
    for (int i = 0; i < lex_nframes; i++)
        if (!strcmp(lex_frames[i].macro_name, name)) return true;
    return false;
}

/* --- #if expression evaluation (small recursive descent over the text) --- */
typedef struct {
    const char *p;
} PpParser;

static void pp_skip(PpParser *pp) {
    while (isspace((unsigned char)*pp->p)) pp->p++;
}

static int64_t pp_eval(PpParser *pp);

static bool pp_ident(PpParser *pp, char *out, size_t cap) {
    pp_skip(pp);
    if (!isalpha((unsigned char)*pp->p) && *pp->p != '_') return false;
    size_t n = 0;
    while (isalnum((unsigned char)*pp->p) || *pp->p == '_') {
        if (n + 1 < cap) out[n++] = *pp->p;
        pp->p++;
    }
    out[n] = '\0';
    return true;
}

static int64_t pp_parse_primary(PpParser *pp) {
    pp_skip(pp);
    if (*pp->p == '(') {
        pp->p++;
        int64_t v = pp_eval(pp);
        pp_skip(pp);
        if (*pp->p == ')') pp->p++;
        return v;
    }
    if (*pp->p == '!') {
        pp->p++;
        return pp_parse_primary(pp) == 0;
    }
    if (*pp->p == '-' || *pp->p == '+') {
        char sign = *pp->p++;
        int64_t v = pp_parse_primary(pp);
        return sign == '-' ? -v : v;
    }
    if (*pp->p == '\'') { /* character literal: crude value */
        int64_t v = 0;
        pp->p++;
        if (*pp->p == '\\') pp->p++;
        if (*pp->p) v = (unsigned char)*pp->p++;
        while (*pp->p && *pp->p != '\'') pp->p++;
        if (*pp->p == '\'') pp->p++;
        return v;
    }
    if (isdigit((unsigned char)*pp->p)) {
        char *end = NULL;
        long long v = strtoll(pp->p, &end, 0);
        pp->p = end ? end : pp->p + 1;
        while (*pp->p == 'u' || *pp->p == 'U' || *pp->p == 'l' || *pp->p == 'L') pp->p++;
        return v;
    }
    char name[128];
    if (!pp_ident(pp, name, sizeof(name))) {
        if (*pp->p) pp->p++;
        return 0;
    }
    if (!strcmp(name, "defined")) {
        char arg[128] = "";
        pp_skip(pp);
        if (*pp->p == '(') {
            pp->p++;
            pp_ident(pp, arg, sizeof(arg));
            pp_skip(pp);
            if (*pp->p == ')') pp->p++;
        } else {
            pp_ident(pp, arg, sizeof(arg));
        }
        return macro_find(arg) != NULL;
    }
    if (CF_CSTR_PREFIX(name, "__has")) { /* __has_include / __has_include_next */
        char hdr[512] = "";
        bool quoted = false;
        pp_skip(pp);
        if (*pp->p == '(') {
            pp->p++;
            pp_skip(pp);
            quoted = (*pp->p == '"');
            if (*pp->p == '"' || *pp->p == '<') {
                char close_c = *pp->p == '"' ? '"' : '>';
                pp->p++;
                size_t hn = 0;
                while (*pp->p && *pp->p != close_c && *pp->p != '\n') {
                    if (hn + 1 < sizeof(hdr)) hdr[hn++] = *pp->p;
                    pp->p++;
                }
                hdr[hn] = '\0';
                if (*pp->p == close_c) pp->p++;
            }
            pp_skip(pp);
            if (*pp->p == ')') pp->p++;
        }
        if (!hdr[0]) return 0;
        if (!quoted) {
            for (int i = 0; cf_preludes[i].header; i++)
                if (!strcmp(hdr, cf_preludes[i].header)) return 1;
        }
        {
            char cand[1200];
            char *content = NULL;
            const char *dir = lex_nframes > 0 ? lex_frames[lex_nframes - 1].dir : "";
            if (hdr[0] == '/') snprintf(cand, sizeof(cand), "%s", hdr);
            else if (quoted && dir[0]) snprintf(cand, sizeof(cand), "%s/%s", dir, hdr);
            else snprintf(cand, sizeof(cand), "%s", hdr);
            content = lex_read_file(cand);
            if (content) { free(content); return 1; }
            if (hdr[0] != '/') {
                content = lex_read_file(hdr);
                if (content) { free(content); return 1; }
            }
            for (int di = 0; di < (int)g_cf.inc_dir_count; di++) {
                snprintf(cand, sizeof(cand), "%s/%s", g_cf.inc_dirs[di], hdr);
                content = lex_read_file(cand);
                if (content) { free(content); return 1; }
            }
            if (!quoted) {
                static const char *sysdirs[] = {
                    "/usr/include", "/usr/local/include",
                    "/usr/include/c++/11", "/usr/include/c++/12",
                    "/usr/include/c++/13", "/usr/include/c++/14",
                    "/usr/include/c++/15", "/usr/include/c++/16",
                    "/usr/include/c++/17", NULL
                };
                for (int di = 0; sysdirs[di]; di++) {
                    snprintf(cand, sizeof(cand), "%s/%s", sysdirs[di], hdr);
                    content = lex_read_file(cand);
                    if (content) { free(content); return 1; }
                }
            }
        }
        return 0;
    }
    CppMacro *m = macro_find(name);
    if (m && !m->function_like && m->repl) {
        PpParser sub = {m->repl};
        pp_skip(&sub);
        if (isdigit((unsigned char)*sub.p) || *sub.p == '-' || *sub.p == '(')
            return pp_eval(&sub);
    }
    return 0;
}

static int64_t pp_parse_and(PpParser *pp);
static int64_t pp_parse_rel(PpParser *pp, int64_t lhs) {
    for (;;) {
        pp_skip(pp);
        int op = 0;
        if (pp->p[0] == '<' && pp->p[1] == '=') { op = 1; pp->p += 2; }
        else if (pp->p[0] == '>' && pp->p[1] == '=') { op = 2; pp->p += 2; }
        else if (pp->p[0] == '<') { op = 3; pp->p++; }
        else if (pp->p[0] == '>') { op = 4; pp->p++; }
        else break;
        int64_t rhs = pp_parse_primary(pp);
        lhs = op == 1 ? lhs <= rhs : op == 2 ? lhs >= rhs : op == 3 ? lhs < rhs : lhs > rhs;
    }
    return lhs;
}

static int64_t pp_parse_arith(PpParser *pp) {
    int64_t lhs = pp_parse_primary(pp);
    for (;;) {
        pp_skip(pp);
        char c = *pp->p;
        /* AUDIT[RED] CPP-09 (verified): #if flattens +/-/*///% and &&/||/&/|/^ to equal precedence */
        if (c != '+' && c != '-' && c != '*' && c != '/' && c != '%') break;
        pp->p++;
        int64_t rhs = pp_parse_primary(pp);
        lhs = c == '+' ? lhs + rhs : c == '-' ? lhs - rhs : c == '*'
            ? lhs * rhs : c == '/' ? (rhs ? lhs / rhs : 0) : (rhs ? lhs % rhs : 0);
    }
    return lhs;
}

static int64_t pp_parse_and(PpParser *pp) {
    int64_t lhs = pp_parse_rel(pp, pp_parse_arith(pp));
    for (;;) {
        pp_skip(pp);
        if (pp->p[0] == '=' && pp->p[1] == '=') {
            pp->p += 2;
            lhs = lhs == pp_parse_rel(pp, pp_parse_arith(pp));
        } else if (pp->p[0] == '!' && pp->p[1] == '=') {
            pp->p += 2;
            lhs = lhs != pp_parse_rel(pp, pp_parse_arith(pp));
        } else if (pp->p[0] == '<' && pp->p[1] == '<') {
            pp->p += 2;
            lhs <<= pp_parse_arith(pp);
        } else if (pp->p[0] == '>' && pp->p[1] == '>') {
            pp->p += 2;
            lhs >>= pp_parse_arith(pp);
        } else break;
    }
    return lhs;
}

static int64_t pp_eval(PpParser *pp) {
    /* || and && : evaluate both sides (no side effects to skip) */
    int64_t lhs = pp_parse_and(pp);
    for (;;) {
        pp_skip(pp);
        if (pp->p[0] == '&' && pp->p[1] == '&') {
            pp->p += 2;
            lhs = lhs && pp_parse_and(pp);
        } else if (pp->p[0] == '|' && pp->p[1] == '|') {
            pp->p += 2;
            lhs = lhs || pp_parse_and(pp);
        } else if (pp->p[0] == '&' && pp->p[1] != '&') {
            pp->p++;
            lhs &= pp_parse_and(pp);
        } else if (pp->p[0] == '|' && pp->p[1] != '|') {
            pp->p++;
            lhs |= pp_parse_and(pp);
        } else if (pp->p[0] == '^') {
            pp->p++;
            lhs ^= pp_parse_and(pp);
        } else break;
    }
    return lhs;
}

static bool lex_eval_pp(const char *text) {
    PpParser pp = {text};
    return pp_eval(&pp) != 0;
}

/* skip whitespace on the frame (counting lines) but not newlines' directive */
static void frame_skip_spaces_inline(LexFrame *f) {
    while (*f->p == ' ' || *f->p == '\t' || *f->p == '\r') f->p++;
}

/* read the rest of the logical line (backslash-newline spliced) into a fresh
 * string owned by the caller semantics: we build it in a static scratch via
 * the arena-less malloc in the directive handler, so here we just move the
 * cursor to end of line and return a malloc'd copy the caller frees. */
static char *frame_read_logical_line(LexFrame *f) {
    size_t cap = 128, len = 0;
    char *buf = malloc(cap);
    if (!buf) cpp_die(f->line, "out of memory");
    while (*f->p && *f->p != '\n') {
        if (f->p[0] == '\\' && f->p[1] == '\n') {
            f->p += 2;
            f->line++;
            continue;
        }
        if (len + 2 > cap) {
            cap *= 2;
            buf = realloc(buf, cap);
            if (!buf) cpp_die(f->line, "out of memory");
        }
        buf[len++] = *f->p++;
    }
    buf[len] = '\0';
    return buf;
}

static void frame_skip_line(LexFrame *f) {
    while (*f->p && *f->p != '\n') f->p++;
}

/* Handle a #-directive at the cursor (frame is the bottom frame). */
static void lex_directive(LexFrame *f) {
    int dir_line = f->line;
    f->p++; /* consume '#' */
    frame_skip_spaces_inline(f);
    char word[64] = "";
    size_t n = 0;
    while (isalnum((unsigned char)*f->p) || *f->p == '_') {
        if (n + 1 < sizeof(word)) word[n++] = *f->p;
        f->p++;
    }
    word[n] = '\0';

    /* non-conditional directives in skipped groups are ignored */
    if (strcmp(word, "if") && strcmp(word, "ifdef") && strcmp(word, "ifndef") &&
        strcmp(word, "elif") && strcmp(word, "else") && strcmp(word, "endif") &&
        !lex_active()) {
        frame_skip_line(f);
        return;
    }

    if (!strcmp(word, "include") || !strcmp(word, "include_next") || !strcmp(word, "import")) {
        /* capture the header name for prelude injection */
        char hdr[128] = "";
        bool quoted = false;
        {
            const char *p = f->p;
            while (*p == ' ' || *p == '\t') p++;
            quoted = (*p == '"');
            if (*p == '<' || *p == '"') {
                char close_c = *p == '<' ? '>' : '"';
                p++;
                size_t hn = 0;
                while (*p && *p != close_c && *p != '\n') {
                    if (hn + 1 < sizeof(hdr)) hdr[hn++] = *p;
                    p++;
                }
                hdr[hn] = '\0';
            }
        }
        frame_skip_line(f);
        if (quoted) {
            /* load the file: relative to the including file's directory,
             * then as written (cwd-relative / absolute) */
            char cand[1200];
            if (hdr[0] == '/') snprintf(cand, sizeof(cand), "%s", hdr);
            else if (f->dir[0]) snprintf(cand, sizeof(cand), "%s/%s", f->dir, hdr);
            else snprintf(cand, sizeof(cand), "%s", hdr);
            char *content = lex_read_file(cand);
            char resolved[1200] = "";
            if (content) snprintf(resolved, sizeof(resolved), "%s", cand);
            else if (hdr[0] != '/') {
                content = lex_read_file(hdr);
                if (content) snprintf(resolved, sizeof(resolved), "%s", hdr);
            }
            for (int di = 0; !content && di < (int)g_cf.inc_dir_count; di++) {
                snprintf(cand, sizeof(cand), "%s/%s", g_cf.inc_dirs[di], hdr);
                content = lex_read_file(cand);
                if (content) snprintf(resolved, sizeof(resolved), "%s", cand);
            }
            if (!content)
                cpp_die(dir_line, "include file '%s' not found", hdr);
            char ndir[1024];
            lex_path_dir(resolved, ndir, sizeof(ndir));
            lex_push_frame_dir(content, content, "", 1, ndir);
            lex_frames[lex_nframes - 1].bol = true;
        }
        /* push the self-hosted prelude for known STL headers */
        bool prelude_matched = false;
        for (int i = 0; cf_preludes[i].header; i++) {
            if (strcmp(hdr, cf_preludes[i].header)) continue;
            prelude_matched = true;
            /* also treat <algorithm> as including <utility> */
            if (!macro_find(cf_preludes[i].guard)) {
                /* do not pre-set the guard: the prelude's own #ifndef
                 * must evaluate true on this first inclusion */
                char *copy = strdup(cf_preludes[i].source);
                int line_before = f->line;
                lex_push_frame(copy, copy, "", line_before);
                lex_frames[lex_nframes - 1].bol = true;
            }
            break;
        }
        /* AUDIT[ORANGE] CPP-17 (source): unknown <header> and #pragma once silently ignored */
        if (!quoted && !prelude_matched && hdr[0] != '/') {
            /* angle include from an -I search path */
            char cand[1200];
            char *content = NULL;
            char resolved[1200] = "";
            for (int di = 0; di < (int)g_cf.inc_dir_count; di++) {
                snprintf(cand, sizeof(cand), "%s/%s", g_cf.inc_dirs[di], hdr);
                content = lex_read_file(cand);
                if (content) { snprintf(resolved, sizeof(resolved), "%s", cand); break; }
            }
            if (content) {
                char ndir[1024];
                lex_path_dir(resolved, ndir, sizeof(ndir));
                lex_push_frame_dir(content, content, "", 1, ndir);
                lex_frames[lex_nframes - 1].bol = true;
            }
        }
        if (!strcmp(hdr, "future") && !macro_find("__CF_PRELUDE_STDEXCEPT")) {
            char *ecopy = strdup(cf_prelude_stdexcept);
            lex_push_frame(ecopy, ecopy, "", f->line);
            lex_frames[lex_nframes - 1].bol = true;
        }
        if (!strcmp(hdr, "array") && !macro_find("__CF_PRELUDE_STDEXCEPT")) {
            char *ecopy = strdup(cf_prelude_stdexcept);
            lex_push_frame(ecopy, ecopy, "", f->line);
            lex_frames[lex_nframes - 1].bol = true;
        }
        if (!strcmp(hdr, "bitset") && !macro_find("__CF_PRELUDE_STDEXCEPT")) {
            char *ecopy = strdup(cf_prelude_stdexcept);
            lex_push_frame(ecopy, ecopy, "", f->line);
            lex_frames[lex_nframes - 1].bol = true;
        }
        if (!strcmp(hdr, "system_error") && !macro_find("__CF_PRELUDE_FUNCTIONAL")) {
            char *fcopy = strdup(cf_prelude_functional);
            lex_push_frame(fcopy, fcopy, "", f->line);
            lex_frames[lex_nframes - 1].bol = true;
        }
        if (!strcmp(hdr, "typeindex") && !macro_find("__CF_PRELUDE_FUNCTIONAL")) {
            char *fcopy = strdup(cf_prelude_functional);
            lex_push_frame(fcopy, fcopy, "", f->line);
            lex_frames[lex_nframes - 1].bol = true;
        }
        /* <bitset> transitively provides std::hash in libstdc++ */
        if (!strcmp(hdr, "bitset") && !macro_find("__CF_PRELUDE_FUNCTIONAL")) {
            char *fcopy = strdup(cf_prelude_functional);
            lex_push_frame(fcopy, fcopy, "", f->line);
            lex_frames[lex_nframes - 1].bol = true;
            if (!macro_find("__CF_PRELUDE_TYPE_TRAITS")) {
                char *tcopy = strdup(cf_prelude_type_traits);
                lex_push_frame(tcopy, tcopy, "", f->line);
                lex_frames[lex_nframes - 1].bol = true;
            }
        }
        if ((!strcmp(hdr, "system_error") || !strcmp(hdr, "ios") ||
             !strcmp(hdr, "sstream") ||
             !strcmp(hdr, "fstream") || !strcmp(hdr, "ios") ||
             !strcmp(hdr, "streambuf") || !strcmp(hdr, "istream") ||
             !strcmp(hdr, "ostream")) && !macro_find("__CF_PRELUDE_CERRNO")) {
            char *ncopy = strdup(cf_prelude_cerrno);
            lex_push_frame(ncopy, ncopy, "", f->line);
            lex_frames[lex_nframes - 1].bol = true;
        }
        if (!strcmp(hdr, "system_error") && !macro_find("__CF_PRELUDE_STDEXCEPT")) {
            char *ecopy = strdup(cf_prelude_stdexcept);
            lex_push_frame(ecopy, ecopy, "", f->line);
            lex_frames[lex_nframes - 1].bol = true;
        }
        if (!strcmp(hdr, "mutex") && !macro_find("__CF_PRELUDE_SYSTEM_ERROR")) {
            char *ycopy = strdup(cf_prelude_system_error);
            lex_push_frame(ycopy, ycopy, "", f->line);
            lex_frames[lex_nframes - 1].bol = true;
        }
        /* <future> provides std::function/bad_function_call via <functional>;
         * push it before the type_traits frame below (stack order) */
        if (!strcmp(hdr, "future") && !macro_find("__CF_PRELUDE_FUNCTIONAL")) {
            char *fcopy = strdup(cf_prelude_functional);
            lex_push_frame(fcopy, fcopy, "", f->line);
            lex_frames[lex_nframes - 1].bol = true;
        }
        if ((!strcmp(hdr, "ios") || !strcmp(hdr, "system_error")) &&
            !macro_find("__CF_PRELUDE_CERRNO")) {
            char *ncopy = strdup(cf_prelude_cerrno);
            lex_push_frame(ncopy, ncopy, "", f->line);
            lex_frames[lex_nframes - 1].bol = true;
        }
        if ((!strcmp(hdr, "ios") || !strcmp(hdr, "system_error") ||
             !strcmp(hdr, "unordered_map") || !strcmp(hdr, "unordered_set") ||
             !strcmp(hdr, "unordered_multimap") || !strcmp(hdr, "unordered_multiset") ||
             !strcmp(hdr, "map") || !strcmp(hdr, "set") ||
             !strcmp(hdr, "multimap") || !strcmp(hdr, "multiset")) &&
            !macro_find("__CF_PRELUDE_STDEXCEPT")) {
            char *ecopy = strdup(cf_prelude_stdexcept);
            lex_push_frame(ecopy, ecopy, "", f->line);
            lex_frames[lex_nframes - 1].bol = true;
        }
        if (!strcmp(hdr, "ios") && !macro_find("__CF_PRELUDE_SYSTEM_ERROR")) {
            char *ycopy = strdup(cf_prelude_system_error);
            lex_push_frame(ycopy, ycopy, "", f->line);
            lex_frames[lex_nframes - 1].bol = true;
        }
        /* <algorithm>/<vector>/<string> transitively provide std::swap
         * and std::move in libstdc++; mirror that with <utility>, which
         * in turn transitively provides <type_traits> */
        if (!strcmp(hdr, "algorithm") || !strcmp(hdr, "vector") ||
            !strcmp(hdr, "string") || !strcmp(hdr, "list") || !strcmp(hdr, "set") ||
            !strcmp(hdr, "queue") || !strcmp(hdr, "stack") ||
            !strcmp(hdr, "priority_queue") || !strcmp(hdr, "deque") ||
            !strcmp(hdr, "map") || !strcmp(hdr, "forward_list") ||
            !strcmp(hdr, "array") || !strcmp(hdr, "tuple") || !strcmp(hdr, "mutex") ||
            !strcmp(hdr, "thread") || !strcmp(hdr, "memory") ||
            !strcmp(hdr, "valarray") || !strcmp(hdr, "typeindex") ||
            !strcmp(hdr, "complex") || !strcmp(hdr, "utility") ||
            !strcmp(hdr, "functional") || !strcmp(hdr, "regex") ||
            !strcmp(hdr, "atomic") || !strcmp(hdr, "chrono") ||
            !strcmp(hdr, "condition_variable") || !strcmp(hdr, "future") ||
            !strcmp(hdr, "sstream") || !strcmp(hdr, "fstream") ||
            !strcmp(hdr, "ios") || !strcmp(hdr, "streambuf") ||
            !strcmp(hdr, "istream") || !strcmp(hdr, "ostream") ||
            !strcmp(hdr, "iostream") || !strcmp(hdr, "iomanip") ||
            !strcmp(hdr, "random") || !strcmp(hdr, "system_error")) {
            if (!macro_find("__CF_PRELUDE_TYPE_TRAITS")) {
                char *tcopy = strdup(cf_prelude_type_traits);
                lex_push_frame(tcopy, tcopy, "", f->line);
                lex_frames[lex_nframes - 1].bol = true;
            }
            if (!macro_find("__CF_PRELUDE_LIMITS")) {
                char *lcopy = strdup(cf_prelude_limits);
                lex_push_frame(lcopy, lcopy, "", f->line);
                lex_frames[lex_nframes - 1].bol = true;
            }
            if (!macro_find("__CF_PRELUDE_ITERATOR")) {
                char *icopy = strdup(cf_prelude_iterator);
                lex_push_frame(icopy, icopy, "", f->line);
                lex_frames[lex_nframes - 1].bol = true;
            }
            if (!strcmp(hdr, "functional") && !macro_find("__CF_PRELUDE_STDEXCEPT")) {
                char *ecopy = strdup(cf_prelude_stdexcept);
                lex_push_frame(ecopy, ecopy, "", f->line);
                lex_frames[lex_nframes - 1].bol = true;
            }
            if (!strcmp(hdr, "future") && !macro_find("__CF_PRELUDE_CHRONO")) {
                char *hcopy = strdup(cf_prelude_chrono);
                lex_push_frame(hcopy, hcopy, "", f->line);
                lex_frames[lex_nframes - 1].bol = true;
            }
            if (!strcmp(hdr, "future") && !macro_find("__CF_PRELUDE_SYSTEM_ERROR")) {
                char *ycopy = strdup(cf_prelude_system_error);
                lex_push_frame(ycopy, ycopy, "", f->line);
                lex_frames[lex_nframes - 1].bol = true;
            }
            if (!strcmp(hdr, "future") && !macro_find("__CF_PRELUDE_THREAD")) {
                char *wcopy = strdup(cf_prelude_thread);
                lex_push_frame(wcopy, wcopy, "", f->line);
                lex_frames[lex_nframes - 1].bol = true;
            }
            if (!strcmp(hdr, "future") && !macro_find("__CF_PRELUDE_EXCEPTION")) {
                char *xcopy = strdup(cf_prelude_exception);
                lex_push_frame(xcopy, xcopy, "", f->line);
                lex_frames[lex_nframes - 1].bol = true;
            }
            if (!strcmp(hdr, "condition_variable") && !macro_find("__CF_PRELUDE_CHRONO")) {
                char *ccopy = strdup(cf_prelude_chrono);
                lex_push_frame(ccopy, ccopy, "", f->line);
                lex_frames[lex_nframes - 1].bol = true;
            }
            if (!strcmp(hdr, "regex") && !macro_find("__CF_PRELUDE_LOCALE")) {
                char *ocopy = strdup(cf_prelude_locale);
                lex_push_frame(ocopy, ocopy, "", f->line);
                lex_frames[lex_nframes - 1].bol = true;
            }
            if (!strcmp(hdr, "random") && !macro_find("__CF_PRELUDE_CMATH")) {
                char *mcopy = strdup(cf_prelude_cmath);
                lex_push_frame(mcopy, mcopy, "", f->line);
                lex_frames[lex_nframes - 1].bol = true;
            }
            if (!strcmp(hdr, "memory") && !macro_find("__CF_PRELUDE_ATOMIC")) {
                char *acopy = strdup(cf_prelude_atomic);
                lex_push_frame(acopy, acopy, "", f->line);
                lex_frames[lex_nframes - 1].bol = true;
            }
            if (!macro_find("__CF_PRELUDE_ALGORITHM")) {
                char *acopy2 = strdup(cf_prelude_algorithm);
                lex_push_frame(acopy2, acopy2, "", f->line);
                lex_frames[lex_nframes - 1].bol = true;
            }
            if (!macro_find("__CF_PRELUDE_UTILITY")) {
                char *ucopy = strdup(cf_prelude_utility);
                lex_push_frame(ucopy, ucopy, "", f->line);
                lex_frames[lex_nframes - 1].bol = true;
            }
        }
    } else if (!strcmp(word, "define")) {
        frame_skip_spaces_inline(f);
        char name[128] = "";
        size_t m = 0;
        while (isalnum((unsigned char)*f->p) || *f->p == '_') {
            if (m + 1 < sizeof(name)) name[m++] = *f->p;
            f->p++;
        }
        name[m] = '\0';
        char params[CPP_MAX_PARAMS_MACRO][128];
        memset(params, 0, sizeof(params));
        int nparams = 0;
        bool function_like = false, variadic = false;
        if (*f->p == '(' && name[0]) {
            function_like = true;
            f->p++;
            for (;;) {
                frame_skip_spaces_inline(f);
                if (*f->p == ')') { f->p++; break; }
                if (f->p[0] == '.' && f->p[1] == '.' && f->p[2] == '.') {
                    variadic = true;
                    f->p += 3;
                    frame_skip_spaces_inline(f);
                    if (*f->p == ')') f->p++;
                    break;
                }
                char pbuf[128] = "";
                size_t pn = 0;
                while (isalnum((unsigned char)*f->p) || *f->p == '_') {
                    if (pn + 1 < sizeof(pbuf)) pbuf[pn++] = *f->p;
                    f->p++;
                }
                pbuf[pn] = '\0';
                if (nparams < CPP_MAX_PARAMS_MACRO)
                    snprintf(params[nparams++], sizeof(params[0]), "%s", pbuf);
                frame_skip_spaces_inline(f);
                if (*f->p == ',') { f->p++; continue; }
                if (*f->p == ')') { f->p++; break; }
                break;
            }
        }
        frame_skip_spaces_inline(f);
        char *repl = frame_read_logical_line(f);
        if (name[0]) macro_set(name, repl, nparams, params, function_like, variadic);
        free(repl);
    } else if (!strcmp(word, "undef")) {
        frame_skip_spaces_inline(f);
        char name[128] = "";
        size_t m = 0;
        while (isalnum((unsigned char)*f->p) || *f->p == '_') {
            if (m + 1 < sizeof(name)) name[m++] = *f->p;
            f->p++;
        }
        name[m] = '\0';
        macro_undef(name);
        frame_skip_line(f);
    } else if (!strcmp(word, "ifdef") || !strcmp(word, "ifndef") || !strcmp(word, "if")) {
        bool parent = lex_active();
        frame_skip_spaces_inline(f);
        bool cond;
        if (!strcmp(word, "if")) {
            char *expr = frame_read_logical_line(f);
            cond = lex_eval_pp(expr);
            free(expr);
        } else {
            char name[128] = "";
            size_t m = 0;
            while (isalnum((unsigned char)*f->p) || *f->p == '_') {
                if (m + 1 < sizeof(name)) name[m++] = *f->p;
                f->p++;
            }
            name[m] = '\0';
            cond = macro_find(name) != NULL;
            if (!strcmp(word, "ifndef")) cond = !cond;
            frame_skip_line(f);
        }
        if (lex_nconds >= CPP_MAX_CONDS) cpp_die(dir_line, "conditional nesting too deep");
        lex_conds[lex_nconds++] = (LexCond){parent, parent && cond, parent && cond};
    } else if (!strcmp(word, "elif")) {
        if (lex_nconds <= 0) cpp_die(dir_line, "#elif without #if");
        LexCond *c = &lex_conds[lex_nconds - 1];
        frame_skip_spaces_inline(f);
        char *expr = frame_read_logical_line(f);
        bool cond = lex_eval_pp(expr);
        free(expr);
        c->active = c->parent_active && !c->taken && cond;
        if (c->active) c->taken = true;
    } else if (!strcmp(word, "else")) {
        if (lex_nconds <= 0) cpp_die(dir_line, "#else without #if");
        LexCond *c = &lex_conds[lex_nconds - 1];
        c->active = c->parent_active && !c->taken;
        c->taken = true;
        frame_skip_line(f);
    } else if (!strcmp(word, "endif")) {
        if (lex_nconds <= 0) cpp_die(dir_line, "#endif without #if");
        lex_nconds--;
        frame_skip_line(f);
    } else if (!strcmp(word, "error")) {
        if (lex_active()) {
            char *rest = frame_read_logical_line(f);
            cpp_die(dir_line, "#error %s", rest);
        }
        frame_skip_line(f);
    } else if (!strcmp(word, "pragma")) {
        char *rest = frame_read_logical_line(f);
        char kw[64] = "";
        char mname[128] = "";
        const char *p = rest;
        while (*p == ' ' || *p == '\t') p++;
        size_t m = 0;
        while (isalnum((unsigned char)*p) || *p == '_') {
            if (m + 1 < sizeof(kw)) kw[m++] = *p;
            p++;
        }
        kw[m] = '\0';
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '(') p++;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '"') p++;
        m = 0;
        while (isalnum((unsigned char)*p) || *p == '_') {
            if (m + 1 < sizeof(mname)) mname[m++] = *p;
            p++;
        }
        mname[m] = '\0';
        if ((!strcmp(kw, "push_macro") || !strcmp(kw, "pop_macro")) && mname[0]) {
            if (!strcmp(kw, "push_macro")) macro_push_save(mname);
            else macro_pop_save(mname, dir_line);
        }
        free(rest);
    } else {
        /* line, ident, etc: skip */
        frame_skip_line(f);
    }
    f->bol = true;
}

static int64_t lex_escape_value(const char **pp) {
    const char *p = *pp;
    char c = *p++;
    int64_t v;
    switch (c) {
    case 'n': v = '\n'; break;
    case 't': v = '\t'; break;
    case 'r': v = '\r'; break;
    case '0': case '1': case '2': case '3': case '4': case '5': case '6': case '7': {
        v = c - '0';
        for (int i = 0; i < 2 && *p >= '0' && *p <= '7'; i++) v = v * 8 + (*p++ - '0');
        break;
    }
    case 'x': {
        v = 0;
        while (isxdigit((unsigned char)*p)) {
            char h = *p++;
            v = v * 16 + (isdigit((unsigned char)h) ? h - '0'
                            : (tolower((unsigned char)h) - 'a' + 10));
        }
        break;
    }
    case 'u': case 'U': {
        int digits = c == 'u' ? 4 : 8;
        v = 0;
        while (digits-- > 0 && isxdigit((unsigned char)*p)) {
            char h = *p++;
            v = v * 16 + (isdigit((unsigned char)h) ? h - '0'
                            : (tolower((unsigned char)h) - 'a' + 10));
        }
        break;
    }
    default: v = (unsigned char)c; break;
    }
    *pp = p;
    return v;
}

/* Try macro expansion for ident just read; frame cursor is past the name.
 * Returns true if a frame was pushed (caller retries lexing). */
static bool lex_try_expand(LexFrame *f, const char *name) {
    CppMacro *m = macro_find(name);
    if (!m || macro_is_expanding(name)) return false;
    if (!m->function_like) {
        char *copy = strdup(m->repl);
        lex_push_frame(copy, copy, name, f->line);
        return true;
    }
    const char *save = f->p;
    int save_line = f->line;
    while (*f->p == ' ' || *f->p == '\t') f->p++;
    if (*f->p != '(') {
        f->p = save;
        f->line = save_line;
        return false;
    }
    f->p++; /* consume '(' */
    /* collect raw arguments */
    char *args[CPP_MAX_PARAMS_MACRO];
    int nargs = 0;
    bool ok = true;
    for (int i = 0; i < CPP_MAX_PARAMS_MACRO; i++) args[i] = NULL;
    frame_skip_spaces_inline(f);
    if (*f->p == ')') {
        f->p++;
    } else {
        for (;;) {
            size_t cap = 128, len = 0;
            char *buf = malloc(cap);
            int depth = 0;
            bool done = false;
            while (*f->p && !done) {
                char ch = *f->p;
                /* AUDIT[RED] CPP-10 (source): macro arg split ignores string/char quotes (FOO("a,b")) */
                if (depth == 0 && (ch == ',' || ch == ')')) {
                    done = true;
                    break;
                }
                if (ch == '(' || ch == '[' || ch == '{') depth++;
                else if (ch == ')' || ch == ']' || ch == '}') depth--;
                if (ch == '\n') f->line++;
                if (len + 2 > cap) { cap *= 2; buf = realloc(buf, cap); }
                buf[len++] = ch;
                f->p++;
            }
            buf[len] = '\0';
            if (nargs < CPP_MAX_PARAMS_MACRO) args[nargs++] = buf;
            else free(buf);
            if (*f->p == ',') { f->p++; continue; }
            if (*f->p == ')') { f->p++; break; }
            ok = false;
            break;
        }
    }
    if (!ok) {
        for (int i = 0; i < nargs; i++) free(args[i]);
        cpp_die(f->line, "unterminated macro invocation '%s'", name);
    }
    /* build expansion, substituting parameters (word-wise), honoring
     * ## token pasting and # stringification */
    size_t cap = strlen(m->repl) + 1024, len = 0;
    char *out = malloc(cap);
    const char *r = m->repl;
    bool paste_next = false; /* previous replacement token was ## */
    bool in_str = false, in_chr = false, esc = false;
    while (*r) {
        if (!in_str && !in_chr && r[0] == '#' && r[1] == '#') {
            while (len > 0 && (out[len - 1] == ' ' || out[len - 1] == '\t' ||
                               out[len - 1] == '\n'))
                len--;
            r += 2;
            while (*r == ' ' || *r == '\t' || *r == '\n') r++;
            paste_next = true;
            continue;
        }
        if (!in_str && !in_chr && r[0] == '#') {
            /* stringification: # param -> "trimmed arg" */
            const char *q = r + 1;
            while (*q == ' ' || *q == '\t') q++;
            char pname[128];
            size_t pn = 0;
            const char *qs = q;
            while (isalnum((unsigned char)*q) || *q == '_') {
                if (pn + 1 < sizeof(pname)) pname[pn++] = *q;
                q++;
            }
            pname[pn] = '\0';
            const char *arg = NULL;
            for (int i = 0; i < m->nparams && pn > 0; i++)
                if (!strcmp(pname, m->params[i]) && i < nargs) arg = args[i];
            if (arg) {
                const char *a0 = arg, *a1 = arg + strlen(arg);
                while (a0 < a1 && (*a0 == ' ' || *a0 == '\t' || *a0 == '\n')) a0++;
                while (a1 > a0 && (a1[-1] == ' ' || a1[-1] == '\t' || a1[-1] == '\n')) a1--;
                while (len + 2 > cap) { cap *= 2; out = realloc(out, cap); }
                out[len++] = '"';
                bool wsp = false;
                for (const char *a = a0; a < a1; a++) {
                    if (*a == ' ' || *a == '\t' || *a == '\n') { wsp = true; continue; }
                    if (wsp) {
                        while (len + 2 > cap) { cap *= 2; out = realloc(out, cap); }
                        out[len++] = ' ';
                        wsp = false;
                    }
                    if (*a == '"' || *a == '\\') {
                        while (len + 2 > cap) { cap *= 2; out = realloc(out, cap); }
                        out[len++] = '\\';
                    }
                    while (len + 2 > cap) { cap *= 2; out = realloc(out, cap); }
                    out[len++] = *a;
                }
                while (len + 2 > cap) { cap *= 2; out = realloc(out, cap); }
                out[len++] = '"';
                r = q;
                (void)qs;
                paste_next = false;
                continue;
            }
        }
        char c = *r;
        if (esc) {
            esc = false;
            if (len + 2 > cap) { cap *= 2; out = realloc(out, cap); }
            out[len++] = c;
            r++;
            continue;
        }
        if (c == '\\' && (in_str || in_chr)) {
            esc = true;
            if (len + 2 > cap) { cap *= 2; out = realloc(out, cap); }
            out[len++] = c;
            r++;
            continue;
        }
        if (c == '"' && !in_chr) in_str = !in_str;
        else if (c == '\'' && !in_str) in_chr = !in_chr;
        if (!in_str && !in_chr && (isalpha((unsigned char)c) || c == '_')) {
            char pname[128];
            size_t pn = 0;
            const char *start = r;
            while (isalnum((unsigned char)*r) || *r == '_') {
                if (pn + 1 < sizeof(pname)) pname[pn++] = *r;
                r++;
            }
            pname[pn] = '\0';
            const char *replacement = NULL;
            for (int i = 0; i < m->nparams; i++)
                if (!strcmp(pname, m->params[i]) && i < nargs) replacement = args[i];
            if (!replacement && m->variadic && !strcmp(pname, "__VA_ARGS__")) {
                /* join extra args */
                for (int i = m->nparams; i < nargs; i++) {
                    const char *extra = args[i];
                    size_t el = strlen(extra);
                    while (len + el + 2 > cap) { cap *= 2; out = realloc(out, cap); }
                    if (i > m->nparams) out[len++] = ',';
                    memcpy(out + len, extra, el);
                    len += el;
                }
                paste_next = false;
                continue;
            }
            /* trimmed bounds when this chunk touches a ## on either side */
            const char *qa = r;
            while (*qa == ' ' || *qa == '\t' || *qa == '\n') qa++;
            bool ahead_paste = (qa[0] == '#' && qa[1] == '#');
            const char *chunk = replacement ? replacement : start;
            size_t clen = replacement ? strlen(replacement) : (size_t)(r - start);
            const char *c0 = chunk, *c1 = chunk + clen;
            if (replacement && (paste_next || ahead_paste)) {
                while (c0 < c1 && (*c0 == ' ' || *c0 == '\t' || *c0 == '\n')) c0++;
                while (c1 > c0 && (c1[-1] == ' ' || c1[-1] == '\t' || c1[-1] == '\n')) c1--;
                clen = (size_t)(c1 - c0);
                chunk = c0;
            }
            while (len + clen + 1 > cap) { cap *= 2; out = realloc(out, cap); }
            memcpy(out + len, chunk, clen);
            len += clen;
            paste_next = false;
        } else {
            if (paste_next && (c == ' ' || c == '\t' || c == '\n')) { r++; continue; }
            if (len + 2 > cap) { cap *= 2; out = realloc(out, cap); }
            out[len++] = c;
            r++;
            if (c == ' ' || c == '\t' || c == '\n') {
                /* whitespace right after ## was already skipped; a space
                 * inside the right operand ends the paste adjacency */
                if (!paste_next) { /* plain separator: keep */ }
            } else {
                paste_next = false;
            }
        }
    }
    out[len] = '\0';
    for (int i = 0; i < nargs; i++) free(args[i]);
    lex_push_frame(out, out, name, f->line);
    return true;
}

static bool is_ident_start(char c) {
    return isalpha((unsigned char)c) || c == '_' || (unsigned char)c >= 0x80;
}
static bool is_ident_char(char c) {
    return isalnum((unsigned char)c) || c == '_' || (unsigned char)c >= 0x80;
}

static CppTok make_tok(int kind, int line) {
    CppTok t;
    memset(&t, 0, sizeof(t));
    t.kind = kind;
    t.line = line;
    return t;
}

CppTok cpp_next_token(void) {
    for (;;) {
        if (lex_nframes == 0) return make_tok(TOP_EOF, 1);
        LexFrame *f = lex_top();
        const char *p = f->p;
        if (*p == '\0') {
            lex_pop_frame();
            continue;
        }
        char c = *p;
        if (c == '\n') {
            f->p++;
            f->line++;
            f->bol = true;
            continue;
        }
        if (c == ' ' || c == '\t' || c == '\r' || c == '\v' || c == '\f') {
            f->p++;
            continue;
        }
        if (f->bol && c == '#' && f->macro_name[0] == '\0') {
            lex_directive(f);
            continue;
        }
        if (!lex_active()) { /* skip to end of line */
            while (*f->p && *f->p != '\n') f->p++;
            continue;
        }
        if (c == '/' && p[1] == '/') {
            while (*f->p && *f->p != '\n') f->p++;
            continue;
        }
        if (c == '/' && p[1] == '*') {
            f->p += 2;
            f->bol = false;
            while (*f->p && !(f->p[0] == '*' && f->p[1] == '/')) {
                if (*f->p == '\n') f->line++;
                f->p++;
            }
            if (*f->p) f->p += 2;
            continue;
        }
        int line = f->line;
        f->bol = false;

        if (is_ident_start(c) || c == '"' || c == '\'') {
            char name[256];
            size_t n = 0;
            while (is_ident_char(*f->p)) {
                if (n + 1 < sizeof(name)) name[n++] = *f->p;
                f->p++;
            }
            name[n] = '\0';
            /* string/char prefixes and raw strings */
            bool is_raw = name[0] && strchr(name, 'R') != NULL &&
                          name[strlen(name) - 1] == 'R';
            bool prefixed = !strcmp(name, "L") || !strcmp(name, "u") || !strcmp(name, "U") ||
                            !strcmp(name, "u8") || is_raw ||
                            !strcmp(name, "u8R") || !strcmp(name, "LR") || !strcmp(name, "uR") ||
                            !strcmp(name, "UR");
            if (prefixed && (*f->p == '"' || *f->p == '\'')) {
                is_raw = strstr(name, "R") != NULL;
                goto lexed_string;
            }
            if (prefixed && is_raw && *f->p == '"') goto lexed_string;
            if ((c == '"' || c == '\'') && name[0] == '\0') goto lexed_string;
            if (lex_try_expand(f, name)) continue;
            CppTok t = make_tok(TOP_IDENT, line);
            snprintf(t.text, sizeof(t.text), "%s", name);
            t.slen = strlen(t.text);
            return t;
        lexed_string:;
        {
            CppTok t;
            bool is_char = false;
            if (is_raw && *f->p == '"') {
                /* raw string R"delim( ... )delim" */
                f->p++; /* quote */
                char delim[32];
                size_t dn = 0;
                while (*f->p && *f->p != '(' && dn + 1 < sizeof(delim)) delim[dn++] = *f->p++;
                delim[dn] = '\0';
                if (*f->p != '(') cpp_die(line, "malformed raw string");
                f->p++;
                const char *start = f->p;
                size_t cap = 256, len = 0;
                char *buf = malloc(cap);
                for (;;) {
                    if (*f->p == '\0') cpp_die(line, "unterminated raw string");
                    if (*f->p == ')' && !strncmp(f->p + 1, delim, dn) && f->p[1 + dn] == '"') {
                        (void)start;
                        break;
                    }
                    if (*f->p == '\n') f->line++;
                    if (len + 2 > cap) { cap *= 2; buf = realloc(buf, cap); }
                    buf[len++] = *f->p++;
                }
                f->p += 1 + dn + 1;
                t = make_tok(TOP_STR, line);
                size_t copy = len < sizeof(t.text) - 1 ? len : sizeof(t.text) - 1;
                memcpy(t.text, buf, copy);
                t.text[copy] = '\0';
                t.slen = copy;
                free(buf);
                return t;
            }
            is_char = *f->p == '\'';
            char quote = *f->p++;
            t = make_tok(is_char ? TOP_CHAR : TOP_STR, line);
            size_t len = 0;
            int64_t charval = 0;
            while (*f->p && *f->p != quote) {
                int64_t v;
                if (*f->p == '\\') {
                    f->p++;
                    v = lex_escape_value(&f->p);
                } else {
                    v = (unsigned char)*f->p++;
                }
                if (is_char) charval = v;
                else if (len + 1 < sizeof(t.text)) t.text[len++] = (char)v;
            }
            if (*f->p != quote) cpp_die(line, "unterminated %s literal", is_char ? "character" : "string");
            f->p++;
            t.text[len] = '\0';
            t.slen = len;
            t.ival = charval;
            return t;
        }
        }

        if (isdigit((unsigned char)c) || (c == '.' && isdigit((unsigned char)p[1]))) {
            const char *start = f->p;
            bool is_float = false;
            if (c == '0' && (p[1] == 'x' || p[1] == 'X')) {
                /* could be hex float; treat hex int unless '.'/'p' follows */
                const char *q = p + 2;
                bool hexfloat = false;
                while (isxdigit((unsigned char)*q) || *q == '\'') q++;
                if (*q == '.' || *q == 'p' || *q == 'P') hexfloat = true;
                if (!hexfloat) {
                    f->p = p + 2;
                    while (isxdigit((unsigned char)*f->p) || *f->p == '\'') f->p++;
                    bool uns = false;
                    while (*f->p == 'u' || *f->p == 'U' || *f->p == 'l' || *f->p == 'L') {
                        if (*f->p == 'u' || *f->p == 'U') uns = true;
                        f->p++;
                    }
                    CppTok t = make_tok(TOP_INT, line);
                    {
                        /* strtoull stops at digit separators: strip them */
                        char nbuf[128];
                        size_t ni = 0;
                        for (const char *sp = start; sp < f->p && ni < sizeof(nbuf) - 1; sp++)
                            if (*sp != '\'') nbuf[ni++] = *sp;
                        nbuf[ni] = '\0';
                        t.ival = (int64_t)strtoull(nbuf, NULL, 0);
                    }
                    t.unsigned_lit = uns;
                    return t;
                }
                /* hexfloat: 0x1.8p+3 */
                f->p = p + 2;
                while (isxdigit((unsigned char)*f->p) || *f->p == '\'') f->p++;
                if (*f->p == '.') {
                    f->p++;
                    while (isxdigit((unsigned char)*f->p) || *f->p == '\'') f->p++;
                }
                if (*f->p == 'p' || *f->p == 'P') {
                    f->p++;
                    if (*f->p == '+' || *f->p == '-') f->p++;
                    while (isdigit((unsigned char)*f->p) || *f->p == '\'') f->p++;
                }
                while (*f->p == 'f' || *f->p == 'F' || *f->p == 'l' || *f->p == 'L') f->p++;
                {
                    char nbuf[128];
                    size_t ni = 0;
                    for (const char *sp = start; sp < f->p && ni < sizeof(nbuf) - 1; sp++)
                        if (*sp != '\'') nbuf[ni++] = *sp;
                    nbuf[ni] = '\0';
                    CppTok t = make_tok(TOP_FLOAT, line);
                    t.fval = strtod(nbuf, NULL);
                    return t;
                }
            }
            if (c == '0' && (p[1] == 'b' || p[1] == 'B')) {
                f->p = p + 2;
                uint64_t v = 0;
                bool any = false;
                while (*f->p == '0' || *f->p == '1' || *f->p == '\'') {
                    if (*f->p != '\'') { v = (v << 1) | (uint64_t)(*f->p - '0'); any = true; }
                    f->p++;
                }
                if (any) {
                    bool uns = false;
                    while (*f->p == 'u' || *f->p == 'U' || *f->p == 'l' || *f->p == 'L') {
                        if (*f->p == 'u' || *f->p == 'U') uns = true;
                        f->p++;
                    }
                    CppTok t = make_tok(TOP_INT, line);
                    t.ival = (int64_t)v;
                    t.unsigned_lit = uns;
                    return t;
                }
                f->p = start + 1;
                CppTok t = make_tok(TOP_INT, line);
                t.ival = 0;
                return t;
            }
            while (isdigit((unsigned char)*f->p) || *f->p == '\'' ) f->p++;
            if (*f->p == '.') {
                is_float = true;
                f->p++;
                while (isdigit((unsigned char)*f->p) || *f->p == '\'') f->p++;
            }
            if (*f->p == 'e' || *f->p == 'E') {
                const char *save = f->p;
                f->p++;
                if (*f->p == '+' || *f->p == '-') f->p++;
                if (isdigit((unsigned char)*f->p)) {
                    is_float = true;
                    while (isdigit((unsigned char)*f->p) || *f->p == '\'') f->p++;
                } else f->p = save;
            }
            if (*f->p == 'f' || *f->p == 'F') is_float = true;
            for (int si = 0; si < 3 && (*f->p == 'u' || *f->p == 'U' || *f->p == 'l' ||
                                       *f->p == 'L' || *f->p == 'f' || *f->p == 'F');
                 si++)
                f->p++;
            bool imag_lit = false;
            if (*f->p == 'i' || *f->p == 'I' || *f->p == 'j' || *f->p == 'J') {
                imag_lit = true;
                f->p++;
                while (*f->p == 'f' || *f->p == 'F' || *f->p == 'l' || *f->p == 'L')
                    f->p++;
            }
            char buf[128];
            size_t blen = 0;
            for (const char *sp = start; sp < f->p && blen < sizeof(buf) - 1; sp++)
                if (*sp != '\'') buf[blen++] = *sp;
            buf[blen] = '\0';
            CppTok t = make_tok((is_float || imag_lit) ? TOP_FLOAT : TOP_INT, line);
            t.imag_lit = imag_lit;
            if (is_float || imag_lit) {
                t.fval = strtod(buf, NULL);
            } else {
                bool uns = strchr(buf, 'u') || strchr(buf, 'U');
                t.ival = (int64_t)strtoull(buf, NULL, 0);
                t.unsigned_lit = uns;
            }
            return t;
        }

        /* operators / punctuation */
        f->p++;
        CppTok t = make_tok(TOP_EOF, line);
        switch (c) {
        case '(': t.kind = TOP_LPAREN; return t;
        case ')': t.kind = TOP_RPAREN; return t;
        case '{': t.kind = TOP_LBRACE; return t;
        case '}': t.kind = TOP_RBRACE; return t;
        case '[': t.kind = TOP_LBRACK; return t;
        case ']': t.kind = TOP_RBRACK; return t;
        case ';': t.kind = TOP_SEMI; return t;
        case ',': t.kind = TOP_COMMA; return t;
        case '?': t.kind = TOP_QUEST; return t;
        case '~': t.kind = TOP_TILDE; return t;
        case ':':
            if (*f->p == ':') { f->p++; t.kind = TOP_COLONCOLON; }
            else t.kind = TOP_COLON;
            return t;
        case '.':
            if (*f->p == '.' && f->p[1] == '.') { f->p += 2; t.kind = TOP_ELLIPSIS; }
            else t.kind = TOP_DOT;
            return t;
        case '+':
            if (*f->p == '+') { f->p++; t.kind = TOP_INC; }
            else if (*f->p == '=') { f->p++; t.kind = TOP_PLUSEQ; }
            else t.kind = TOP_PLUS;
            return t;
        case '-':
            if (*f->p == '-') { f->p++; t.kind = TOP_DEC; }
            else if (*f->p == '=') { f->p++; t.kind = TOP_MINUSEQ; }
            else if (*f->p == '>') { f->p++; t.kind = TOP_ARROW; }
            else t.kind = TOP_MINUS;
            return t;
        case '*':
            if (*f->p == '=') { f->p++; t.kind = TOP_STAREQ; }
            else t.kind = TOP_STAR;
            return t;
        case '/':
            if (*f->p == '=') { f->p++; t.kind = TOP_SLASHEQ; }
            else t.kind = TOP_SLASH;
            return t;
        case '%':
            if (*f->p == '=') { f->p++; t.kind = TOP_PERCENTEQ; }
            else t.kind = TOP_PERCENT;
            return t;
        case '^':
            if (*f->p == '=') { f->p++; t.kind = TOP_CARETEQ; }
            else t.kind = TOP_CARET;
            return t;
        case '=':
            if (*f->p == '=') { f->p++; t.kind = TOP_EQ; }
            else t.kind = TOP_ASSIGN;
            return t;
        case '!':
            if (*f->p == '=') { f->p++; t.kind = TOP_NE; }
            else t.kind = TOP_BANG;
            return t;
        case '<':
            if (*f->p == '<') {
                f->p++;
                if (*f->p == '=') { f->p++; t.kind = TOP_LSHIFTEQ; }
                else t.kind = TOP_LSHIFT;
            } else if (*f->p == '=') { f->p++; t.kind = TOP_LE; }
            else if (*f->p == '<') { f->p++; t.kind = TOP_LSHIFT; }
            else t.kind = TOP_LT;
            return t;
        case '>':
            if (*f->p == '>') {
                f->p++;
                if (*f->p == '=') { f->p++; t.kind = TOP_RSHIFTEQ; }
                else t.kind = TOP_RSHIFT;
            } else if (*f->p == '=') { f->p++; t.kind = TOP_GE; }
            else t.kind = TOP_GT;
            return t;
        case '&':
            if (*f->p == '&') { f->p++; t.kind = TOP_LAND; }
            else if (*f->p == '=') { f->p++; t.kind = TOP_AMPEQ; }
            else t.kind = TOP_AMP;
            return t;
        case '|':
            if (*f->p == '|') { f->p++; t.kind = TOP_LOR; }
            else if (*f->p == '=') { f->p++; t.kind = TOP_PIPEEQ; }
            else t.kind = TOP_PIPE;
            return t;
        default:
            cpp_die(line, "unexpected character '%c'", c);
        }
    }
}

bool cpp_lex_at_eof(void) {
    return lex_nframes == 0;
}

void cpp_lex_init(const char *source, const char *path) {
    for (int i = 0; i < lex_nmacros; i++) free(lex_macros[i].repl);
    lex_nmacros = 0;
    for (int i = 0; i < n_macro_saves; i++) free(macro_saves[i].repl);
    n_macro_saves = 0;
    lex_nconds = 0;
    while (lex_nframes > 0) lex_pop_frame();
    {
        char dir[1024];
        lex_path_dir(path, dir, sizeof(dir));
        lex_push_frame_dir(source, NULL, "", 1, dir);
    }
    lex_frames[0].bol = true;
    macro_set("__cplusplus", "201703L", 0, NULL, false, false);
    macro_set("NULL", "0", 0, NULL, false, false);
    macro_set("__STDC__", "1", 0, NULL, false, false);
    macro_set("__STDC_HOSTED__", "1", 0, NULL, false, false);
#if defined(__x86_64__) || defined(_M_X64)
    macro_set("__x86_64__", "1", 0, NULL, false, false);
    macro_set("__amd64__", "1", 0, NULL, false, false);
#endif
#if defined(__aarch64__) || defined(_M_ARM64)
    macro_set("__aarch64__", "1", 0, NULL, false, false);
#endif
#if defined(__linux__)
    macro_set("__linux__", "1", 0, NULL, false, false);
    macro_set("linux", "1", 0, NULL, false, false);
    macro_set("__GNU_LIBRARY__", "6", 0, NULL, false, false);
    macro_set("__GLIBC__", "2", 0, NULL, false, false);
    macro_set("__GLIBC_MINOR__", "35", 0, NULL, false, false);
#endif
#if defined(__APPLE__)
    macro_set("__APPLE__", "1", 0, NULL, false, false);
    macro_set("__MACH__", "1", 0, NULL, false, false);
#endif
}
