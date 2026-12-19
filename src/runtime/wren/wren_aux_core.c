/* Shared CFabric Wren-native auxiliary CORE runtime.
 *
 * Moves loop-heavy, non-inlined sequence helpers out of the generated user
 * translation unit into CF_RT_GROUP_WREN so large Wren programs stay well
 * below the single-unit 64K IR node limit (MAX_NODES = 65534).
 *
 * Callers bind a small WrnAuxHooks table once at startup via
 * cfrt_wren_bind(); all values cross the boundary as 8-byte NaN-boxed
 * uint64_t (WrnVal) with zero struct layout coupling. */

/* The x86-64 image writer can compile the program and CORE together. */
#ifndef WRN_AUX_HOOKS_DEFINED
#define WRN_AUX_HOOKS_DEFINED
typedef struct WrnAuxHooks {
    void (*fail)(const char *msg);
    uint64_t (*iterate)(uint64_t seq, uint64_t iter);
    uint64_t (*iterator_value)(uint64_t seq, uint64_t iter);
    uint64_t (*call_fn)(uint64_t recv, int argc, uint64_t *args);
    int (*truthy)(uint64_t v);
    uint64_t (*eq)(uint64_t a, uint64_t b);
    uint64_t (*add)(uint64_t a, uint64_t b);
    uint64_t (*to_string)(uint64_t v);
    uint64_t (*str)(const char *s);
    int (*is_str)(uint64_t v);
    uint64_t (*list_new)(int count, uint64_t *items);
    uint64_t (*list_add)(uint64_t list, uint64_t value);
    size_t (*root_top)(void);
    void (*root_push)(uint64_t *slot);
    void (*root_pop_to)(size_t base);
    const char *(*str_chars)(uint64_t v, size_t *out_len);
    uint64_t (*str_slice)(uint64_t recv, double start, double end, int inclusive);
    uint64_t (*str_find)(const char *hay, uint64_t hlen, const char *needle, uint64_t nlen);
    int (*utf8_decode)(const char *s, uint64_t len);
    int (*str_cp_num)(uint64_t recv, int idx);
    uint64_t (*add_slow)(uint64_t a, uint64_t b);
    int (*list_count)(uint64_t list);
    uint64_t (*list_get)(uint64_t list, int idx);
    void (*list_set)(uint64_t list, int idx, uint64_t value);
    int (*is_fn)(uint64_t v);
} WrnAuxHooks;
#endif

#define WRN_AUX_NULL  0x7ffc000000000001ULL
#define WRN_AUX_FALSE 0x7ffc000000000002ULL
#define WRN_AUX_TRUE  0x7ffc000000000003ULL

static const WrnAuxHooks *g_wrn_aux = 0;

void cfrt_wren_bind(const void *hooks) {
    g_wrn_aux = (const WrnAuxHooks *)hooks;
}

uint64_t cfrt_wren_seq_to_list(uint64_t seq) {
    const WrnAuxHooks *h = g_wrn_aux;
    uint64_t result = h->list_new(0, 0);
    size_t base = h->root_top();
    h->root_push(&result);
    uint64_t it = WRN_AUX_NULL;
    for (;;) {
        it = h->iterate(seq, it);
        if (!h->truthy(it)) break;
        uint64_t v = h->iterator_value(seq, it);
        size_t vb = h->root_top();
        h->root_push(&v);
        h->list_add(result, v);
        h->root_pop_to(vb);
    }
    h->root_pop_to(base);
    return result;
}

uint64_t cfrt_wren_seq_each(uint64_t seq, uint64_t fn) {
    const WrnAuxHooks *h = g_wrn_aux;
    uint64_t it = WRN_AUX_NULL;
    for (;;) {
        it = h->iterate(seq, it);
        if (!h->truthy(it)) break;
        uint64_t v = h->iterator_value(seq, it);
        uint64_t args[1];
        args[0] = v;
        (void)h->call_fn(fn, 1, args);
    }
    return WRN_AUX_NULL;
}

uint64_t cfrt_wren_seq_all(uint64_t seq, uint64_t fn) {
    const WrnAuxHooks *h = g_wrn_aux;
    uint64_t it = WRN_AUX_NULL;
    uint64_t last = WRN_AUX_TRUE;
    for (;;) {
        it = h->iterate(seq, it);
        if (!h->truthy(it)) break;
        uint64_t v = h->iterator_value(seq, it);
        uint64_t args[1];
        args[0] = v;
        uint64_t r = h->call_fn(fn, 1, args);
        if (!h->truthy(r)) return r;
        last = r;
    }
    return last;
}

uint64_t cfrt_wren_seq_any(uint64_t seq, uint64_t fn) {
    const WrnAuxHooks *h = g_wrn_aux;
    uint64_t it = WRN_AUX_NULL;
    uint64_t last = WRN_AUX_FALSE;
    for (;;) {
        it = h->iterate(seq, it);
        if (!h->truthy(it)) break;
        uint64_t v = h->iterator_value(seq, it);
        uint64_t args[1];
        args[0] = v;
        uint64_t r = h->call_fn(fn, 1, args);
        if (h->truthy(r)) return r;
        last = r;
    }
    return last;
}

int cfrt_wren_seq_count_all(uint64_t seq) {
    const WrnAuxHooks *h = g_wrn_aux;
    int n = 0;
    uint64_t it = WRN_AUX_NULL;
    for (;;) {
        it = h->iterate(seq, it);
        if (!h->truthy(it)) break;
        (void)h->iterator_value(seq, it);
        n = n + 1;
    }
    return n;
}

int cfrt_wren_seq_count_fn(uint64_t seq, uint64_t fn) {
    const WrnAuxHooks *h = g_wrn_aux;
    int n = 0;
    uint64_t it = WRN_AUX_NULL;
    for (;;) {
        it = h->iterate(seq, it);
        if (!h->truthy(it)) break;
        uint64_t v = h->iterator_value(seq, it);
        uint64_t args[1];
        args[0] = v;
        if (h->truthy(h->call_fn(fn, 1, args))) n = n + 1;
    }
    return n;
}

int cfrt_wren_seq_contains(uint64_t seq, uint64_t value) {
    const WrnAuxHooks *h = g_wrn_aux;
    uint64_t it = WRN_AUX_NULL;
    for (;;) {
        it = h->iterate(seq, it);
        if (!h->truthy(it)) break;
        uint64_t v = h->iterator_value(seq, it);
        if (h->truthy(h->eq(v, value))) return 1;
    }
    return 0;
}

uint64_t cfrt_wren_seq_reduce1(uint64_t seq, uint64_t fn) {
    const WrnAuxHooks *h = g_wrn_aux;
    uint64_t it = h->iterate(seq, WRN_AUX_NULL);
    if (!h->truthy(it)) h->fail("Can't reduce an empty sequence.");
    uint64_t acc = h->iterator_value(seq, it);
    size_t base = h->root_top();
    h->root_push(&acc);
    for (;;) {
        it = h->iterate(seq, it);
        if (!h->truthy(it)) break;
        uint64_t v = h->iterator_value(seq, it);
        uint64_t args[2];
        args[0] = acc;
        args[1] = v;
        acc = h->call_fn(fn, 2, args);
    }
    h->root_pop_to(base);
    return acc;
}

uint64_t cfrt_wren_seq_reduce2(uint64_t seq, uint64_t seed, uint64_t fn) {
    const WrnAuxHooks *h = g_wrn_aux;
    uint64_t acc = seed;
    size_t base = h->root_top();
    h->root_push(&acc);
    uint64_t it = WRN_AUX_NULL;
    for (;;) {
        it = h->iterate(seq, it);
        if (!h->truthy(it)) break;
        uint64_t v = h->iterator_value(seq, it);
        uint64_t args[2];
        args[0] = acc;
        args[1] = v;
        acc = h->call_fn(fn, 2, args);
    }
    h->root_pop_to(base);
    return acc;
}

uint64_t cfrt_wren_seq_join(uint64_t seq, uint64_t sep) {
    const WrnAuxHooks *h = g_wrn_aux;
    if (!h->is_str(sep)) h->fail("Right operand must be a string.");
    uint64_t result = h->str("");
    size_t base = h->root_top();
    h->root_push(&result);
    h->root_push(&sep);
    int first = 1;
    uint64_t it = WRN_AUX_NULL;
    for (;;) {
        it = h->iterate(seq, it);
        if (!h->truthy(it)) break;
        uint64_t v = h->iterator_value(seq, it);
        size_t vb = h->root_top();
        h->root_push(&v);
        if (!first) result = h->add(result, sep);
        first = 0;
        uint64_t s = h->to_string(v);
        size_t sb = h->root_top();
        h->root_push(&s);
        result = h->add(result, s);
        h->root_pop_to(sb);
        h->root_pop_to(vb);
    }
    h->root_pop_to(base);
    return result;
}

uint64_t cfrt_wren_str_split(uint64_t recv, uint64_t delim) {
    const WrnAuxHooks *h = g_wrn_aux;
    size_t dlen = 0;
    const char *dchars = 0;
    if (h->is_str(delim)) dchars = h->str_chars(delim, &dlen);
    if (!dchars || dlen == 0)
        h->fail("Delimiter must be a non-empty string.");
    uint64_t result = WRN_AUX_NULL;
    size_t base = h->root_top();
    h->root_push(&recv);
    h->root_push(&delim);
    h->root_push(&result);
    size_t size = 0;
    const char *schars = h->str_chars(recv, &size);
    result = h->list_new(0, 0);
    size_t last = 0;
    while (last < size) {
        uint64_t idx = h->str_find(schars + last, (uint64_t)(size - last),
                                   dchars, (uint64_t)dlen);
        if (idx == ~(uint64_t)0) break;
        size_t at = last + (size_t)idx;
        uint64_t piece = h->str_slice(recv, (double)last, (double)at, 0);
        size_t pb = h->root_top();
        h->root_push(&piece);
        h->list_add(result, piece);
        h->root_pop_to(pb);
        last = at + dlen;
    }
    uint64_t tail = last < size ? h->str_slice(recv, (double)last, -1.0, 1) : h->str("");
    size_t tb = h->root_top();
    h->root_push(&tail);
    h->list_add(result, tail);
    h->root_pop_to(tb);
    h->root_pop_to(base);
    return result;
}

uint64_t cfrt_wren_str_replace(uint64_t recv, uint64_t fromv, uint64_t tov) {
    const WrnAuxHooks *h = g_wrn_aux;
    size_t flen = 0;
    const char *fchars = 0;
    if (h->is_str(fromv)) fchars = h->str_chars(fromv, &flen);
    if (!fchars || flen == 0)
        h->fail("From must be a non-empty string.");
    if (!h->is_str(tov))
        h->fail("To must be a string.");
    uint64_t result = WRN_AUX_NULL;
    size_t base = h->root_top();
    h->root_push(&recv);
    h->root_push(&fromv);
    h->root_push(&tov);
    h->root_push(&result);
    size_t size = 0;
    const char *schars = h->str_chars(recv, &size);
    result = h->str("");
    size_t last = 0;
    while (last < size) {
        uint64_t idx = h->str_find(schars + last, (uint64_t)(size - last),
                                   fchars, (uint64_t)flen);
        if (idx == ~(uint64_t)0) break;
        size_t at = last + (size_t)idx;
        uint64_t piece = h->str_slice(recv, (double)last, (double)at, 0);
        size_t pb = h->root_top();
        h->root_push(&piece);
        result = h->add_slow(result, piece);
        h->root_pop_to(pb);
        result = h->add_slow(result, tov);
        last = at + flen;
    }
    if (last < size) {
        uint64_t tail = h->str_slice(recv, (double)last, -1.0, 1);
        size_t tb = h->root_top();
        h->root_push(&tail);
        result = h->add_slow(result, tail);
        h->root_pop_to(tb);
    }
    h->root_pop_to(base);
    return result;
}

static int wrn_aux_trim_has(const WrnAuxHooks *h, const char *chars, size_t length, int cp) {
    if (length == 0) return 0;
    size_t i = 0;
    for (;;) {
        int v = h->utf8_decode(chars + i, (uint64_t)(length - i));
        if (v == cp) return 1;
        i++;
        while (i < length && (((unsigned char)chars[i] & 0xc0u) == 0x80u)) i++;
        if (i >= length) return 0;
    }
}

uint64_t cfrt_wren_str_trim(uint64_t recv, const char *chars, size_t charlen, int flags) {
    int do_start = flags & 1;
    int do_end = flags & 2;
    const WrnAuxHooks *h = g_wrn_aux;
    size_t base = h->root_top();
    h->root_push(&recv);
    size_t slen = 0;
    const char *schars = h->str_chars(recv, &slen);
    int start = 0;
    if (do_start) {
        if (slen == 0) {
            h->root_pop_to(base);
            return h->str("");
        }
        size_t idx = 0;
        for (;;) {
            int cp = h->str_cp_num(recv, (int)idx);
            if (!wrn_aux_trim_has(h, chars, charlen, cp)) break;
            idx++;
            while (idx < slen && (((unsigned char)schars[idx] & 0xc0u) == 0x80u)) idx++;
            if (idx >= slen) {
                h->root_pop_to(base);
                return h->str("");
            }
        }
        start = (int)idx;
    }
    int end = -1;
    if (do_end) {
        end = (int)slen - 1;
        while (end >= start) {
            int cp = h->str_cp_num(recv, end);
            if (cp != -1 && !wrn_aux_trim_has(h, chars, charlen, cp)) break;
            end--;
        }
        if (end < start) {
            h->root_pop_to(base);
            return h->str("");
        }
    }
    uint64_t out = h->str_slice(recv, (double)start, (double)end, 1);
    h->root_pop_to(base);
    return out;
}

void cfrt_wren_list_sort(uint64_t recv, uint64_t comparer) {
    const WrnAuxHooks *h = g_wrn_aux;
    int count = h->list_count(recv);
    for (int i = 1; i < count; i++) {
        uint64_t value = h->list_get(recv, i);
        int j = i - 1;
        while (j >= 0) {
            uint64_t r;
            if (h->is_fn(comparer)) {
                uint64_t args[2];
                args[0] = value;
                args[1] = h->list_get(recv, j);
                r = h->call_fn(comparer, 2, args);
            } else {
                h->fail("Comparer must be a function.");
                r = WRN_AUX_FALSE;
            }
            if (!h->truthy(r)) break;
            h->list_set(recv, j + 1, h->list_get(recv, j));
            j = j - 1;
        }
        h->list_set(recv, j + 1, value);
    }
}
