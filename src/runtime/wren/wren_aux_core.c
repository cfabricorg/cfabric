/* Shared CFabric Wren-native auxiliary CORE runtime.
 *
 * Moves loop-heavy, non-inlined sequence helpers out of the generated user
 * translation unit into CF_RT_GROUP_WREN so large Wren programs stay well
 * below the single-unit 64K IR node limit (MAX_NODES = 65534).
 *
 * Callers bind a small WrnAuxHooks table once at startup via
 * cfrt_wren_bind(); all values cross the boundary as 8-byte NaN-boxed
 * uint64_t (WrnVal) with zero struct layout coupling. */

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
} WrnAuxHooks;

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
