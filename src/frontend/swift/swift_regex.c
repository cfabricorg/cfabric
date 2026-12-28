#include "swift_internal.h"
#include "cf_str.h"
#include "re_dfa_pack.h"

/* The same literal can be used as a search, prefix or whole match. Share
 * the read-only rows between uses with the same anchoring constraints. */
static uint16_t sw_regex_table(SwiftParser *p, const CfReDfa *d, int type) {
    char name[64];
    snprintf(name, sizeof(name), "__cf_swift_regex_%d_%d%d", type, d->anchored, d->end);
    for (unsigned i = 0; i < g_cf.global_count; i++)
        if (!strcmp(g_cf.globals[i].name, name)) return sw_glob_addr(g_cf.globals[i].data_off);
    uint32_t bytes = (uint32_t)cf_re_ascii_size(d);
    uint32_t size = (bytes + 7) & ~7u;
    uint32_t off = sw_global_alloc(p, name, size, 8, (CType){.base = TY_U8});
    cf_re_pack_ascii((uint8_t *)g_cf.data_arena + off, d);
    memset(g_cf.data_arena + off + bytes, 0, size - bytes);
    /* JIT and RTL read the arena. Object writers use initializer records. */
    for (uint32_t i = 0; i < size; i += 8) {
        int64_t word;
        memcpy(&word, g_cf.data_arena + off + i, 8);
        if (word) cf_record_global_initializer((GlobalInit){.data_off = off + i,
            .mem_kind = MEM_I64, .sym_kind = INIT_VALUE, .val = word});
    }
    return sw_glob_addr(off);
}

static uint16_t sw_regex_byte(uint16_t base, uint16_t index, int offset) {
    uint16_t addr = sw_node(OP_ADD, FLAG_PURE, 0, base, index, WIRE_NONE, 0);
    return sw_node(OP_MEM_LD, FLAG_PURE, MEM_AUX(MEM_U8, 0), addr, WIRE_NONE, WIRE_NONE, offset);
}

/* Swift stores an ASCII character per word. Read the counted input in
 * place, including embedded zeroes, and stop on a dead or accepting state.
 * With an end constraint even accepting states must continue to the end. */
static SwVal sw_regex_dfa(SwiftParser *p, SwVal text, int type, const CfReDfa *d, int line) {
    unsigned state = sw_new_slot(p->core), index = sw_new_slot(p->core);
    uint32_t loop = cf_new_label(line), done = cf_new_label(line);
    uint16_t table = sw_regex_table(p, d, type);
    sw_write_slot(state, sw_const(d->initial));
    sw_write_slot(index, sw_const(0));
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
    uint16_t s = sw_read_slot(state), i = sw_read_slot(index);
    uint16_t more = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, i, text.w[1], WIRE_NONE, 0);
    sw_node(OP_BRZ, 0, 0, more, WIRE_NONE, WIRE_NONE, done);
    if (d->anchored) sw_node(OP_BRZ, 0, 0, s, WIRE_NONE, WIRE_NONE, done);
    if (d->end) {
        s = sw_node(OP_AND, FLAG_PURE, 0, s, sw_const(127), WIRE_NONE, 0);
    } else {
        uint16_t hit = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_GE, s, sw_const(128), WIRE_NONE, 0);
        sw_node(OP_BRNZ, 0, 0, hit, WIRE_NONE, WIRE_NONE, done);
    }
    uint16_t addr = sw_array_elem_addr(p, text.w[0], i, line);
    uint16_t ch = sw_node(OP_MEM_LD, FLAG_PURE, sw_mem_aux_i64(), addr, WIRE_NONE, WIRE_NONE, 0);
    /* The compact transition map has exactly 128 ASCII columns. */
    if (p->has_utf8) {
        uint16_t ascii = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, ch, sw_const(128), WIRE_NONE, 0);
        uint32_t consume = cf_new_label(line);
        sw_node(OP_BRNZ, 0, 0, ascii, WIRE_NONE, WIRE_NONE, consume);
        sw_write_slot(state, sw_const(d->anchored ? 0 : d->initial));
        sw_write_slot(index, sw_node(OP_ADD, FLAG_PURE, 0, i, sw_const(1), WIRE_NONE, 0));
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, consume);
    }
    uint16_t col = sw_regex_byte(table, ch, 0);
    uint16_t row = sw_node(OP_MUL, FLAG_PURE, 0, s, sw_const(d->width), WIRE_NONE, 0);
    uint16_t cell = sw_node(OP_ADD, FLAG_PURE, 0, row, col, WIRE_NONE, 0);
    sw_write_slot(state, sw_regex_byte(table, cell, 128));
    sw_write_slot(index, sw_node(OP_ADD, FLAG_PURE, 0, i, sw_const(1), WIRE_NONE, 0));
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    uint16_t result = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_GE,
                              sw_read_slot(state), sw_const(128), WIRE_NONE, 0);
    return (SwVal){.type = SW_TYPE_BOOL, .n = 1, .w = {result}};
}

static bool sw_regex_compile(const char *pattern, size_t len, unsigned mode, int line,
                             CfReDfa *d, CfReLiteral *lit, char *scratch) {
    bool fold = CF_STR_PREFIX_LIT(pattern, len, "(?i)");
    if (fold) { pattern += 4; len -= 4; }
    if (!fold && cf_re_literal_bytes(lit, pattern, len, len <= SW_MAX_STRING ? scratch : NULL))
        return false;
    const char *error = cf_re_compile_ex(d, pattern, len, fold, CF_RE_SWIFT | mode);
    if (error) sw_die(line, "invalid or unsupported regex: %s", error);
    return true;
}

/* Preserve the source range through let bindings without allocating a runtime
 * Regex. Diagnose malformed literals even if the binding is never used. */
SwVal sw_regex_literal(SwiftParser *p, SwToken token) {
    const char *pattern = p->lex.src + token.raw_pos;
    int len = (int)token.value;
    for (int i = 0; i < p->type_count; i++) {
        const SwType *t = &p->types[i];
        if (t->kind == SW_T_REGEX && t->inner == len && !memcmp(pattern, p->lex.src + t->ref, len))
            return (SwVal){.type = i};
    }
    CfReLiteral lit;
    char scratch[SW_MAX_STRING + 1];
    sw_regex_compile(pattern, len, 0, token.line, NULL, &lit, scratch);
    return (SwVal){.type = sw_type_intern(p, SW_T_REGEX, token.raw_pos, len)};
}

static SwVal sw_regex_search(SwiftParser *p, SwVal text, int type, unsigned mode, int line) {
    const SwType *regex = &p->types[type];
    CfReDfa d;
    CfReLiteral lit;
    char scratch[SW_MAX_STRING + 1];
    if (!sw_regex_compile(p->lex.src + regex->ref, regex->inner, mode, line, &d, &lit, scratch)) {
        if (lit.len > SW_MAX_STRING)
            return (SwVal){.type = SW_TYPE_BOOL, .n = 1, .w = {sw_const(0)}};
        SwVal needle = sw_string_value(p, lit.text, (int)lit.len, line);
        bool start = lit.anchored || (mode & CF_RE_START);
        bool end = lit.end || (mode & CF_RE_END);
        if (start && end) return sw_string_compare(p, text, needle, "==", line);
        if (start || end) return sw_string_has_affix(p, text, needle, end, line);
        return sw_string_contains(p, text, needle, line);
    }
    return sw_regex_dfa(p, text, type, &d, line);
}

SwVal sw_string_regex(SwiftParser *p, SwVal text, int type, const char *method, int line) {
    if (!strcmp(method, "contains")) return sw_regex_search(p, text, type, 0, line);
    if (!strcmp(method, "starts")) return sw_regex_search(p, text, type, CF_RE_START, line);
    /* A Boolean automaton cannot expose a Match or its captures. */
    int invert = sw_accept_sym(p, "==");
    if ((!invert && !sw_accept_sym(p, "!=")) || p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "nil"))
        sw_die(line, "'%s' requires a comparison with nil", method);
    sw_next(&p->lex);
    unsigned mode = !strcmp(method, "wholeMatch") ? CF_RE_START | CF_RE_END : 0;
    SwVal result = sw_regex_search(p, text, type, mode, line);
    if (invert) result.w[0] = sw_node(OP_LNOT, FLAG_PURE | FLAG_BOOL, 0, result.w[0], WIRE_NONE, WIRE_NONE, 0);
    return result;
}
