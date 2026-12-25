/* HolyC compilation unit and the allocation/diagnostic hooks for aholyc. */
#include "holyc.h"
#include "policy.h"
#include "frontend.h"
#include "diag.h"

static const char prelude[] =
#include "holyc_prelude.inc"
;
static const char extensions[] =
#include "holyc_extensions.inc"
;

/* All tokens, types and trees die together, including on cf_die's longjmp. */
static uint64_t arena[32 * 1024 * 1024 / sizeof(uint64_t)];

void *hc_xmalloc(Aholyc *cc, size_t n) {
    size_t off = (cc->used + 7) & ~(size_t)7;
    if (n > sizeof(arena) - off) cf_die(0, "holyc: frontend arena exhausted");
    cc->used = off + n;
    return (char *)arena + off;
}

void *hc_xcalloc(Aholyc *cc, size_t count, size_t size) {
    if (size && count > SIZE_MAX / size) cf_die(0, "holyc: allocation too large");
    return memset(hc_xmalloc(cc, count * size), 0, count * size);
}

char *hc_xstrdup(Aholyc *cc, const char *s) {
    size_t n = strlen(s) + 1;
    return memcpy(hc_xmalloc(cc, n), s, n);
}

char *hc_xasprintf(Aholyc *cc, const char *fmt, ...) {
    /* Format once into the unused suffix, then commit the bytes written. */
    char *s = (char *)arena + cc->used;
    size_t available = sizeof(arena) - cc->used;
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(s, available, fmt, ap);
    va_end(ap);
    if (n < 0) cf_die(0, "holyc: invalid format");
    if ((size_t)n >= available) cf_die(0, "holyc: frontend arena exhausted");
    cc->used += (size_t)n + 1;
    return s;
}

char *hc_read_source(Aholyc *cc, const char *path) {
    cf_safe_check_read(path, "#include", 0);
    FILE *f = cf_safe_fopen(path);
    if (!f) return NULL;
    long n = fseek(f, 0, SEEK_END) == 0 ? ftell(f) : -1;
    if (n < 0 || (size_t)n + 8 > sizeof(arena) - cc->used || fseek(f, 0, SEEK_SET)) {
        fclose(f);
        return NULL;
    }
    char *text = hc_xmalloc(cc, (size_t)n + 1);
    size_t got = fread(text, 1, n, f);
    fclose(f);
    text[got] = 0;
    return got == (size_t)n ? text : NULL;
}

void hc_warn_tok(Aholyc *cc, HcToken *t, const char *fmt, ...) {
    (void)cc;
    fprintf(stderr, "%s:%d: holyc: warning: ", t->file, t->line);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

void hc_error(Aholyc *cc, const char *fmt, ...) {
    (void)cc;
    char message[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(message, sizeof(message), fmt, ap);
    va_end(ap);
    cf_die(0, "holyc: %s", message);
}

void hc_error_tok(Aholyc *cc, HcToken *t, const char *fmt, ...) {
    (void)cc;
    va_list ap;
    va_start(ap, fmt);
    if (t && t->file && t->file != g_cf.diagnostic_file)
        cf_micro_diag_set_source("holyc", t->file, NULL);
    cf_micro_diag_v_error_at(t ? t->line : 0, 0, fmt, ap);
}

void hc_require_extension(Aholyc *cc, HcToken *tok, const char *feature) {
    if (!cc->extensions) hc_error_tok(cc, tok, "%s requires -std=holyc-lang", feature);
}

static void target_macros(Aholyc *cc) {
    if (cc->extensions) {
        bool jit = cf_jit_preinit_scalars() && g_cf.target_os == HOST_OS;
        hc_lex_define(cc, "__HOLYC_LANG__", "1");
        hc_lex_define(cc, jit ? "__HCC_JIT__" : "__HCC_AOT__", "1");
    }
    /* Source generators may need to distinguish their host instructions
     * from the instructions of the code they generate. */
    hc_lex_define(cc, HOST_ARCH == ARCH_ARM64 ? "IS_HOST_ARM_64" :
                      HOST_ARCH == ARCH_X64 ? "IS_HOST_X86_64" : "IS_HOST_RISCV", "1");
    switch (cf_abi_arch()) {
    case ARCH_ARM64: hc_lex_define(cc, "IS_ARM_64", "1"); break;
    case ARCH_X64: hc_lex_define(cc, "IS_X86_64", "1"); break;
    case ARCH_RV64: hc_lex_define(cc, "IS_RISCV", "1"); break;
    }
    if (cc->use_asm) hc_lex_define(cc, "HAS_ASM", "1");
    if (cf_target_windows()) hc_lex_define(cc, "IS_WINDOWS", "1");
    else {
        hc_lex_define(cc, "IS_UNIX", "1");
        if (cf_target_darwin()) {
            hc_lex_define(cc, "IS_DARWIN", "1");
            hc_lex_define(cc, "IS_MACOS", "1");
        } else if (g_cf.target_os == CF_OS_LINUX) hc_lex_define(cc, "IS_LINUX", "1");
    }
}

void holyc_compile_pipeline(const char *source, const char *path) {
    int64_t start = cf_now_ns();
    if (!path) path = "<inline>";
    g_cf.diagnostic_file = path;
    cf_micro_diag_set_source("holyc", path, source);
    Aholyc cc = {.cwd = ".", .pp_depth = 1, .extensions = !g_cf.holyc_core};
    cc.use_asm = !(g_cf.cli_flags & CLI_VERILOG) &&
        (cf_abi_arch() == ARCH_ARM64 || cf_abi_arch() == ARCH_X64 || cf_abi_arch() == ARCH_RV64);
    target_macros(&cc);
    for (uint32_t i = g_cf.inc_dir_count; i; i--)
        hc_lex_add_include_dir(&cc, g_cf.inc_dirs[i - 1]);
    cc.prelude = hc_lex_preprocess(&cc, hc_tokenize(&cc, prelude, "<prelude>").head);
    if (cc.extensions) {
        HcTokens extra = hc_lex_preprocess(&cc, hc_tokenize(&cc, extensions, "<prelude>").head);
        cc.prelude.head = hc_token_join(cc.prelude, extra.head);
        if (extra.tail) cc.prelude.tail = extra.tail;
    }
    for (uint32_t i = 0; i < g_cf.cli_def_count; i++)
        hc_lex_define(&cc, g_cf.cli_defs_name[i], g_cf.cli_defs_val[i]);
    cc.pp_depth = 0;
    HcTokens tokens = hc_lex_preprocess(&cc, hc_tokenize(&cc, source, path).head);
    /* Generator functions remain legal in the final unit. Only the JIT
     * definition of StreamPrint can inject text into the compiler. */
    HcTokens runtime = hc_tokenize(&cc,
        "U0 StreamPrint(U8 *fmt, ...) { PutS(\"StreamPrint outside #exe\\n\"); Exit(1); }",
        "<prelude>");
    HcProgram *program = hc_parse(&cc, hc_token_join(cc.prelude, hc_token_join(runtime, tokens.head)));
    hc_lower(&cc, program, false, start);
    cf_micro_diag_clear_source();
    g_cf.diagnostic_file = NULL;
}
