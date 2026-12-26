#include "re_dfa_pack.h"

/* A cache hit shares immutable data, never the JS object or lastIndex. */
static uint32_t regexp_offsets[64];

static uint32_t regexp_program(CfStr pattern, bool fold) {
    size_t index = (cf_str_hash(pattern) ^ fold) % 64;
    uint32_t prior = regexp_offsets[index];
    if (prior) {
        const CfTsRegExp *re = (const CfTsRegExp *)(g_cf.str_pool + prior - 1);
        const CfTsString *s = (const CfTsString *)(re + 1);
        if (re->fold == fold && s->length == pattern.len) {
            size_t i = 0;
            while (i < pattern.len && s->text[i] == (unsigned char)pattern.ptr[i]) i++;
            if (i == pattern.len) return prior;
        }
    }

    for (size_t i = 0; i < pattern.len; i++)
        if ((unsigned char)pattern.ptr[i] >= 128) return 0;
    CfReLiteral lit;
    CfReDfa d;
    bool plain = !fold && cf_re_literal(&lit, pattern.ptr, pattern.len);
    if (!plain && cf_re_compile_ex(&d, pattern.ptr, pattern.len, fold, CF_RE_JS)) return 0;
    size_t source_bytes = cf_ts_string_bytes(pattern.len);
    size_t bytes = sizeof(CfTsRegExp) + source_bytes + (plain ? 0 : cf_re_ascii_size(&d));
    uint32_t offset = literal_storage(bytes);
    CfTsRegExp *re = (CfTsRegExp *)(g_cf.str_pool + offset);
    memset(re, 0, sizeof(*re) + source_bytes);
    re->box.tag = CF_TS_BUFFER;
    re->box.as.byte_length = bytes - sizeof(CfTsAny);
    re->fold = fold;
    re->anchored = plain ? lit.anchored : d.anchored;
    re->end = plain ? lit.end : d.end;
    CfTsString *s = (CfTsString *)(re + 1);
    s->length = pattern.len;
    for (size_t i = 0; i < pattern.len; i++) s->text[i] = (unsigned char)pattern.ptr[i];
    if (!plain) {
        re->width = d.width;
        re->initial = d.initial;
        re->min_len = d.min_len;
        re->first_byte = d.first_byte;
        cf_re_pack_ascii((uint8_t *)s + source_bytes, &d);
    }
    return regexp_offsets[index] = offset + 1;
}

/* Evaluate surplus arguments for their side effects before converting the
 * subject. Spread in the first position goes through normal array dispatch. */
static TsValue regexp_test(TsParser *p, TsValue receiver, int line) {
    TsValue subject = p->lex.token.kind == ')' ? empty_value(p, false) : materialize(p, expression(p, 1));
    if (take(p, ',') && p->lex.token.kind != ')') release_value(p, argument_array(p));
    else expect(p, ')', "')' after test argument");
    if (subject.type != TS_TYPE_STRING) {
        subject = coerce(p, line, TS_TYPE_ANY, subject);
        subject = call_builtin_borrow0(p, CF_STR_LIT("__cf_ts_regexp_subject"), TS_TYPE_STRING, &subject, 1);
    }
    bool direct = receiver.type == TS_TYPE_HANDLE;
    TsValue args[] = {subject, receiver};
    CfStr helper = direct ? CF_STR_LIT("__cf_ts_regexp_test") : CF_STR_LIT("__cf_ts_regexp_object_test");
    begin_throwing_call(p);
    TsValue result = call_builtin_borrow0(p, helper, direct ? TY_BOOL : TS_TYPE_ANY, args, 2);
    end_throwing_call(p);
    return result;
}

/* Only boolean searches can discard match positions and capture order.
 * A fresh .test() also needs no RegExp object. */
static TsValue regexp_constant(TsParser *p, TsToken token, CfStr flags) {
    bool fold = cf_str_eq(flags, CF_STR_LIT("i"));
    uint32_t program = 0;
    if (!flags.len || fold) {
        CfStr pattern = cf_str(token.text.ptr + 1, token.text.len - 2);
        if (token.kind != TS_STRING) program = regexp_program(pattern, fold);
        else if (pattern.len <= 1024) {
            /* A constructor string has one extra level of escaping. */
            uint16_t text[1024];
            char bytes[1024];
            size_t n = decode_literal(token, text), i = 0;
            for (; i < n && text[i] < 128; i++) bytes[i] = (char)text[i];
            if (i == n) program = regexp_program(cf_str(bytes, n), fold);
        }
    }
    if (!program) {
        TsValue args[] = {string_literal(p, token), ascii_literal(p, flags)};
        return throwing_builtin(p, CF_STR_LIT("__cf_ts_regexp"), TS_TYPE_ANY, args, 2);
    }
    TsValue code = ts_value(TS_TYPE_HANDLE, string_address(p, program - 1));
    TsLexer look = p->lex;
    if (lex_take(&look, '.') && cf_str_eq(look.token.text, CF_STR_LIT("test")) &&
        lex_take(&look, TS_NAME) && lex_take(&look, '(') && look.token.kind != TS_SPREAD) {
        p->lex = look;
        return regexp_test(p, code, token.line);
    }
    TsValue args[] = {code, ascii_literal(p, flags)};
    return call_builtin(p, CF_STR_LIT("__cf_ts_regexp_compiled"), TS_TYPE_ANY, args, 2);
}

/* Regexps keep their source spelling, including backslashes. */
static TsValue regexp_literal(TsParser *p) {
    TsToken token = p->lex.token;
    CfStr raw = syntax_regexp(&p->lex);
    size_t i = raw.len;
    while (i && raw.ptr[i-1] != '/') i--;
    token.text = cf_str_between(raw.ptr, raw.ptr + i);
    return regexp_constant(p, token, cf_str_between(raw.ptr+i, raw.ptr+raw.len));
}

static TsValue regexp_new(TsParser *p) {
    expect(p, '(', "'(' after RegExp");
    TsLexer look = p->lex;
    TsToken token = look.token;
    if (lex_take(&look, TS_STRING)) {
        CfStr flags = CF_STR_LIT("");
        if (lex_take(&look, ',') && look.token.kind == TS_STRING) {
            flags = cf_str(look.token.text.ptr + 1, look.token.text.len - 2);
            advance(&look);
            lex_take(&look, ',');
        }
        if ((!flags.len || cf_str_eq(flags, CF_STR_LIT("i"))) && lex_take(&look, ')')) {
            p->lex = look;
            return regexp_constant(p, token, flags);
        }
    }
    TsValue args = argument_array(p);
    return throwing_builtin(p, CF_STR_LIT("__cf_ts_regexp_new"), TS_TYPE_ANY, &args, 1);
}

static bool text_method(TsParser *p, TsValue receiver, TsToken method, TsValue *result) {
    static const char *const names[] = {
        "exec", "test", "match", "search", "replace", "replaceAll", "split", "lastIndexOf",
        "substring", "substr", "startsWith", "endsWith", "charCodeAt", "charAt", "concat", "repeat"
    };
    for (unsigned i = 0; i < sizeof(names)/sizeof(*names); i++) {
        if (!cf_str_eq(method.text, cf_str_cstr(names[i]))) continue;
        TsValue args[3];
        args[0] = coerce(p, method.line, TS_TYPE_ANY, receiver);
        if (i == 1 && p->lex.token.kind != TS_SPREAD) {
            *result = regexp_test(p, args[0], method.line);
            return true;
        }
        args[1] = ascii_literal(p, method.text);
        args[2] = argument_array(p);
        CfStr helper = i < 7 ? CF_STR_LIT("__cf_ts_regexp_method") : CF_STR_LIT("__cf_ts_text_method");
        *result = throwing_builtin(p, helper, TS_TYPE_ANY, args, 3);
        return true;
    }
    return false;
}
