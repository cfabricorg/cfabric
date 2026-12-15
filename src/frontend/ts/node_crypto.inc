/* Compile one-shot hash chains without an intermediate JS Hash object. */
enum TsCryptoMethod { CRYPTO_UUID, CRYPTO_HASH };
static const char *const crypto_methods[] = {
    [CRYPTO_UUID] = "randomUUID", [CRYPTO_HASH] = "createHash",
};

static TsValue parse_crypto_call(TsParser *p, uint32_t method, int line) {
    expect(p, '(', "'(' before node:crypto arguments");
    if (method == CRYPTO_UUID) {
        expect(p, ')', "')' after randomUUID");
        return runtime_call(p, CF_STR_LIT("__cf_ts_random_uuid"), TS_TYPE_STRING, NULL, 0);
    }
    CfStr algorithm = string_text(p, "a literal hash algorithm");
    if (!cf_str_eq(algorithm, CF_STR_LIT("sha1")) && !cf_str_eq(algorithm, CF_STR_LIT("SHA1")))
        cf_die(line, "TypeScript: createHash supports only sha1");
    expect(p, ')', "')' after hash algorithm");
    expect(p, '.', "'.update(data)' after createHash");
    expect_word(p, "update");
    expect(p, '(', "'(' before hash input");
    TsValue args[2];
    args[0] = coerce(p, line, TS_TYPE_ANY, expression(p, 1));
    if (take(p, ',') && p->lex.token.kind != ')') utf8_encoding(p);
    expect(p, ')', "')' after hash input");
    expect(p, '.', "'.digest()' after update");
    expect_word(p, "digest");
    expect(p, '(', "'(' before digest encoding");
    if (take(p, ')')) return call_builtin(p, CF_STR_LIT("__cf_ts_sha1"), TS_TYPE_ANY, args, 1);
    if (!cf_str_eq(string_text(p, "a literal digest encoding"), CF_STR_LIT("hex")))
        cf_die(line, "TypeScript: expected hex digest encoding");
    expect(p, ')', "')' after digest encoding");
    TsLexer saved = p->lex;
    bool upper = take(p, '.') && take_word(p, CF_STR_LIT("toUpperCase"));
    if (upper) {
        expect(p, '(', "'(' after toUpperCase");
        expect(p, ')', "')' after toUpperCase");
    } else p->lex = saved;
    args[1] = ts_value(TY_BOOL, constant(p, FLAG_NONNEG | FLAG_BOOL, upper));
    return call_builtin(p, CF_STR_LIT("__cf_ts_sha1_hex"), TS_TYPE_STRING, args, 2);
}
