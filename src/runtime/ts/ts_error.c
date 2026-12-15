void __cf_ts_throw_error(const CfTsString *message) {
    size_t i;
    char utf8[5];
    fprintf(stderr, "cfabric: TypeScript: Error: ");
    for (i = 0; i < message->length; i++) {
        uint32_t c = message->text[i];
        if (c >= 0xd800 && c < 0xdc00 && i + 1 < message->length) {
            uint32_t low = message->text[i + 1];
            if (low >= 0xdc00 && low < 0xe000) {
                c = 0x10000 + ((c - 0xd800) << 10) + low - 0xdc00;
                i++;
            }
        }
        if (c >= 0xd800 && c < 0xe000) c = 0xfffd;
        utf8[cf_ts_core_utf8(utf8, c)] = 0;
        fprintf(stderr, "%s", utf8);
    }
    fprintf(stderr, "\n");
    exit(1);
}

/* Each protected call owns one guard until it returns, including when a
 * deeper callee raises. Synchronous TS execution has no interleaved tasks. */
static size_t cf_ts_guard_depth;
static CfTsAny *cf_ts_exception;

void __cf_ts_guard(void) {
    cf_ts_guard_depth++;
}

bool __cf_ts_pending(bool guarded) {
    if (guarded) cf_ts_guard_depth--;
    return cf_ts_exception != 0;
}

/* Transfer ownership from the throw site to the nearest catch binding. */
void __cf_ts_raise(CfTsAny *value, bool local) {
    if (!local && !cf_ts_guard_depth) {
        if (value->tag == CF_TS_OBJECT) {
            CfTsString *key = cf_ts_new_string(7);
            size_t i;
            for (i = 0; i < 7; i++) key->text[i] = "message"[i];
            value = cf_ts_core_get_property(value, key);
        }
        if (value->tag == CF_TS_STRING) __cf_ts_throw_error(value->as.string);
        cf_ts_core_error("uncaught exception");
    }
    cf_ts_exception = value;
}

CfTsAny *__cf_ts_catch(void) {
    CfTsAny *value = cf_ts_exception;
    cf_ts_exception = 0;
    return value;
}
