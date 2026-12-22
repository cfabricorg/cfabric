/* Rust `#[cfg(...)]` flags and expression evaluation. Included by parse.c. */

#define RS_CFG_MAX_SPECS 64

typedef struct {
    char key[40];
    char value[128];
    int has_value;
} RsCfgSpec;

static RsCfgSpec s_cfg_specs[RS_CFG_MAX_SPECS];
static int s_cfg_count;
static int s_cfg_test_mode;

void rs_set_test_mode(int enabled) {
    s_cfg_test_mode = enabled ? 1 : 0;
}

void rs_set_cfg_specs(const char *const *specs, size_t count) {
    s_cfg_count = 0;
    for (size_t i = 0; i < count && s_cfg_count < RS_CFG_MAX_SPECS; i++) {
        const char *spec = specs[i];
        if (!spec) continue;
        while (*spec == ' ' || *spec == '\t') spec++;
        if (!*spec) continue;
        const char *eq = strchr(spec, '=');
        size_t klen = eq ? (size_t)(eq - spec) : strlen(spec);
        while (klen > 0 && (spec[klen - 1] == ' ' || spec[klen - 1] == '\t'))
            klen--;
        RsCfgSpec *dst = &s_cfg_specs[s_cfg_count++];
        memset(dst, 0, sizeof(*dst));
        if (klen >= sizeof(dst->key)) klen = sizeof(dst->key) - 1;
        memcpy(dst->key, spec, klen);
        dst->key[klen] = '\0';
        if (eq) {
            const char *val = eq + 1;
            while (*val == ' ' || *val == '\t') val++;
            size_t vlen = strlen(val);
            while (vlen > 0 && (val[vlen - 1] == ' ' || val[vlen - 1] == '\t'))
                vlen--;
            if (vlen >= 2 && val[0] == '"' && val[vlen - 1] == '"') {
                val++;
                vlen -= 2;
            }
            if (vlen >= sizeof(dst->value)) vlen = sizeof(dst->value) - 1;
            memcpy(dst->value, val, vlen);
            dst->value[vlen] = '\0';
            dst->has_value = 1;
        }
    }
}

static int rs_cfg_value_eq(const char *value, size_t vlen,
                           const char *expected) {
    if (!value || !expected) return 0;
    size_t elen = strlen(expected);
    return elen == vlen && memcmp(value, expected, vlen) == 0;
}

static int rs_cfg_builtin_match(const char *key, size_t klen,
                                const char *value, size_t vlen,
                                int has_value) {
    const char *os = "unknown";
    const char *family = "unix";
    const char *arch = "unknown";
    const char *env = "";
    const char *vendor = "unknown";
    const char *endian = "little";
#if defined(_WIN32)
    os = "windows";
    family = "windows";
    env = "msvc";
#elif defined(__APPLE__)
    os = "macos";
    vendor = "apple";
#elif defined(__linux__)
    os = "linux";
    env = "gnu";
#elif defined(__FreeBSD__)
    os = "freebsd";
#elif defined(__unix__)
    os = "unix";
#endif
#if defined(__aarch64__) || defined(__arm64__)
    arch = "aarch64";
#elif defined(__x86_64__) || defined(_M_X64)
    arch = "x86_64";
#elif defined(__i386__) || defined(_M_IX86)
    arch = "x86";
#elif defined(__arm__)
    arch = "arm";
#elif defined(__riscv) && (__riscv_xlen == 64)
    arch = "riscv64";
#endif
#if defined(__BYTE_ORDER__) && defined(__ORDER_BIG_ENDIAN__) && \
    __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    endian = "big";
#endif
    int ptr_width = 64;
#if defined(__LP64__) || defined(_LP64) || defined(_WIN64) || \
    defined(__aarch64__) || defined(__x86_64__) || defined(__riscv) && __riscv_xlen == 64
    ptr_width = 64;
#else
    ptr_width = 32;
#endif
    if (!has_value) {
        if (klen == 4 && memcmp(key, "unix", 4) == 0)
            return strcmp(family, "unix") == 0;
        if (klen == 7 && memcmp(key, "windows", 7) == 0)
            return strcmp(family, "windows") == 0;
        if (klen == 16 && memcmp(key, "debug_assertions", 16) == 0)
            return 0;
        /* target_feature keys are rarely queried without a value. */
        return 0;
    }
    if (klen == 9 && memcmp(key, "target_os", 9) == 0)
        return rs_cfg_value_eq(value, vlen, os);
    if (klen == 13 && memcmp(key, "target_family", 13) == 0)
        return rs_cfg_value_eq(value, vlen, family);
    if (klen == 11 && memcmp(key, "target_arch", 11) == 0)
        return rs_cfg_value_eq(value, vlen, arch);
    if (klen == 10 && memcmp(key, "target_env", 10) == 0)
        return rs_cfg_value_eq(value, vlen, env);
    if (klen == 13 && memcmp(key, "target_vendor", 13) == 0)
        return rs_cfg_value_eq(value, vlen, vendor);
    if (klen == 13 && memcmp(key, "target_endian", 13) == 0)
        return rs_cfg_value_eq(value, vlen, endian);
    if (klen == 14 && memcmp(key, "target_feature", 14) == 0) {
        if (strcmp(arch, "aarch64") == 0)
            return rs_cfg_value_eq(value, vlen, "neon") ||
                   rs_cfg_value_eq(value, vlen, "fp") ||
                   rs_cfg_value_eq(value, vlen, "asimd");
        if (strcmp(arch, "x86_64") == 0)
            return rs_cfg_value_eq(value, vlen, "sse2");
        return 0;
    }
    if (klen == 20 && memcmp(key, "target_pointer_width", 20) == 0)
        return (ptr_width == 64 && rs_cfg_value_eq(value, vlen, "64")) ||
               (ptr_width == 32 && rs_cfg_value_eq(value, vlen, "32"));
    if (klen == 17 && memcmp(key, "target_has_atomic", 17) == 0) {
        if (rs_cfg_value_eq(value, vlen, "ptr")) return 1;
        if (rs_cfg_value_eq(value, vlen, "8")) return 1;
        if (rs_cfg_value_eq(value, vlen, "16")) return 1;
        if (rs_cfg_value_eq(value, vlen, "32")) return 1;
        if (rs_cfg_value_eq(value, vlen, "64")) return ptr_width >= 64;
        return 0;
    }
    if (klen == 5 && memcmp(key, "panic", 5) == 0)
        return rs_cfg_value_eq(value, vlen, "unwind");
    return 0;
}

static int rs_cfg_match(const char *key, size_t klen, const char *value,
                        size_t vlen, int has_value) {
    /* `test` is enabled by the test harness build. */
    if (!has_value && klen == 4 && memcmp(key, "test", 4) == 0 &&
        s_cfg_test_mode)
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
    return rs_cfg_builtin_match(key, klen, value, vlen, has_value);
}

typedef struct {
    const RsTok *toks;
    size_t count;
    size_t pos;
    int failed;
} RsCfgEval;

static const RsTok *cfg_peek(const RsCfgEval *e) {
    return e->pos < e->count ? &e->toks[e->pos] : NULL;
}

static void cfg_advance(RsCfgEval *e) {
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
    if (tok->text_len == 3 && memcmp(tok->text, "not", 3) == 0) {
        cfg_advance(e);
        if (!cfg_match_kind(e, RS_TOK_LPAREN)) {
            cfg_fail_at(e, cfg_peek(e), "expected '(' after not");
            return 0;
        }
        int value = cfg_eval_expr(e);
        if (!cfg_match_kind(e, RS_TOK_RPAREN)) {
            cfg_fail_at(e, cfg_peek(e), "expected ')' after not");
            return 0;
        }
        return !value;
    }
    if (tok->text_len == 3 && memcmp(tok->text, "all", 3) == 0) {
        cfg_advance(e);
        return cfg_eval_list(e, 1);
    }
    if (tok->text_len == 3 && memcmp(tok->text, "any", 3) == 0) {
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
