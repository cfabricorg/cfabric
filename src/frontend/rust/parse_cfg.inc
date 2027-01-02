/* Rust `#[cfg(...)]` flags and expression evaluation. Included by parse.c. */

#define RS_CFG_MAX_SPECS 64

typedef struct {
    char key[40];
    char value[128];
    bool has_value;
} RsCfgSpec;

static RsCfgSpec s_cfg_specs[RS_CFG_MAX_SPECS];
static int s_cfg_count;
static int s_cfg_test_mode;

#define RS_CFG_MAX_CRATES 64
static RsCfgSpec s_cfg_crate_specs[RS_CFG_MAX_CRATES][RS_CFG_MAX_SPECS];
static int s_cfg_crate_counts[RS_CFG_MAX_CRATES];
static int s_cfg_active_crate = -1;

void rs_cfg_reset_crates(void) {
    memset(s_cfg_crate_counts, 0, sizeof(s_cfg_crate_counts));
    s_cfg_active_crate = -1;
}

void rs_cfg_set_active_crate(int crate) {
    s_cfg_active_crate = crate;
}

void rs_cfg_add_crate_spec(int crate, const char *spec) {
    if (crate < 0 || crate >= RS_CFG_MAX_CRATES || !spec) return;
    int count = s_cfg_crate_counts[crate];
    if (count >= RS_CFG_MAX_SPECS) return;
    while (*spec == ' ' || *spec == '\t') spec++;
    if (!*spec) return;
    const char *eq = strchr(spec, '=');
    size_t klen = eq ? (size_t)(eq - spec) : strlen(spec);
    while (klen && (spec[klen - 1] == ' ' || spec[klen - 1] == '\t')) klen--;
    RsCfgSpec *dst = &s_cfg_crate_specs[crate][count];
    memset(dst, 0, sizeof(*dst));
    cf_str_terminate(dst->key, cf_str_clip(cf_str(spec, klen), sizeof(dst->key) - 1));
    dst->has_value = eq != NULL;
    if (eq) {
        const char *val = eq + 1;
        while (*val == ' ' || *val == '\t') val++;
        size_t vlen = strlen(val);
        while (vlen && (val[vlen - 1] == ' ' || val[vlen - 1] == '\t')) vlen--;
        if (vlen >= 2 && val[0] == '"' && val[vlen - 1] == '"') {
            val++;
            vlen -= 2;
        }
        cf_str_terminate(dst->value, cf_str_clip(cf_str(val, vlen), sizeof(dst->value) - 1));
    }
    s_cfg_crate_counts[crate] = count + 1;
}

void rs_set_test_mode(int enabled) {
    s_cfg_test_mode = enabled ? 1 : 0;
}

/* In a crate-graph build, `cfg(test)` applies only to the crate under
 * test (the graph root), matching cargo: dependency crates are compiled
 * without test cfg and without their dev-dependencies. -1 = unknown
 * (single-crate builds), where test mode applies everywhere. */
static int s_cfg_root_crate = -1;
void rs_cfg_set_root_crate(int crate) { s_cfg_root_crate = crate; }

void rs_add_cfg_spec(const char *spec) {
    if (!spec || s_cfg_count == RS_CFG_MAX_SPECS) return;
    while (*spec == ' ' || *spec == '\t') spec++;
    if (!*spec) return;
    const char *eq = strchr(spec, '=');
    size_t klen = eq ? (size_t)(eq - spec) : strlen(spec);
    while (klen && (spec[klen - 1] == ' ' || spec[klen - 1] == '\t')) klen--;
    RsCfgSpec *dst = &s_cfg_specs[s_cfg_count++];
    cf_str_terminate(dst->key, cf_str_clip(cf_str(spec, klen), sizeof(dst->key) - 1));
    dst->has_value = eq != NULL;
    if (!eq) return;
    const char *val = eq + 1;
    while (*val == ' ' || *val == '\t') val++;
    size_t vlen = strlen(val);
    while (vlen && (val[vlen - 1] == ' ' || val[vlen - 1] == '\t')) vlen--;
    if (vlen >= 2 && val[0] == '"' && val[vlen - 1] == '"') {
        val++;
        vlen -= 2;
    }
    cf_str_terminate(dst->value, cf_str_clip(cf_str(val, vlen), sizeof(dst->value) - 1));
}

void rs_set_cfg_specs(const char *const *specs, size_t count) {
    s_cfg_count = 0;
    for (size_t i = 0; i < count && s_cfg_count < RS_CFG_MAX_SPECS; i++)
        rs_add_cfg_spec(specs[i]);
}

static int rs_cfg_value_eq(const char *value, size_t vlen,
                           const char *expected) {
    if (!value || !expected) return 0;
    size_t elen = strlen(expected);
    return rs_slice_eq(value, elen, expected, vlen);
}

static const char *rs_cfg_arch(void) {
    switch (g_cf.target_arch) {
    case ARCH_ARM64: return "aarch64";
    case ARCH_ARM32: return "arm";
    case ARCH_X64: return "x86_64";
    case ARCH_X86: return "x86";
    case ARCH_RV32: return "riscv32";
    case ARCH_RV64: return "riscv64";
    case ARCH_PPC32: return "powerpc";
    case ARCH_MIPS32: return "mips";
    case ARCH_M68K: return "m68k";
    case ARCH_S390X: return "s390x";
    case ARCH_XTENSA: return "xtensa";
    case ARCH_WASM: return "wasm32";
    default: return NULL;
    }
}

static const char *rs_cfg_os(void) {
    if (g_cf.target_arch == ARCH_WASM) return "unknown";
    switch (g_cf.target_os) {
    case CF_OS_NONE: return "none";
    case CF_OS_DARWIN: return "macos";
    case CF_OS_WINDOWS: return "windows";
    case CF_OS_LINUX: return "linux";
    case CF_OS_FREEBSD: return "freebsd";
    case CF_OS_NETBSD: return "netbsd";
    default: return NULL;
    }
}

static int rs_cfg_builtin_match(const char *key, size_t klen,
                                const char *value, size_t vlen,
                                int has_value) {
    const char *os = rs_cfg_os();
    const char *family = g_cf.target_os == CF_OS_NONE ? "" : !os ? "unix" : !strcmp(os, "windows") ? "windows" :
                         g_cf.target_arch == ARCH_WASM ? "wasm" : "unix";
    const char *arch = rs_cfg_arch();
    const char *vendor = os && !strcmp(os, "macos") ? "apple" : "unknown";
    const char *endian = cf_target_big_endian() ? "big" : "little";
    const char *env = g_cf.target_os == CF_OS_WINDOWS ? "msvc" :
                      g_cf.target_os == CF_OS_LINUX ? "gnu" : "";
    const char *ptr_width = cf_ptr_size() == 8 ? "64" :
                            cf_ptr_size() == 4 ? "32" : "16";
    if (!has_value) {
        if (rs_cfg_value_eq(key, klen, "unix"))
            return strcmp(family, "unix") == 0;
        if (rs_cfg_value_eq(key, klen, "windows"))
            return strcmp(family, "windows") == 0;
        if (rs_cfg_value_eq(key, klen, "debug_assertions"))
            return 0;
        if ((rs_cfg_value_eq(key, klen, "target_has_atomic")) ||
            (rs_cfg_value_eq(key, klen, "target_has_atomic_load_store")) ||
            (rs_cfg_value_eq(key, klen, "target_has_atomic_equal_alignment")))
            return g_cf.target_arch == ARCH_ARM64 || g_cf.target_arch == ARCH_X64;
        return 0;
    }
    if (g_cf.target_os == CF_OS_NONE && rs_cfg_value_eq(key, klen, "panic"))
        return rs_cfg_value_eq(value, vlen, "abort");
    if (rs_cfg_value_eq(key, klen, "target_os"))
        return os && rs_cfg_value_eq(value, vlen, os);
    if (rs_cfg_value_eq(key, klen, "target_family"))
        return rs_cfg_value_eq(value, vlen, family);
    if (rs_cfg_value_eq(key, klen, "target_arch"))
        return arch && rs_cfg_value_eq(value, vlen, arch);
    if (rs_cfg_value_eq(key, klen, "target_env"))
        return rs_cfg_value_eq(value, vlen, env);
    if (rs_cfg_value_eq(key, klen, "target_vendor"))
        return rs_cfg_value_eq(value, vlen, vendor);
    if (rs_cfg_value_eq(key, klen, "target_endian"))
        return rs_cfg_value_eq(value, vlen, endian);
    if (rs_cfg_value_eq(key, klen, "target_feature")) {
        if (cf_rv32_integer())
            return rs_cfg_value_eq(value, vlen, "m") || rs_cfg_value_eq(value, vlen, "c") ||
                   rs_cfg_value_eq(value, vlen, "zca") ||
                   (g_cf.target_cpu == CF_CPU_RV32IMAC &&
                    (rs_cfg_value_eq(value, vlen, "a") || rs_cfg_value_eq(value, vlen, "zaamo") ||
                     rs_cfg_value_eq(value, vlen, "zalrsc")));
        if (arch && strcmp(arch, "aarch64") == 0)
            return rs_cfg_value_eq(value, vlen, "neon") ||
                   rs_cfg_value_eq(value, vlen, "fp") ||
                   rs_cfg_value_eq(value, vlen, "asimd");
        if (arch && strcmp(arch, "x86_64") == 0)
            return rs_cfg_value_eq(value, vlen, "sse2");
        return 0;
    }
    if (rs_cfg_value_eq(key, klen, "target_pointer_width"))
        return rs_cfg_value_eq(value, vlen, ptr_width);
    if ((rs_cfg_value_eq(key, klen, "target_has_atomic")) ||
        (rs_cfg_value_eq(key, klen, "target_has_atomic_load_store")) ||
        (rs_cfg_value_eq(key, klen, "target_has_atomic_equal_alignment"))) {
        if (cf_rv32_integer())
            return g_cf.target_cpu == CF_CPU_RV32IMAC &&
                   (rs_cfg_value_eq(value, vlen, "ptr") || rs_cfg_value_eq(value, vlen, "8") ||
                    rs_cfg_value_eq(value, vlen, "16") || rs_cfg_value_eq(value, vlen, "32"));
        if (!(g_cf.target_arch == ARCH_ARM64 || g_cf.target_arch == ARCH_X64))
            return 0;
        if (rs_cfg_value_eq(value, vlen, "ptr")) return 1;
        if (rs_cfg_value_eq(value, vlen, "8")) return 1;
        if (rs_cfg_value_eq(value, vlen, "16")) return 1;
        if (rs_cfg_value_eq(value, vlen, "32")) return 1;
        if (rs_cfg_value_eq(value, vlen, "64")) return 1;
        return 0;
    }
    if (rs_cfg_value_eq(key, klen, "panic"))
        return rs_cfg_value_eq(value, vlen, "unwind");
    return 0;
}

static int rs_cfg_match(const char *key, size_t klen, const char *value,
                        size_t vlen, int has_value) {
    /* `test` is enabled by the test harness build, for the root crate
     * only (see s_cfg_root_crate). An unset active crate must not match
     * in a graph build: modules parsed on demand (active crate not yet
     * installed) would otherwise keep cfg(test) items that the same
     * crate's normally-parsed definitions dropped. */
    if (!has_value && rs_cfg_value_eq(key, klen, "test") &&
        s_cfg_test_mode &&
        (s_cfg_root_crate < 0 ||
         s_cfg_active_crate == s_cfg_root_crate))
        return 1;
    for (int i = 0; i < s_cfg_count; i++) {
        const RsCfgSpec *spec = &s_cfg_specs[i];
        if (strlen(spec->key) != klen || memcmp(spec->key, key, klen) != 0)
            continue;
        if (!has_value) return 1;
        if (spec->has_value && strlen(spec->value) == vlen &&
            memcmp(spec->value, value, vlen) == 0)
            return 1;
    }
    if (s_cfg_active_crate >= 0 && s_cfg_active_crate < RS_CFG_MAX_CRATES) {
        int count = s_cfg_crate_counts[s_cfg_active_crate];
        for (int i = 0; i < count; i++) {
            const RsCfgSpec *spec = &s_cfg_crate_specs[s_cfg_active_crate][i];
            if (strlen(spec->key) != klen || memcmp(spec->key, key, klen) != 0)
                continue;
            if (!has_value) return 1;
            if (spec->has_value && strlen(spec->value) == vlen &&
                memcmp(spec->value, value, vlen) == 0)
                return 1;
        }
    }
    return rs_cfg_builtin_match(key, klen, value, vlen, has_value);
}

typedef struct {
    const RsTok *toks;
    size_t count;
    size_t pos;
    RsLexer *lex;
    int failed;
} RsCfgEval;

static const RsTok *cfg_peek(const RsCfgEval *e) {
    if (e->lex) return &e->lex->cur;
    return e->pos < e->count ? &e->toks[e->pos] : NULL;
}

static void cfg_advance(RsCfgEval *e) {
    if (e->lex) { rs_lex_next(e->lex); return; }
    if (e->pos < e->count) e->pos++;
}

static void cfg_fail_at(RsCfgEval *e, const RsTok *tok, const char *message) {
    if (e->failed) return;
    e->failed = 1;
    int line = tok ? tok->span.line : 1;
    int col = tok ? tok->span.col : 1;
    cf_micro_diag_error_at(line, col, "invalid cfg attribute: %s", message);
}

static int cfg_match_kind(RsCfgEval *e, RsTokKind kind) {
    const RsTok *tok = cfg_peek(e);
    if (tok && tok->kind == kind) {
        cfg_advance(e);
        return 1;
    }
    return 0;
}

static int cfg_eval_expr(RsCfgEval *e);

static int cfg_eval_list(RsCfgEval *e, int is_all) {
    cfg_match_kind(e, RS_TOK_LPAREN);
    int result = is_all ? 1 : 0;
    if (cfg_match_kind(e, RS_TOK_RPAREN)) return result;
    for (;;) {
        int value = cfg_eval_expr(e);
        if (e->failed) return 0;
        if (is_all) result = result && value;
        else result = result || value;
        if (cfg_match_kind(e, RS_TOK_COMMA)) {
            if (cfg_match_kind(e, RS_TOK_RPAREN)) break;
            continue;
        }
        if (!cfg_match_kind(e, RS_TOK_RPAREN)) {
            cfg_fail_at(e, cfg_peek(e), "expected ',' or ')'");
            return 0;
        }
        break;
    }
    return result;
}

static int cfg_eval_expr(RsCfgEval *e) {
    const RsTok *tok = cfg_peek(e);
    if (tok && tok->kind == RS_TOK_TRUE) {
        cfg_advance(e);
        return 1;
    }
    if (tok && tok->kind == RS_TOK_FALSE) {
        cfg_advance(e);
        return 0;
    }
    if (!tok || tok->kind != RS_TOK_ID) {
        cfg_fail_at(e, tok, "expected identifier");
        return 0;
    }
    if (RS_STR_EQ(tok->text, tok->text_len, "not")) {
        cfg_advance(e);
        if (!cfg_match_kind(e, RS_TOK_LPAREN)) {
            cfg_fail_at(e, cfg_peek(e), "expected '(' after not");
            return 0;
        }
        int value = cfg_eval_expr(e);
        (void)cfg_match_kind(e, RS_TOK_COMMA); /* trailing comma: not(expr,) */
        if (!cfg_match_kind(e, RS_TOK_RPAREN)) {
            cfg_fail_at(e, cfg_peek(e), "expected ')' after not");
            return 0;
        }
        return !value;
    }
    if (RS_STR_EQ(tok->text, tok->text_len, "all")) {
        cfg_advance(e);
        return cfg_eval_list(e, 1);
    }
    if (RS_STR_EQ(tok->text, tok->text_len, "any")) {
        cfg_advance(e);
        return cfg_eval_list(e, 0);
    }
    /* Key or key = "value". */
    const char *key = tok->text;
    size_t klen = tok->text_len;
    cfg_advance(e);
    if (cfg_match_kind(e, RS_TOK_EQ)) {
        const RsTok *val = cfg_peek(e);
        if (!val || (val->kind != RS_TOK_STR && val->kind != RS_TOK_ID)) {
            cfg_fail_at(e, val, "expected string value after '='");
            return 0;
        }
        int result = rs_cfg_match(key, klen, val->text, val->text_len, 1);
        cfg_advance(e);
        return result;
    }
    return rs_cfg_match(key, klen, NULL, 0, 0);
}

static int rs_cfg_eval_tokens(const RsTok *toks, size_t count) {
    RsCfgEval eval;
    memset(&eval, 0, sizeof(eval));
    eval.toks = toks;
    eval.count = count;
    if (!cfg_match_kind(&eval, RS_TOK_LPAREN)) {
        cfg_fail_at(&eval, cfg_peek(&eval), "expected '(' after cfg");
        return 0;
    }
    int value = cfg_eval_expr(&eval);
    if (eval.failed) return 0;
    (void)cfg_match_kind(&eval, RS_TOK_COMMA);
    if (!cfg_match_kind(&eval, RS_TOK_RPAREN)) {
        cfg_fail_at(&eval, cfg_peek(&eval), "expected ')'");
        return 0;
    }
    if (eval.pos != eval.count) {
        cfg_fail_at(&eval, cfg_peek(&eval), "unexpected trailing tokens");
        return 0;
    }
    return value;
}

static int rs_cfg_eval_attribute(RsLexer *lex) {
    RsCfgEval eval = {.lex = lex};
    if (!cfg_match_kind(&eval, RS_TOK_LPAREN)) {
        cfg_fail_at(&eval, cfg_peek(&eval), "expected '(' after cfg");
        return 0;
    }
    int value = cfg_eval_expr(&eval);
    if (eval.failed) return 0;
    (void)cfg_match_kind(&eval, RS_TOK_COMMA);
    if (!cfg_match_kind(&eval, RS_TOK_RPAREN)) {
        cfg_fail_at(&eval, cfg_peek(&eval), "expected ')'");
        return 0;
    }
    if (lex->cur.kind != RS_TOK_RBRACKET) {
        cfg_fail_at(&eval, cfg_peek(&eval), "unexpected trailing tokens");
        return 0;
    }
    return value;
}
