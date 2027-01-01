#include "swift_internal.h"



/* --- S6e: array members and methods on mutable arrays --------------------- */

SwVal sw_void_value(void) {
    SwVal v;
    memset(&v, 0, sizeof(v));
    v.type = SW_TYPE_VOID;
    v.n = 1;
    v.w[0] = sw_const(0);
    return v;
}



uint16_t sw_field_arena_alloc_words(SwiftParser *p, uint16_t words,
                                            int line) {
    uint32_t off = sw_ensure_field_arena(p);
    uint16_t bytes = sw_node(OP_SHL_IMM, FLAG_PURE, 3, words, WIRE_NONE,
                             WIRE_NONE, 0);
    cf_ir_set_node_bits(bytes, 64, true);
    uint16_t args[3] = {
        sw_glob_addr(off),
        bytes,
        sw_const(SW_FIELD_ARENA_WORDS * 8)
    };
    return sw_cap_call_checked(p, CF_RT_CAP_POOL8_ALLOC, args, 3, line);
}



/* S12: array field/optional receivers get a private writable field-arena
 * block holding the current elements; mutating methods run on that copy and
 * write its pointer/count back to the lvalue. Direct local variables keep
 * their private in-place storage. */
void sw_array_receiver_ok(SwiftParser *p, SwVal v, const char *name,
                                 int line, SwArrayMut *m) {
    memset(m, 0, sizeof(*m));
    if (v.n != 2) sw_die(line, "malformed array value");
    if (!sw_is_array(p, v.type))
        sw_die(line, "array method '%s' requires an array value", name);
    if (!sw_lv_valid(v))
        sw_die(line, "array method '%s' requires an array variable in "
               "the S6e subset", name);
    if (p->in_value_method && !p->in_mutating_method && v.lv_var &&
        !strcmp(v.lv_var->name, "self"))
        sw_die(line, "mutating self in struct/enum methods requires 'mutating'");
    if (sw_lv_direct_local(p, v) && sw_is_array(p, v.lv_var->type)) {
        m->lv = v;
        m->var = v.lv_var;
        m->cow = 0;
        sw_array_forget_capacity(p, m->var);
        return;
    }
    m->lv = v;
    m->cow = 1;
    memset(&m->tmp, 0, sizeof(m->tmp));
    m->tmp.type = v.type;
    m->tmp.n = 2;
    m->tmp.slots[0] = sw_new_slot(p->core);
    m->tmp.slots[1] = sw_new_slot(p->core);
    uint16_t count = v.w[1];
    uint16_t words = sw_node(OP_ADD, FLAG_PURE, 0, count, sw_const(1),
                             WIRE_NONE, 0);
    uint16_t dst = sw_field_arena_alloc_words(p, words, line);
    sw_array_copy_dynamic(p, dst, v.w[0], count, line);
    sw_write_slot(m->tmp.slots[0], dst);
    sw_write_slot(m->tmp.slots[1], count);
    m->var = &m->tmp;
}



void sw_array_mut_commit(SwiftParser *p, SwArrayMut *m, int line) {
    if (!m->cow) return;
    SwVal updated;
    memset(&updated, 0, sizeof(updated));
    updated.type = m->lv.type;
    updated.n = 2;
    updated.w[0] = sw_read_slot(m->tmp.slots[0]);
    updated.w[1] = sw_read_slot(m->tmp.slots[1]);
    sw_lv_store_wires(p, m->lv, updated, line);
}



/* S12: element assignment through a field or optional aggregate lvalue uses
 * the same private field-arena copy as the mutating array methods. */
uint16_t sw_value_array_index(SwiftParser *p, SwVal v, SwVal index, int line) {
    uint16_t i = sw_int_wire(p, index, "array subscript", line);
    uint16_t valid = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, i, v.w[1], WIRE_NONE, 0);
    uint32_t ok = cf_new_label(line);
    sw_node(OP_BRNZ, 0, 0, valid, WIRE_NONE, WIRE_NONE, ok);
    sw_node(OP_BREAKPOINT, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, ok);
    return i;
}

int sw_mutable_receiver(SwiftParser *p, SwVal v) {
    return v.lv_mem || (v.lv_var && (v.lv_var->is_var ||
           (p->in_mutating_method && !strcmp(v.lv_var->name, "self"))));
}

/* AUDIT[BLACK] SWIFT-03 (verified): [Int] subscript write lacks bounds check & let mutability check */
void sw_array_assign_lvalue(SwiftParser *p, SwVal recv, SwVal index,
                                   SwVal value, int line) {
    if (recv.type >= 0 && p->types[recv.type].kind == SW_T_VALUE_ARRAY) {
        if (!sw_mutable_receiver(p, recv)) sw_die(line, "element assignment requires a mutable array");
        int elem = p->types[recv.type].inner;
        SwVal item = sw_copy_aggregate_field(p, sw_convert(p, value, elem, line), elem, line);
        uint16_t pos = sw_value_array_index(p, recv, index, line);
        uint16_t width = sw_const(item.n);
        uint16_t words = sw_node(OP_MUL, FLAG_PURE, 0, recv.w[1], width, WIRE_NONE, 0);
        uint16_t base = sw_field_arena_alloc_words(p, words, line);
        sw_array_copy_dynamic(p, base, recv.w[0], words, line);
        uint16_t off = sw_node(OP_MUL, FLAG_PURE, 0, pos, width, WIRE_NONE, 0);
        uint16_t addr = sw_array_elem_addr(p, base, off, line);
        for (int j = 0; j < item.n; j++)
            sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), addr, WIRE_NONE, item.w[j], j*8);
        SwVal updated = {.type = recv.type, .n = 2, .w = {base, recv.w[1]}};
        sw_lv_store_wires(p, recv, updated, line);
        return;
    }
    if (recv.n != 2 || !sw_is_array(p, recv.type))
        sw_die(line, "subscript requires an array value");
    if (!sw_lv_valid(recv))
        sw_die(line, "array subscript assignment requires a variable or field");
    index = sw_convert(p, index, SW_TYPE_INT, line);
    value = sw_convert(p, value, SW_TYPE_INT, line);
    uint16_t iw = sw_int_wire(p, index, "array subscript", line);
    uint16_t vw = sw_int_wire(p, value, "array element", line);
    int capacity = p->types[recv.type].inner;
    sw_array_check_index(p, capacity, index, line);
    if (sw_lv_direct_local(p, recv) && sw_is_array(p, recv.lv_var->type)) {
        uint16_t base = sw_read_slot(recv.lv_var->slots[0]);
        uint16_t addr = sw_array_elem_addr(p, base, iw, line);
        sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), addr, WIRE_NONE, vw, 0);
        return;
    }
    uint16_t count = recv.w[1];
    uint16_t words = sw_node(OP_ADD, FLAG_PURE, 0, count, sw_const(1),
                             WIRE_NONE, 0);
    uint16_t base = sw_field_arena_alloc_words(p, words, line);
    sw_array_copy_dynamic(p, base, recv.w[0], count, line);
    uint16_t addr = sw_array_elem_addr(p, base, iw, line);
    sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), addr, WIRE_NONE, vw, 0);
    SwVal updated;
    memset(&updated, 0, sizeof(updated));
    updated.type = recv.type;
    updated.n = 2;
    updated.w[0] = base;
    updated.w[1] = count;
    sw_lv_store_wires(p, recv, updated, line);
}



/* A count-changing method invalidates the literal capacity as a static bound
 * for later constant indices and slices. */
void sw_array_forget_capacity(SwiftParser *p, SwVar *v) {
    if (p->types[v->type].inner != 0)
        v->type = sw_type_intern(p, SW_T_ARRAY, SW_TYPE_INT, 0);
}



SwVal sw_array_is_empty(SwiftParser *p, SwVal v, int line) {
    (void)p;
    if (v.n != 2) sw_die(line, "malformed array value");
    SwVal out;
    memset(&out, 0, sizeof(out));
    out.type = SW_TYPE_BOOL;
    out.n = 1;
    out.w[0] = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, v.w[1],
                       sw_const(0), WIRE_NONE, 0);
    return out;
}



/* `first`/`last` are Int?; the payload load sits in a branch so an empty
 * array never forms a negative element address. */
/* Dictionary.Values is a strided view with a key before each payload. */
uint16_t sw_sequence_address(SwiftParser *p, SwVal v, uint16_t index, int width, int line) {
    SwType type = p->types[v.type];
    int keys = type.kind == SW_T_VALUES ? sw_type_nvals(p, type.ref) : 0;
    if (type.kind == SW_T_KEYS) width += sw_type_nvals(p, type.inner);
    uint16_t offset = sw_node(OP_MUL, FLAG_PURE, 0, index, sw_const(width + keys), WIRE_NONE, 0);
    if (keys) offset = sw_node(OP_ADD, FLAG_PURE, 0, offset, sw_const(keys), WIRE_NONE, 0);
    return sw_array_elem_addr(p, v.w[0], offset, line);
}

static int sw_entry_type(SwiftParser *p, SwType dict, int line) {
    int types[] = {dict.ref, dict.inner};
    char labels[][48] = {"key", "value"};
    return sw_tuple_type(p, types, labels, 2, line);
}

SwVal sw_array_first_last(SwiftParser *p, SwVal v, int last, int predicate, int line) {
    if (v.n != 2) sw_die(line, "malformed array value");
    int elem = p->types[v.type].kind == SW_T_DICT ? sw_entry_type(p, p->types[v.type], line) :
               sw_collection_element(p, v.type);
    int width = sw_type_nvals(p, elem);
    if (width >= SW_MAX_WIRES) sw_die(line, "optional element exceeds wire limit");
    uint16_t has, idx;
    if (predicate) {
        SwVal index = sw_array_transform(p, v, last ? SW_LAST_INDEX : SW_FIRST_INDEX, line);
        has = index.w[0];
        idx = index.w[1];
    } else {
        has = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_GT, v.w[1], sw_const(0), WIRE_NONE, 0);
        idx = last ? sw_node(OP_SUB, FLAG_PURE, 0, v.w[1], sw_const(1), WIRE_NONE, 0) : sw_const(0);
    }
    unsigned slots[SW_MAX_WIRES];
    for (int i = 0; i < width; i++) {
        slots[i] = sw_new_slot(p->core);
        sw_write_slot(slots[i], sw_const(0));
    }
    uint32_t done = cf_new_label(line);
    sw_node(OP_BRZ, 0, 0, has, WIRE_NONE, WIRE_NONE, done);
    uint16_t addr = sw_sequence_address(p, v, idx, width, line);
    for (int i = 0; i < width; i++)
        sw_write_slot(slots[i], sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), addr, WIRE_NONE, WIRE_NONE, i*8));
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    SwVal out = {.type = sw_type_intern(p, SW_T_OPTIONAL, 0, elem), .n = width + 1, .w = {has}};
    for (int i = 0; i < width; i++) out.w[i+1] = sw_read_slot(slots[i]);
    return out;
}



/* Stop at the first matching position in traversal order. On exhaustion
 * the cursor itself is out of bounds, including for an empty collection. */
static SwVal sw_index_of(SwiftParser *p, SwVal v, SwVal needle, int reverse, int line) {
    int elem = needle.type;
    int width = sw_type_nvals(p, elem);
    unsigned cursor = sw_new_slot(p->core);
    sw_write_slot(cursor, reverse ? sw_node(OP_SUB, FLAG_PURE, 0, v.w[1], sw_const(1), WIRE_NONE, 0) : sw_const(0));
    uint32_t loop = cf_new_label(line), done = cf_new_label(line);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
    uint16_t idx = sw_read_slot(cursor);
    uint16_t more = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, idx, v.w[1], WIRE_NONE, 0);
    sw_node(OP_BRZ, 0, 0, more, WIRE_NONE, WIRE_NONE, done);
    uint16_t addr = sw_sequence_address(p, v, idx, width, line);
    SwVal candidate = {.type = elem, .n = width};
    for (int j = 0; j < width; j++)
        candidate.w[j] = sw_node(OP_MEM_LD, FLAG_PURE, sw_mem_aux_i64(), addr, WIRE_NONE, WIRE_NONE, 8*j);
    uint16_t eq = sw_equal_value_wire(p, elem, candidate, needle, line);
    sw_node(OP_BRNZ, 0, 0, eq, WIRE_NONE, WIRE_NONE, done);
    sw_write_slot(cursor, sw_node(reverse ? OP_SUB : OP_ADD, FLAG_PURE, 0, idx, sw_const(1), WIRE_NONE, 0));
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    uint16_t pos = sw_read_slot(cursor);
    uint16_t found = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, pos, v.w[1], WIRE_NONE, 0);
    return (SwVal){.type = sw_type_intern(p, SW_T_OPTIONAL, 0, SW_TYPE_INT), .n = 2,
                   .w = {found, sw_node(OP_MUX, FLAG_PURE, 0, pos, sw_const(0), found, 0)}};
}

SwVal sw_array_contains(SwiftParser *p, SwVal v, int line) {
    if (v.n != 2) sw_die(line, "malformed array value");
    SwVal args[64];
    unsigned nargs = 0;
    sw_parse_call_args(p, args, &nargs, line);
    if (nargs != 1)
        sw_die(line, "'contains' expects 1 argument, got %u", nargs);
    int elem = sw_collection_element(p, v.type);
    if (v.byte_literals && args[0].type >= 0 && p->types[args[0].type].kind == SW_T_UINT8)
        elem = args[0].type;
    SwVal needle = sw_convert(p, args[0], elem, line);
    SwVal match = sw_index_of(p, v, needle, 0, line);
    return (SwVal){.type = SW_TYPE_BOOL, .n = 1, .w = {match.w[0]}};
}



/* Typed arrays are immutable snapshots. Publish a new base/count pair
 * only after copying the original prefix and materializing the new item. */
static SwVal sw_inserting_value(SwiftParser *p, SwVal v, int insert, int line) {
    int elem = sw_is_array(p, v.type) ? SW_TYPE_INT : p->types[v.type].inner;
    sw_expect_sym(p, "(");
    if (!insert && p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "contentsOf")) {
        sw_next(&p->lex);
        sw_expect_sym(p, ":");
        SwVal source = sw_typed_expr(p, v.type);
        sw_expect_sym(p, ")");
        if (source.type >= 0 && p->types[source.type].kind == SW_T_VALUE_SLICE)
            source = sw_rebase_slice(p, source, line);
        return sw_binary(p, v, "+", source, line);
    }
    SwVal item = sw_convert(p, sw_typed_expr(p, elem), elem, line);
    uint16_t pos = v.w[1];
    if (insert) {
        sw_expect_sym(p, ",");
        sw_expect_word(p, "at");
        sw_expect_sym(p, ":");
        SwVal extent = v;
        extent.w[1] = sw_node(OP_ADD, FLAG_PURE, 0, pos, sw_const(1), WIRE_NONE, 0);
        pos = sw_value_array_index(p, extent, sw_expr(p, 1), line);
    }
    sw_expect_sym(p, ")");
    item = sw_copy_aggregate_field(p, item, elem, line);
    uint16_t size = sw_node(OP_MUL, FLAG_PURE, 0, v.w[1], sw_const(item.n), WIRE_NONE, 0);
    uint16_t words = sw_node(OP_ADD, FLAG_PURE, 0, size, sw_const(item.n), WIRE_NONE, 0);
    uint16_t base = sw_field_arena_alloc_words(p, words, line);
    uint16_t prefix = insert ? sw_node(OP_MUL, FLAG_PURE, 0, pos, sw_const(item.n), WIRE_NONE, 0) : size;
    sw_array_copy_dynamic(p, base, v.w[0], prefix, line);
    uint16_t addr = sw_array_elem_addr(p, base, prefix, line);
    if (insert) {
        uint16_t suffix = sw_node(OP_SUB, FLAG_PURE, 0, size, prefix, WIRE_NONE, 0);
        sw_array_copy_dynamic(p, sw_array_elem_addr(p, addr, sw_const(item.n), line),
                              sw_array_elem_addr(p, v.w[0], prefix, line), suffix, line);
    }
    for (int j = 0; j < item.n; j++)
        sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), addr, WIRE_NONE, item.w[j], 8 * j);
    SwVal updated = {.type = v.type, .n = 2, .w = {base,
        sw_node(OP_ADD, FLAG_PURE, 0, v.w[1], sw_const(1), WIRE_NONE, 0)}};
    return updated;
}

/* Both levels are immutable snapshots. Replace only the selected pair of
 * words in a fresh outer array, sharing the other rows. */
SwVal sw_nested_array_append(SwiftParser *p, SwVal outer, SwVal row, uint16_t pos, int line) {
    if (!sw_mutable_receiver(p, outer))
        sw_die(line, "nested append requires a mutable array");
    SwVal updated = sw_inserting_value(p, row, 0, line);
    int width = sw_type_nvals(p, p->types[outer.type].inner);
    uint16_t words = sw_node(OP_MUL, FLAG_PURE, 0, outer.w[1], sw_const(width), WIRE_NONE, 0);
    uint16_t base = sw_field_arena_alloc_words(p, words, line);
    sw_array_copy_dynamic(p, base, outer.w[0], words, line);
    uint16_t addr = sw_array_elem_addr(p, base, pos, line);
    for (int i = 0; i < 2; i++)
        sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), addr, WIRE_NONE, updated.w[i], i * 8);
    SwVal result = {.type = outer.type, .n = 2, .w = {base, outer.w[1]}};
    sw_lv_store_wires(p, outer, result, line);
    return sw_void_value();
}

SwVal sw_data_concat(SwiftParser *p, SwVal v, SwVal item, int line) {
    int byte = item.type != v.type;
    uint16_t count = sw_node(OP_ADD, FLAG_PURE, 0, v.w[1], byte ? sw_const(1) : item.w[1], WIRE_NONE, 0);
    uint16_t base = sw_field_arena_alloc_words(p, count, line);
    sw_array_copy_dynamic(p, base, v.w[0], v.w[1], line);
    uint16_t tail = sw_array_elem_addr(p, base, v.w[1], line);
    if (byte) sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), tail, WIRE_NONE, item.w[0], 0);
    else sw_array_copy_dynamic(p, tail, item.w[0], item.w[1], line);
    return (SwVal){.type = v.type, .n = 2, .w = {base, count}};
}

SwVal sw_data_append(SwiftParser *p, SwVal v, int line) {
    if (!sw_mutable_receiver(p, v)) sw_die(line, "Data.append requires mutable storage");
    sw_expect_sym(p, "(");
    int contents = p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "contentsOf");
    if (contents) {
        sw_next(&p->lex);
        sw_expect_sym(p, ":");
    }
    SwVal item = sw_expr(p, 1);
    sw_expect_sym(p, ")");
    if (contents && item.type != v.type) {
        if (item.type < 0 || (p->types[item.type].kind != SW_T_VALUE_ARRAY &&
            p->types[item.type].kind != SW_T_VALUE_SLICE) ||
            p->types[p->types[item.type].inner].kind != SW_T_UINT8)
            sw_die(line, "Data.append(contentsOf:) expects a byte sequence");
        if (item.n == 3) {
            item.w[0] = sw_array_elem_addr(p, item.w[0], item.w[2], line);
            item.w[1] = sw_node(OP_SUB, FLAG_PURE, 0, item.w[1], item.w[2], WIRE_NONE, 0);
        }
        item.type = v.type;
        item.n = 2;
    }
    int byte = item.type == SW_TYPE_INT && item.integer_literal;
    long long n;
    if (byte && (!sw_const_eval(item.w[0], &n, 0) || n < 0 || n > 255))
        sw_die(line, "Data byte must be in 0...255");
    if (item.type >= 0 && p->types[item.type].kind == SW_T_UINT8) byte = 1;
    if (!byte && item.type != v.type) sw_die(line, "Data.append expects Data or a byte literal or UInt8");
    sw_lv_store_wires(p, v, sw_data_concat(p, v, item, line), line);
    return sw_void_value();
}

SwVal sw_value_array_remove(SwiftParser *p, SwVal v, const char *name, int line) {
    if (!sw_mutable_receiver(p, v)) sw_die(line, "remove requires a mutable array");
    sw_expect_sym(p, "(");
    if (!strcmp(name, "popLast")) {
        sw_expect_sym(p, ")");
        SwVal view = v;
        if (p->types[v.type].kind == SW_T_DATA)
            view.type = sw_array_type(p, sw_type_intern(p, SW_T_UINT8, 0, 0), line);
        SwVal last = sw_array_first_last(p, view, 1, 0, line);
        if (sw_managed_type(p, last.type)) {
            sw_retain_value(p, last, line);
            sw_owned_result(p, last, line);
        }
        uint16_t count = sw_node(OP_SUB, FLAG_PURE, 0, v.w[1], last.w[0], WIRE_NONE, 0);
        sw_lv_store_wires(p, v, (SwVal){.type = v.type, .n = 2, .w = {v.w[0], count}}, line);
        return last;
    }
    if (strcmp(name, "remove") && !sw_accept_sym(p, ")")) {
        uint16_t count = sw_int_wire(p, sw_expr(p, 1), name, line);
        sw_expect_sym(p, ")");
        uint16_t valid = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LS, count, v.w[1], WIRE_NONE, 0);
        uint32_t ok = cf_new_label(line);
        sw_node(OP_BRNZ, 0, 0, valid, WIRE_NONE, WIRE_NONE, ok);
        sw_node(OP_BREAKPOINT, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, ok);
        /* The retained window shares immutable storage with earlier snapshots. */
        uint16_t base = v.w[0];
        if (!strcmp(name, "removeFirst")) {
            int width = sw_type_nvals(p, p->types[v.type].inner);
            uint16_t skip = sw_node(OP_MUL, FLAG_PURE, 0, count, sw_const(width), WIRE_NONE, 0);
            base = sw_array_elem_addr(p, base, skip, line);
        }
        uint16_t size = sw_node(OP_SUB, FLAG_PURE, 0, v.w[1], count, WIRE_NONE, 0);
        sw_lv_store_wires(p, v, (SwVal){.type = v.type, .n = 2, .w = {base, size}}, line);
        return sw_void_value();
    }
    SwVal index = {.type = SW_TYPE_INT, .n = 1};
    if (!strcmp(name, "remove")) {
        sw_expect_word(p, "at");
        sw_expect_sym(p, ":");
        index = sw_expr(p, 1);
        sw_expect_sym(p, ")");
    } else if (!strcmp(name, "removeFirst")) index.w[0] = sw_const(0);
    else index.w[0] = sw_node(OP_SUB, FLAG_PURE, 0, v.w[1], sw_const(1), WIRE_NONE, 0);
    uint16_t i = sw_value_array_index(p, v, index, line);
    if (p->types[v.type].kind == SW_T_DATA) {
        uint16_t addr = sw_array_elem_addr(p, v.w[0], i, line);
        uint16_t byte = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), addr, WIRE_NONE, WIRE_NONE, 0);
        sw_lv_store_wires(p, v, (SwVal){.type = v.type, .n = 2, .w = {v.w[0], i}}, line);
        return (SwVal){.type = sw_type_intern(p, SW_T_UINT8, 0, 0), .n = 1, .w = {byte}};
    }
    int elem = p->types[v.type].inner;
    SwVal removed = {.type = elem, .n = sw_type_nvals(p, elem)};
    uint16_t width = sw_const(removed.n);
    uint16_t prefix = sw_node(OP_MUL, FLAG_PURE, 0, i, width, WIRE_NONE, 0);
    uint16_t item = sw_array_elem_addr(p, v.w[0], prefix, line);
    for (int j = 0; j < removed.n; j++)
        removed.w[j] = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), item, WIRE_NONE, WIRE_NONE, j*8);
    if (sw_managed_type(p, elem)) {
        sw_retain_value(p, removed, line);
        sw_owned_result(p, removed, line);
    }
    uint16_t size = sw_node(OP_SUB, FLAG_PURE, 0, v.w[1], sw_const(1), WIRE_NONE, 0);
    uint16_t words = sw_node(OP_MUL, FLAG_PURE, 0, size, width, WIRE_NONE, 0);
    uint16_t base = sw_field_arena_alloc_words(p, sw_node(OP_MUX, FLAG_PURE, 0, words, sw_const(1), size, 0), line);
    sw_array_copy_dynamic(p, base, v.w[0], prefix, line);
    uint16_t suffix = sw_node(OP_SUB, FLAG_PURE, 0, words, prefix, WIRE_NONE, 0);
    sw_array_copy_dynamic(p, sw_array_elem_addr(p, base, prefix, line),
                          sw_array_elem_addr(p, item, width, line), suffix, line);
    SwVal updated = {.type = v.type, .n = 2, .w = {base, size}};
    sw_lv_store_wires(p, v, updated, line);
    return removed;
}

SwVal sw_value_array_insert(SwiftParser *p, SwVal v, int insert, int line) {
    if (!sw_mutable_receiver(p, v))
        sw_die(line, "append requires a mutable local or isolated array field");
    SwVal updated = sw_inserting_value(p, v, insert, line);
    sw_lv_store_wires(p, v, updated, line);
    return sw_void_value();
}

/* AUDIT[RED] SWIFT-09 (source): append drops past 64; insert/removeLast/remove(at:) silently no-op/0 */
SwVal sw_array_append(SwiftParser *p, SwVal v, int line) {
    SwArrayMut m;
    sw_array_receiver_ok(p, v, "append", line, &m);
    SwVal args[64];
    unsigned nargs = 0;
    sw_parse_call_args(p, args, &nargs, line);
    if (nargs != 1)
        sw_die(line, "'append' expects 1 argument, got %u", nargs);
    SwVal item = sw_convert(p, args[0], SW_TYPE_INT, line);
    uint16_t word = sw_int_wire(p, item, "append element", line);
    SwVar *var = m.var;
    uint16_t base = sw_read_slot(var->slots[0]);
    uint16_t count = sw_read_slot(var->slots[1]);
    uint32_t body = cf_new_label(line);
    uint32_t done = cf_new_label(line);
    uint16_t room = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, count,
                            sw_const(SW_MAX_ARRAY), WIRE_NONE, 0);
    sw_node(OP_BRNZ, 0, 0, room, WIRE_NONE, WIRE_NONE, (int32_t)body);
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)body);
    uint16_t addr = sw_array_elem_addr(p, base, count, line);
    sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), addr, WIRE_NONE, word, 0);
    sw_write_slot(var->slots[1], sw_node(OP_ADD, FLAG_PURE, 0, count,
                                         sw_const(1), WIRE_NONE, 0));
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);
    sw_array_mut_commit(p, &m, line);
    return sw_void_value();
}



SwVal sw_array_remove_last(SwiftParser *p, SwVal v, int line) {
    SwArrayMut m;
    sw_array_receiver_ok(p, v, "removeLast", line, &m);
    SwVal args[64];
    unsigned nargs = 0;
    sw_parse_call_args(p, args, &nargs, line);
    if (nargs != 0)
        sw_die(line, "'removeLast' expects no arguments, got %u", nargs);
    SwVar *var = m.var;
    unsigned slot = sw_new_slot(p->core);
    sw_write_slot(slot, sw_const(0));
    uint16_t base = sw_read_slot(var->slots[0]);
    uint16_t count = sw_read_slot(var->slots[1]);
    uint16_t has = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_GT, count,
                           sw_const(0), WIRE_NONE, 0);
    uint32_t body = cf_new_label(line);
    uint32_t done = cf_new_label(line);
    sw_node(OP_BRNZ, 0, 0, has, WIRE_NONE, WIRE_NONE, (int32_t)body);
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)body);
    uint16_t next_count = sw_node(OP_SUB, FLAG_PURE, 0, count, sw_const(1),
                                  WIRE_NONE, 0);
    uint16_t addr = sw_array_elem_addr(p, base, next_count, line);
    uint16_t word = sw_node(OP_MEM_LD, FLAG_PURE, sw_mem_aux_i64(), addr,
                            WIRE_NONE, WIRE_NONE, 0);
    sw_write_slot(slot, word);
    sw_write_slot(var->slots[1], next_count);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);
    sw_array_mut_commit(p, &m, line);
    SwVal out;
    memset(&out, 0, sizeof(out));
    out.type = SW_TYPE_INT;
    out.n = 1;
    out.w[0] = sw_read_slot(slot);
    return out;
}



SwVal sw_array_insert(SwiftParser *p, SwVal v, int line) {
    SwArrayMut m;
    sw_array_receiver_ok(p, v, "insert", line, &m);
    SwVal args[64];
    unsigned nargs = 0;
    sw_parse_call_args(p, args, &nargs, line);
    if (nargs != 2)
        sw_die(line, "'insert' expects 2 arguments, got %u", nargs);
    SwVal item = sw_convert(p, args[0], SW_TYPE_INT, line);
    uint16_t word = sw_int_wire(p, item, "insert element", line);
    SwVal pos = sw_convert(p, args[1], SW_TYPE_INT, line);
    uint16_t idx = sw_int_wire(p, pos, "insert index", line);
    SwVar *var = m.var;
    uint16_t base = sw_read_slot(var->slots[0]);
    uint16_t count = sw_read_slot(var->slots[1]);
    uint32_t shift = cf_new_label(line);
    uint32_t store = cf_new_label(line);
    uint32_t loop = cf_new_label(line);
    uint32_t done = cf_new_label(line);
    uint16_t neg = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, idx,
                           sw_const(0), WIRE_NONE, 0);
    sw_node(OP_BRNZ, 0, 0, neg, WIRE_NONE, WIRE_NONE, (int32_t)done);
    uint16_t over = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_GT, idx,
                            count, WIRE_NONE, 0);
    sw_node(OP_BRNZ, 0, 0, over, WIRE_NONE, WIRE_NONE, (int32_t)done);
    uint16_t full = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_GE, count,
                            sw_const(SW_MAX_ARRAY), WIRE_NONE, 0);
    sw_node(OP_BRNZ, 0, 0, full, WIRE_NONE, WIRE_NONE, (int32_t)done);
    unsigned j_slot = sw_new_slot(p->core);
    sw_write_slot(j_slot, count);
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)loop);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)loop);
    uint16_t j = sw_read_slot(j_slot);
    uint16_t more = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_GT, j, idx,
                            WIRE_NONE, 0);
    sw_node(OP_BRNZ, 0, 0, more, WIRE_NONE, WIRE_NONE, (int32_t)shift);
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)store);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)shift);
    uint16_t prev = sw_node(OP_SUB, FLAG_PURE, 0, j, sw_const(1),
                            WIRE_NONE, 0);
    uint16_t prev_addr = sw_array_elem_addr(p, base, prev, line);
    uint16_t moved = sw_node(OP_MEM_LD, FLAG_PURE, sw_mem_aux_i64(), prev_addr,
                             WIRE_NONE, WIRE_NONE, 0);
    uint16_t dst = sw_array_elem_addr(p, base, j, line);
    sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), dst, WIRE_NONE, moved, 0);
    sw_write_slot(j_slot, prev);
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)loop);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)store);
    uint16_t at = sw_array_elem_addr(p, base, idx, line);
    sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), at, WIRE_NONE, word, 0);
    sw_write_slot(var->slots[1], sw_node(OP_ADD, FLAG_PURE, 0, count,
                                         sw_const(1), WIRE_NONE, 0));
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);
    sw_array_mut_commit(p, &m, line);
    return sw_void_value();
}



SwVal sw_array_remove_at(SwiftParser *p, SwVal v, int line) {
    SwArrayMut m;
    sw_array_receiver_ok(p, v, "remove", line, &m);
    SwVal args[64];
    unsigned nargs = 0;
    sw_parse_call_args(p, args, &nargs, line);
    if (nargs != 1)
        sw_die(line, "'remove(at:)' expects 1 argument, got %u", nargs);
    SwVal pos = sw_convert(p, args[0], SW_TYPE_INT, line);
    uint16_t idx = sw_int_wire(p, pos, "remove index", line);
    SwVar *var = m.var;
    uint16_t base = sw_read_slot(var->slots[0]);
    uint16_t count = sw_read_slot(var->slots[1]);
    unsigned slot = sw_new_slot(p->core);
    sw_write_slot(slot, sw_const(0));
    uint32_t body = cf_new_label(line);
    uint32_t loop = cf_new_label(line);
    uint32_t trim = cf_new_label(line);
    uint32_t done = cf_new_label(line);
    uint16_t neg = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, idx,
                           sw_const(0), WIRE_NONE, 0);
    sw_node(OP_BRNZ, 0, 0, neg, WIRE_NONE, WIRE_NONE, (int32_t)done);
    uint16_t over = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_GE, idx,
                            count, WIRE_NONE, 0);
    sw_node(OP_BRNZ, 0, 0, over, WIRE_NONE, WIRE_NONE, (int32_t)done);
    uint16_t ra = sw_array_elem_addr(p, base, idx, line);
    uint16_t removed = sw_node(OP_MEM_LD, FLAG_PURE, sw_mem_aux_i64(), ra,
                               WIRE_NONE, WIRE_NONE, 0);
    sw_write_slot(slot, removed);
    unsigned j_slot = sw_new_slot(p->core);
    sw_write_slot(j_slot, idx);
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)loop);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)loop);
    uint16_t j = sw_read_slot(j_slot);
    uint16_t nextj = sw_node(OP_ADD, FLAG_PURE, 0, j, sw_const(1),
                             WIRE_NONE, 0);
    uint16_t more = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, nextj,
                            count, WIRE_NONE, 0);
    sw_node(OP_BRNZ, 0, 0, more, WIRE_NONE, WIRE_NONE, (int32_t)body);
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)trim);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)body);
    uint16_t src_addr = sw_array_elem_addr(p, base, nextj, line);
    uint16_t word = sw_node(OP_MEM_LD, FLAG_PURE, sw_mem_aux_i64(), src_addr,
                            WIRE_NONE, WIRE_NONE, 0);
    uint16_t dst_addr = sw_array_elem_addr(p, base, j, line);
    sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), dst_addr, WIRE_NONE, word, 0);
    sw_write_slot(j_slot, nextj);
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)loop);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)trim);
    sw_write_slot(var->slots[1], sw_node(OP_SUB, FLAG_PURE, 0, count,
                                         sw_const(1), WIRE_NONE, 0));
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);
    sw_array_mut_commit(p, &m, line);
    SwVal out;
    memset(&out, 0, sizeof(out));
    out.type = SW_TYPE_INT;
    out.n = 1;
    out.w[0] = sw_read_slot(slot);
    return out;
}



SwVal sw_array_remove_all(SwiftParser *p, SwVal v, int line) {
    SwArrayMut m;
    sw_array_receiver_ok(p, v, "removeAll", line, &m);
    SwVal args[64];
    unsigned nargs = 0;
    sw_parse_call_args(p, args, &nargs, line);
    if (nargs != 0)
        sw_die(line, "'removeAll' expects no arguments, got %u", nargs);
    sw_write_slot(m.var->slots[1], sw_const(0));
    sw_array_mut_commit(p, &m, line);
    return sw_void_value();
}



static SwVal sw_array_extremum(SwiftParser *p, SwVal v, int maximum, int line) {
    sw_expect_sym(p, "(");
    sw_expect_sym(p, ")");
    SwVal result = sw_array_first_last(p, v, 0, 0, line);
    unsigned best = sw_new_slot(p->core), index = sw_new_slot(p->core);
    sw_write_slot(best, result.w[1]);
    sw_write_slot(index, sw_const(1));
    uint32_t loop = cf_new_label(line), done = cf_new_label(line);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
    uint16_t i = sw_read_slot(index);
    uint16_t more = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, i, v.w[1], WIRE_NONE, 0);
    sw_node(OP_BRZ, 0, 0, more, WIRE_NONE, WIRE_NONE, done);
    uint16_t addr = sw_array_elem_addr(p, v.w[0], i, line);
    uint16_t item = sw_node(OP_MEM_LD, FLAG_PURE, sw_mem_aux_i64(), addr, WIRE_NONE, WIRE_NONE, 0);
    uint16_t old = sw_read_slot(best);
    int type = sw_collection_element(p, v.type);
    SwVal a = {.type = type, .n = 1, .w = {item}};
    SwVal b = {.type = type, .n = 1, .w = {old}};
    uint16_t replace = sw_binary(p, a, maximum ? ">" : "<", b, line).w[0];
    sw_write_slot(best, sw_node(OP_MUX, FLAG_PURE, 0, item, old, replace, 0));
    sw_write_slot(index, sw_node(OP_ADD, FLAG_PURE, 0, i, sw_const(1), WIRE_NONE, 0));
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    result.w[1] = sw_read_slot(best);
    return result;
}

SwVal sw_array_method_call(SwiftParser *p, SwVal v, const char *name,
                                  int line) {
    if (!strcmp(name, "min") || !strcmp(name, "max"))
        return sw_array_extremum(p, v, !strcmp(name, "max"), line);
    if (!strcmp(name, "append")) return sw_array_append(p, v, line);
    if (!strcmp(name, "removeLast")) return sw_array_remove_last(p, v, line);
    if (!strcmp(name, "insert")) return sw_array_insert(p, v, line);
    if (!strcmp(name, "remove")) return sw_array_remove_at(p, v, line);
    if (!strcmp(name, "removeAll")) return sw_array_remove_all(p, v, line);
    if (!strcmp(name, "contains")) return sw_array_contains(p, v, line);
    sw_die(line, "array method '%s' is not in the S6e subset", name);
    return (SwVal){0};
}



/* --- S7a: bounded String values ------------------------------------------ */

/* AUDIT[BLACK] SWIFT-02 (verified): static global __cf_swift_string per site clobbered by recursion */
uint32_t sw_string_alloc_site(SwiftParser *p, int capacity,
                                     const char *what, int line) {
    if (capacity < 1) capacity = 1;
    if (capacity > p->string_limit)
        sw_die(line, "%s exceeds the %d-character limit", what,
               p->string_limit);
    char name[64];
    snprintf(name, sizeof(name), "__cf_swift_string_%d", p->string_site_count++);
    return sw_global_alloc(p, name, (uint32_t)capacity * 8u, 8,
                           (CType){.base = TY_I64});
}



void sw_unpack_bytes(SwiftParser *p, uint16_t dst, uint16_t buf, uint16_t len, int line) {
    unsigned index = sw_new_slot(p->core);
    sw_write_slot(index, sw_const(0));
    uint32_t loop = cf_new_label(line), done = cf_new_label(line);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
    uint16_t i = sw_read_slot(index);
    uint16_t more = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, i, len, WIRE_NONE, 0);
    sw_node(OP_BRZ, 0, 0, more, WIRE_NONE, WIRE_NONE, done);
    uint16_t src = sw_node(OP_ADD, FLAG_PURE, 0, buf, i, WIRE_NONE, 0);
    uint16_t ch = sw_node(OP_MEM_LD, 0, MEM_AUX(MEM_U8, 0), src, WIRE_NONE, WIRE_NONE, 0);
    sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), sw_array_elem_addr(p, dst, i, line), WIRE_NONE, ch, 0);
    sw_write_slot(index, sw_node(OP_ADD, FLAG_PURE, 0, i, sw_const(1), WIRE_NONE, 0));
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
}

/* One byte per 64-bit word, like the bounded array representation. */
SwVal sw_string_value(SwiftParser *p, const char *text, int len,
                             int line) {
    uint32_t off = sw_string_alloc_site(p, len, "string literal", line);
    uint16_t base = sw_glob_addr(off);
    /* The native literal pool holds packed bytes in both JIT and AOT.
     * Expand them with a loop instead of emitting a store per byte. */
    if (len > SW_MAX_STRING && !(g_cf.cli_flags & CLI_VERILOG)) {
        uint32_t literal = cf_store_literal(text, len);
        uint16_t src = sw_node(OP_STR_ADDR, FLAG_PURE, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, literal);
        sw_unpack_bytes(p, base, src, sw_const(len), line);
    } else {
        for (int i = 0; i < len; i++)
            sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), base, WIRE_NONE,
                    sw_const((unsigned char)text[i]), i * 8);
    }
    SwVal out;
    memset(&out, 0, sizeof(out));
    out.type = SW_TYPE_STRING;
    out.n = 2;
    out.w[0] = base;
    out.w[1] = sw_const(len);
    return out;
}



SwVal sw_string_join(SwiftParser *p, SwVal array, SwVal sep, int line) {
    /* Measure first so the result needs one allocation and no prefix copies. */
    unsigned index = sw_new_slot(p->core), length = sw_new_slot(p->core);
    uint16_t base = WIRE_NONE;
    for (int copy = 0; copy < 2; copy++) {
        if (copy) base = sw_field_arena_alloc_words(p, sw_read_slot(length), line);
        sw_write_slot(index, sw_const(0));
        sw_write_slot(length, sw_const(0));
        uint32_t loop = cf_new_label(line), done = cf_new_label(line);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
        uint16_t i = sw_read_slot(index), n = sw_read_slot(length);
        uint16_t more = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, i, array.w[1], WIRE_NONE, 0);
        sw_node(OP_BRZ, 0, 0, more, WIRE_NONE, WIRE_NONE, done);
        uint16_t index_in_source = i;
        if (copy && p->types[array.type].kind == SW_T_REVERSED_ARRAY) {
            uint16_t last = sw_node(OP_SUB, FLAG_PURE, 0, array.w[1], sw_const(1), WIRE_NONE, 0);
            index_in_source = sw_node(OP_SUB, FLAG_PURE, 0, last, i, WIRE_NONE, 0);
        }
        uint16_t entry = sw_sequence_address(p, array, index_in_source, 2, line);
        uint16_t size = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), entry, WIRE_NONE, WIRE_NONE, 8);
        uint16_t between = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, i, sw_const(0), WIRE_NONE, 0);
        uint16_t gap = sw_node(OP_MUX, FLAG_PURE, 0, sep.w[1], sw_const(0), between, 0);
        if (copy) sw_array_copy_dynamic(p, sw_array_elem_addr(p, base, n, line), sep.w[0], gap, line);
        n = sw_node(OP_ADD, FLAG_PURE, 0, n, gap, WIRE_NONE, 0);
        if (copy) {
            uint16_t src = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), entry, WIRE_NONE, WIRE_NONE, 0);
            sw_array_copy_dynamic(p, sw_array_elem_addr(p, base, n, line), src, size, line);
        }
        sw_write_slot(length, sw_node(OP_ADD, FLAG_PURE, 0, n, size, WIRE_NONE, 0));
        sw_write_slot(index, sw_node(OP_ADD, FLAG_PURE, 0, i, sw_const(1), WIRE_NONE, 0));
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    }
    return (SwVal){.type = SW_TYPE_STRING, .n = 2, .w = {base, sw_read_slot(length)}};
}

/* Reuse the fixed buffer on the common path. Oversized values need a
 * checked allocation before any copy, including at call boundaries. */
uint16_t sw_string_buffer(SwiftParser *p, uint16_t site, uint16_t count, int line) {
    long long n;
    if (sw_const_eval(count, &n, 0) && n <= p->string_limit) return site;
    unsigned slot = sw_new_slot(p->core);
    sw_write_slot(slot, site);
    uint32_t done = cf_new_label(line);
    uint16_t fits = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LE, count,
                            sw_const(p->string_limit), WIRE_NONE, 0);
    sw_node(OP_BRNZ, 0, 0, fits, WIRE_NONE, WIRE_NONE, done);
    sw_write_slot(slot, sw_field_arena_alloc_words(p, count, line));
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    return sw_read_slot(slot);
}

void sw_string_store(SwiftParser *p, SwVar *v, SwVal value, int line) {
    uint16_t dest = sw_string_buffer(p, sw_read_slot(v->slots[0]), value.w[1], line);
    sw_write_slot(v->slots[0], dest);
    sw_write_slot(v->slots[1], value.w[1]);
    sw_array_copy_dynamic(p, dest, value.w[0], value.w[1], line);
}



/* Input has been validated by the lexer. Step by scalar widths to count
 * scalars or find the last complete prefix after bounded writes. */
uint16_t sw_utf8_next(uint16_t i, uint16_t lead) {
    uint16_t next = sw_node(OP_ADD, FLAG_PURE, 0, i, sw_const(1), WIRE_NONE, 0);
    static const int thresholds[] = {0xc0, 0xe0, 0xf0};
    for (int j = 0; j < 3; j++) {
        uint16_t extra = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_GE,
                                 lead, sw_const(thresholds[j]), WIRE_NONE, 0);
        next = sw_node(OP_ADD, FLAG_PURE, 0, next, extra, WIRE_NONE, 0);
    }
    return next;
}

/* Snapshot the first scalar before a mutable source can be overwritten. */
SwVal sw_string_first(SwiftParser *p, SwVal value, int line) {
    int snapshot = sw_is_string(p, value.type);
    int type = sw_type_intern(p, snapshot ? SW_T_CHARACTER : SW_T_SCALAR, 0, 0);
    int optional = sw_type_intern(p, SW_T_OPTIONAL, 0, type);
    uint16_t present = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE,
                               value.w[1], sw_const(0), WIRE_NONE, 0);
    unsigned count = sw_new_slot(p->core);
    sw_write_slot(count, sw_const(0));
    uint32_t done = cf_new_label(line);
    sw_node(OP_BRZ, 0, 0, present, WIRE_NONE, WIRE_NONE, done);
    uint16_t lead = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), value.w[0], WIRE_NONE, WIRE_NONE, 0);
    uint16_t width = sw_utf8_next(sw_const(0), lead);
    uint16_t fits = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LE, width, value.w[1], WIRE_NONE, 0);
    sw_node(OP_BRZ, 0, 0, fits, WIRE_NONE, WIRE_NONE, done);
    sw_write_slot(count, width);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    value.w[1] = sw_read_slot(count);
    present = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, value.w[1], sw_const(0), WIRE_NONE, 0);
    SwVal copy = snapshot ? sw_materialize_field_payload(p, value, type, line) : value;
    return (SwVal){.type = optional, .n = 3, .w = {present, copy.w[0], copy.w[1]}};
}

uint16_t sw_utf8_length(SwiftParser *p, SwVal value, int bytes, int line) {
    if (!p->has_utf8) return value.w[1];
    unsigned index = sw_new_slot(p->core), count = sw_new_slot(p->core);
    sw_write_slot(index, sw_const(0));
    if (!bytes) sw_write_slot(count, sw_const(0));
    uint32_t loop = cf_new_label(line), done = cf_new_label(line);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
    uint16_t i = sw_read_slot(index);
    uint16_t more = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, i, value.w[1], WIRE_NONE, 0);
    sw_node(OP_BRZ, 0, 0, more, WIRE_NONE, WIRE_NONE, done);
    uint16_t addr = sw_array_elem_addr(p, value.w[0], i, line);
    uint16_t lead = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), addr, WIRE_NONE, WIRE_NONE, 0);
    uint16_t next = sw_utf8_next(i, lead);
    uint16_t fits = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LE, next, value.w[1], WIRE_NONE, 0);
    sw_node(OP_BRZ, 0, 0, fits, WIRE_NONE, WIRE_NONE, done);
    sw_write_slot(index, next);
    if (!bytes)
        sw_write_slot(count, sw_node(OP_ADD, FLAG_PURE, 0, sw_read_slot(count), sw_const(1), WIRE_NONE, 0));
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    return sw_read_slot(bytes ? index : count);
}

/* Concatenation clamps to the selected string capacity; a constant
 * overflow is diagnosed instead. */
SwVal sw_string_concat(SwiftParser *p, SwVal a, SwVal b, int line) {
    if (a.n != 2 || b.n != 2) sw_die(line, "malformed String value");
    uint16_t len = sw_node(OP_ADD, FLAG_PURE, 0, a.w[1], b.w[1], WIRE_NONE, 0);
    uint32_t off = sw_string_alloc_site(p, p->string_limit, "string concatenation", line);
    uint16_t dst = sw_string_buffer(p, sw_glob_addr(off), len, line);
    sw_array_copy_dynamic(p, dst, a.w[0], a.w[1], line);
    sw_array_copy_dynamic(p, sw_array_elem_addr(p, dst, a.w[1], line), b.w[0], b.w[1], line);
    return (SwVal){.type = SW_TYPE_STRING, .n = 2, .w = {dst, len}};
}

/* S7d: decimal formatting for interpolation and String(Int). Digits are
 * written backwards into a 64-character buffer, then the returned value
 * points at the first character. Unsigned div/mod keeps Int.min correct. */
SwVal sw_int_to_string(SwiftParser *p, uint16_t value, int uns, int line) {
    uint32_t off = sw_string_alloc_site(p, p->string_limit, "integer formatting",
                                        line);
    uint16_t base = sw_glob_addr(off);
    uint8_t aux = sw_mem_aux_i64();
    unsigned pos_slot = sw_new_slot(p->core);
    unsigned tmp_slot = sw_new_slot(p->core);
    unsigned neg_slot = sw_new_slot(p->core);
    sw_write_slot(pos_slot, sw_const(p->string_limit));
    uint16_t zero = sw_const(0);
    uint16_t neg = uns ? zero : sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, value, zero,
                           WIRE_NONE, 0);
    uint16_t negated = sw_node(OP_SUB, FLAG_PURE, 0, zero, value, WIRE_NONE, 0);
    uint16_t mag = sw_node(OP_MUX, FLAG_PURE, 0, negated, value, neg, 0);
    sw_write_slot(neg_slot, neg);
    sw_write_slot(tmp_slot, mag);
    uint32_t loop = cf_new_label(line);
    uint32_t sign_lbl = cf_new_label(line);
    uint32_t no_sign = cf_new_label(line);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)loop);
    uint16_t tmp = sw_read_slot(tmp_slot);
    uint16_t pos = sw_node(OP_SUB, FLAG_PURE, 0, sw_read_slot(pos_slot),
                           sw_const(1), WIRE_NONE, 0);
    sw_write_slot(pos_slot, pos);
    uint16_t digit = sw_node(OP_UMOD, FLAG_PURE, 0, tmp, sw_const(10),
                             WIRE_NONE, 0);
    uint16_t next_tmp = sw_node(OP_UDIV, FLAG_PURE, 0, tmp, sw_const(10),
                                WIRE_NONE, 0);
    sw_write_slot(tmp_slot, next_tmp);
    uint16_t ch = sw_node(OP_ADD, FLAG_PURE, 0, digit, sw_const('0'),
                          WIRE_NONE, 0);
    uint16_t addr = sw_array_elem_addr(p, base, pos, line);
    sw_node(OP_MEM_ST, 0, aux, addr, WIRE_NONE, ch, 0);
    uint16_t more = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE, next_tmp,
                            zero, WIRE_NONE, 0);
    sw_node(OP_BRNZ, 0, 0, more, WIRE_NONE, WIRE_NONE, (int32_t)loop);

    uint16_t isneg = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE,
                             sw_read_slot(neg_slot), zero, WIRE_NONE, 0);
    sw_node(OP_BRNZ, 0, 0, isneg, WIRE_NONE, WIRE_NONE, (int32_t)sign_lbl);
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)no_sign);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)sign_lbl);
    uint16_t pos2 = sw_node(OP_SUB, FLAG_PURE, 0, sw_read_slot(pos_slot),
                            sw_const(1), WIRE_NONE, 0);
    sw_write_slot(pos_slot, pos2);
    uint16_t sign_addr = sw_array_elem_addr(p, base, pos2, line);
    sw_node(OP_MEM_ST, 0, aux, sign_addr, WIRE_NONE, sw_const('-'), 0);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)no_sign);

    uint16_t final_pos = sw_read_slot(pos_slot);
    uint16_t len = sw_node(OP_SUB, FLAG_PURE, 0, sw_const(p->string_limit),
                           final_pos, WIRE_NONE, 0);
    uint16_t ptr = sw_array_elem_addr(p, base, final_pos, line);
    SwVal out;
    memset(&out, 0, sizeof(out));
    out.type = SW_TYPE_STRING;
    out.n = 2;
    out.w[0] = ptr;
    out.w[1] = len;
    return out;
}



SwVal sw_stringify(SwiftParser *p, SwVal v, int line) {
    if (v.type >= 0 && (p->types[v.type].kind == SW_T_CAUGHT_ERROR || sw_is_error(p, v.type)))
        return sw_error_text(p, v, 0, line);
    if (v.type == SW_TYPE_DOUBLE && cf_target_darwin() && !(g_cf.cli_flags & CLI_VERILOG))
        return sw_double_string(p, v, line);
    if (v.type >= 0 && (p->types[v.type].kind == SW_T_CHARACTER ||
                        p->types[v.type].kind == SW_T_SUBSTRING)) v.type = SW_TYPE_STRING;
    if (sw_is_string(p, v.type))
        return sw_convert(p, v, SW_TYPE_STRING, line);
    if (v.type >= 0 && p->types[v.type].kind == SW_T_UUID) return sw_uuid_string(p, v, line);
    if (v.type >= 0 && p->types[v.type].kind == SW_T_URL) return sw_url_member(p, v, "absoluteString", line);
    if (sw_fixed_integer(p, v.type))
        return sw_int_to_string(p, v.w[0], p->types[v.type].kind == SW_T_UINT64 ||
                                p->types[v.type].kind == SW_T_UINT32 || p->types[v.type].kind == SW_T_UINT8, line);
    if (v.type == SW_TYPE_INT) {
        uint16_t w = sw_int_wire(p, v, "string interpolation", line);
        return sw_int_to_string(p, w, 0, line);
    }
    if (sw_is_struct(p, v.type)) {
        SwStruct *sd = &p->structs[p->types[v.type].ref];
        if (sd->description_field) return sw_struct_field(p, v, sd->description_field - 1);
        if (sd->description_getter)
            return sw_value_call_method(p, v.type, sd->name, sd->description_getter, v, line);
    }
    sw_die(line, "string interpolation supports Int and String only in "
           "the S7d subset");
    return (SwVal){0};
}



SwVal sw_literal_value(SwiftParser *p, const SwToken *tok, int line) {
    if (tok->value <= SW_MAX_STRING) return sw_string_value(p, tok->text, (int)tok->value, line);
    SwLexer literal = {.src = p->lex.src, .pos = tok->raw_pos, .line = tok->line + !!tok->closing};
    char buf[SW_MAX_LONG_STRING + 1];
    int len;
    sw_lex_string_chunk(&literal, tok->closing, tok->hashes, buf, &len);
    return sw_string_value(p, buf, len, line);
}

SwVal sw_string_literal_expr(SwiftParser *p, SwToken tok) {
    if (!tok.interp) {
        sw_next(&p->lex);
        return sw_literal_value(p, &tok, tok.line);
    }
    p->lex.pos = tok.raw_pos;
    p->lex.line = tok.line + !!tok.closing;
    char buf[SW_MAX_LONG_STRING + 1];
    int len;
    int more = sw_lex_string_chunk(&p->lex, tok.closing, tok.hashes, buf, &len);
    SwVal acc = sw_string_value(p, buf, len, tok.line);
    while (more) {
        int line = p->lex.line;
        sw_next(&p->lex);
        SwVal ev = sw_expr(p, 1);
        acc = sw_string_concat(p, acc, sw_stringify(p, ev, line), line);
        if (!(p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, ")")))
            sw_die(line, "expected ')' after string interpolation");
        more = sw_lex_string_chunk(&p->lex, tok.closing, tok.hashes, buf, &len);
        acc = sw_string_concat(p, acc, sw_string_value(p, buf, len, line), line);
    }
    sw_next(&p->lex);
    return acc;
}

/* Lexicographic comparison (ASCII bytes): -1, 0 or 1. */
uint16_t sw_string_cmp(SwiftParser *p, SwVal a, SwVal b, int line) {
    unsigned i_slot = sw_new_slot(p->core);
    unsigned cmp_slot = sw_new_slot(p->core);
    sw_write_slot(i_slot, sw_const(0));
    sw_write_slot(cmp_slot, sw_const(0));
    uint32_t loop = cf_new_label(line);
    uint32_t next = cf_new_label(line);
    uint32_t differ = cf_new_label(line);
    uint32_t lens = cf_new_label(line);
    uint32_t neg = cf_new_label(line);
    uint32_t pos = cf_new_label(line);
    uint32_t done = cf_new_label(line);
    uint8_t aux = sw_mem_aux_i64();

    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)loop);
    uint16_t i = sw_read_slot(i_slot);
    uint16_t in_a = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, i, a.w[1],
                            WIRE_NONE, 0);
    sw_node(OP_BRZ, 0, 0, in_a, WIRE_NONE, WIRE_NONE, (int32_t)lens);
    uint16_t in_b = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, i, b.w[1],
                            WIRE_NONE, 0);
    sw_node(OP_BRZ, 0, 0, in_b, WIRE_NONE, WIRE_NONE, (int32_t)lens);
    uint16_t a_addr = sw_array_elem_addr(p, a.w[0], i, line);
    uint16_t ca = sw_node(OP_MEM_LD, FLAG_PURE, aux, a_addr, WIRE_NONE,
                          WIRE_NONE, 0);
    uint16_t b_addr = sw_array_elem_addr(p, b.w[0], i, line);
    uint16_t cb = sw_node(OP_MEM_LD, FLAG_PURE, aux, b_addr, WIRE_NONE,
                          WIRE_NONE, 0);
    uint16_t eq = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, ca, cb,
                          WIRE_NONE, 0);
    sw_node(OP_BRNZ, 0, 0, eq, WIRE_NONE, WIRE_NONE, (int32_t)next);
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)differ);

    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)next);
    uint16_t inc = sw_node(OP_ADD, FLAG_PURE, 0, i, sw_const(1), WIRE_NONE, 0);
    sw_write_slot(i_slot, inc);
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)loop);

    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)differ);
    uint16_t lt = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, ca, cb,
                          WIRE_NONE, 0);
    sw_write_slot(cmp_slot, sw_node(OP_MUX, FLAG_PURE, 0, sw_const(-1),
                                    sw_const(1), lt, 0));
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);

    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)lens);
    uint16_t a_shorter = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT,
                                 a.w[1], b.w[1], WIRE_NONE, 0);
    sw_node(OP_BRNZ, 0, 0, a_shorter, WIRE_NONE, WIRE_NONE, (int32_t)neg);
    uint16_t a_longer = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_GT,
                                a.w[1], b.w[1], WIRE_NONE, 0);
    sw_node(OP_BRNZ, 0, 0, a_longer, WIRE_NONE, WIRE_NONE, (int32_t)pos);
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)neg);
    sw_write_slot(cmp_slot, sw_const(-1));
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)pos);
    sw_write_slot(cmp_slot, sw_const(1));
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);
    return sw_read_slot(cmp_slot);
}



SwVal sw_string_compare(SwiftParser *p, SwVal a, SwVal b,
                               const char *op, int line) {
    uint16_t cmp = sw_string_cmp(p, a, b, line);
    uint8_t cc = CC_EQ;
    if (!strcmp(op, "==")) cc = CC_EQ;
    else if (!strcmp(op, "!=")) cc = CC_NE;
    else if (!strcmp(op, "<")) cc = CC_LT;
    else if (!strcmp(op, "<=")) cc = CC_LE;
    else if (!strcmp(op, ">")) cc = CC_GT;
    else if (!strcmp(op, ">=")) cc = CC_GE;
    else sw_die(line, "operator '%s' is not supported for String in the "
                 "S7a subset", op);
    SwVal out;
    memset(&out, 0, sizeof(out));
    out.type = SW_TYPE_BOOL;
    out.n = 1;
    out.w[0] = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, cc, cmp, sw_const(0),
                       WIRE_NONE, 0);
    return out;
}



static SwVal sw_transform_loop(SwiftParser *p, SwVal input, SwTransform op, int line,
                               SwLexer *first, int backwards, unsigned visible, const SwVal *zip);

/* Zip consumes only the shortest input and never allocates a pair array. */
SwVal sw_zip_predicate(SwiftParser *p, int line) {
    SwVal input[2];
    sw_expect_sym(p, "(");
    for (int j = 0; j < 2; j++) {
        if (j) sw_expect_sym(p, ",");
        input[j] = sw_expr(p, 1);
        int type = input[j].type;
        if (!sw_is_array(p, type) && (type < 0 || p->types[type].kind != SW_T_VALUE_ARRAY))
            sw_die(line, "zip requires two arrays");
    }
    sw_expect_sym(p, ")");
    sw_expect_sym(p, ".");
    SwTransform op;
    if (!strcmp(p->lex.t.text, "reduce")) op = SW_REDUCE;
    else if (!strcmp(p->lex.t.text, "prefix")) op = SW_PREFIX_COUNT;
    else if (!strcmp(p->lex.t.text, "allSatisfy")) op = SW_ALL_SATISFY;
    else sw_die(line, "expected prefix, reduce or allSatisfy after zip");
    sw_next(&p->lex);
    uint16_t a = input[0].w[1], b = input[1].w[1];
    uint16_t shorter = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, a, b, WIRE_NONE, 0);
    input[0].w[1] = sw_node(OP_MUX, FLAG_PURE, 0, a, b, shorter, 0);
    SwVal value = sw_transform_loop(p, input[0], op, line, NULL, 0, p->var_count, &input[1]);
    if (op == SW_PREFIX_COUNT) {
        sw_expect_sym(p, ".");
        sw_expect_word(p, "count");
    }
    return value;
}

uint16_t sw_array_equal_wire(SwiftParser *p, SwVal a, SwVal b, int line) {
    if (a.n != 2 || b.n != 2) sw_die(line, "malformed array value");
    unsigned res_slot = sw_new_slot(p->core);
    unsigned i_slot = sw_new_slot(p->core);
    sw_write_slot(res_slot, sw_const(0));
    uint32_t loop = cf_new_label(line);
    uint32_t differ = cf_new_label(line);
    uint32_t done = cf_new_label(line);
    uint16_t count_eq = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ,
                                a.w[1], b.w[1], WIRE_NONE, 0);
    sw_node(OP_BRZ, 0, 0, count_eq, WIRE_NONE, WIRE_NONE, (int32_t)done);
    sw_write_slot(res_slot, sw_const(1));
    sw_write_slot(i_slot, sw_const(0));
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)loop);
    uint16_t i = sw_read_slot(i_slot);
    uint16_t more = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, i,
                            a.w[1], WIRE_NONE, 0);
    sw_node(OP_BRZ, 0, 0, more, WIRE_NONE, WIRE_NONE, (int32_t)done);
    int elem = sw_is_array(p, a.type) ? SW_TYPE_INT : p->types[a.type].inner;
    int dict = p->types[a.type].kind == SW_T_DICT;
    if (!dict && sw_is_struct(p, elem) && !p->structs[p->types[elem].ref].equatable)
        sw_die(line, "array comparison requires Equatable elements");
    if (dict && !sw_derivable_field(p, elem, 0))
        sw_die(line, "dictionary comparison requires Equatable values");
    int key_words = dict ? sw_type_nvals(p, p->types[a.type].ref) : 0;
    int width = sw_type_nvals(p, elem);
    int stride = key_words + width;
    uint16_t pos = stride == 1 ? i : sw_node(OP_MUL, FLAG_PURE, 0, i, sw_const(stride), WIRE_NONE, 0);
    uint16_t a_addr = sw_array_elem_addr(p, a.w[0], pos, line);
    SwVal av = {.type = elem, .n = width}, bv = av;
    for (int j = 0; j < width; j++)
        av.w[j] = sw_node(OP_MEM_LD, FLAG_PURE, sw_mem_aux_i64(), a_addr, WIRE_NONE, WIRE_NONE, 8*(key_words+j));
    uint16_t eq;
    if (dict) {
        /* Lookup by key because insertion order is irrelevant. A missing
         * key differs even when the expected value is itself nil. */
        SwVal key = {.type = p->types[a.type].ref, .n = key_words};
        for (int j = 0; j < key_words; j++)
            key.w[j] = sw_node(OP_MEM_LD, FLAG_PURE, sw_mem_aux_i64(), a_addr, WIRE_NONE, WIRE_NONE, 8*j);
        SwVal match = sw_dict_access(p, b, key, NULL, line);
        sw_node(OP_BRZ, 0, 0, match.w[0], WIRE_NONE, WIRE_NONE, differ);
        for (int j = 0; j < width; j++) bv.w[j] = match.w[j+1];
        eq = sw_equal_value_wire(p, elem, av, bv, line);
    } else if (p->types[a.type].kind == SW_T_SET) {
        eq = sw_dict_access(p, b, av, NULL, line).w[0];
    } else {
        uint16_t b_addr = sw_array_elem_addr(p, b.w[0], pos, line);
        for (int j = 0; j < stride; j++)
            bv.w[j] = sw_node(OP_MEM_LD, FLAG_PURE, sw_mem_aux_i64(), b_addr, WIRE_NONE, WIRE_NONE, 8*j);
        eq = sw_equal_value_wire(p, elem, av, bv, line);
    }
    sw_node(OP_BRZ, 0, 0, eq, WIRE_NONE, WIRE_NONE, (int32_t)differ);
    sw_write_slot(i_slot, sw_node(OP_ADD, FLAG_PURE, 0, i, sw_const(1),
                                  WIRE_NONE, 0));
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)loop);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)differ);
    sw_write_slot(res_slot, sw_const(0));
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);
    return sw_read_slot(res_slot);
}



SwVal sw_string_has_affix(SwiftParser *p, SwVal s, SwVal affix,
                                 int suffix, int line) {
    if (s.n != 2 || affix.n != 2) sw_die(line, "malformed String value");
    unsigned res_slot = sw_new_slot(p->core);
    sw_write_slot(res_slot, sw_const(0));
    uint32_t loop = cf_new_label(line);
    uint32_t next = cf_new_label(line);
    uint32_t hit = cf_new_label(line);
    uint32_t done = cf_new_label(line);
    uint16_t too_long = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_GT,
                                affix.w[1], s.w[1], WIRE_NONE, 0);
    sw_node(OP_BRNZ, 0, 0, too_long, WIRE_NONE, WIRE_NONE, (int32_t)done);
    uint16_t start = suffix
        ? sw_node(OP_SUB, FLAG_PURE, 0, s.w[1], affix.w[1], WIRE_NONE, 0)
        : sw_const(0);
    unsigned i_slot = sw_new_slot(p->core);
    sw_write_slot(i_slot, sw_const(0));
    uint8_t aux = sw_mem_aux_i64();
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)loop);
    uint16_t i = sw_read_slot(i_slot);
    uint16_t more = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, i,
                            affix.w[1], WIRE_NONE, 0);
    sw_node(OP_BRZ, 0, 0, more, WIRE_NONE, WIRE_NONE, (int32_t)hit);
    uint16_t s_idx = sw_node(OP_ADD, FLAG_PURE, 0, start, i, WIRE_NONE, 0);
    uint16_t s_addr = sw_array_elem_addr(p, s.w[0], s_idx, line);
    uint16_t cs = sw_node(OP_MEM_LD, FLAG_PURE, aux, s_addr, WIRE_NONE,
                          WIRE_NONE, 0);
    uint16_t f_addr = sw_array_elem_addr(p, affix.w[0], i, line);
    uint16_t cf = sw_node(OP_MEM_LD, FLAG_PURE, aux, f_addr, WIRE_NONE,
                          WIRE_NONE, 0);
    uint16_t eq = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, cs, cf,
                          WIRE_NONE, 0);
    sw_node(OP_BRNZ, 0, 0, eq, WIRE_NONE, WIRE_NONE, (int32_t)next);
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)next);
    sw_write_slot(i_slot, sw_node(OP_ADD, FLAG_PURE, 0, i, sw_const(1),
                                  WIRE_NONE, 0));
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)loop);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)hit);
    sw_write_slot(res_slot, sw_const(1));
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);
    SwVal out;
    memset(&out, 0, sizeof(out));
    out.type = SW_TYPE_BOOL;
    out.n = 1;
    out.w[0] = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE,
                       sw_read_slot(res_slot), sw_const(0), WIRE_NONE, 0);
    return out;
}



/* S7e: bounded substring search. An empty needle is always contained. */
static SwVal sw_sequence_match(SwiftParser *p, SwVal s, SwVal needle, int line, int range) {
    if (s.n != 2 || needle.n != 2) sw_die(line, "malformed String value");
    unsigned res_slot = sw_new_slot(p->core);
    unsigned start_slot = sw_new_slot(p->core);
    unsigned j_slot = sw_new_slot(p->core);
    sw_write_slot(res_slot, sw_const(0));
    sw_write_slot(start_slot, sw_const(0));
    uint8_t aux = sw_mem_aux_i64();
    uint32_t loop = cf_new_label(line);
    uint32_t match_loop = cf_new_label(line);
    uint32_t match_next = cf_new_label(line);
    uint32_t next_start = cf_new_label(line);
    uint32_t found = cf_new_label(line);
    uint32_t done = cf_new_label(line);

    if (range) sw_node(OP_BRZ, 0, 0, needle.w[1], WIRE_NONE, WIRE_NONE, done);
    uint16_t fits = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LE,
                            needle.w[1], s.w[1], WIRE_NONE, 0);
    sw_node(OP_BRZ, 0, 0, fits, WIRE_NONE, WIRE_NONE, (int32_t)done);

    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)loop);
    uint16_t start = sw_read_slot(start_slot);
    uint16_t end = sw_node(OP_ADD, FLAG_PURE, 0, start, needle.w[1],
                           WIRE_NONE, 0);
    uint16_t in_bounds = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LE,
                                 end, s.w[1], WIRE_NONE, 0);
    sw_node(OP_BRZ, 0, 0, in_bounds, WIRE_NONE, WIRE_NONE, (int32_t)done);
    sw_write_slot(j_slot, sw_const(0));

    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)match_loop);
    uint16_t j = sw_read_slot(j_slot);
    uint16_t j_more = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT,
                              j, needle.w[1], WIRE_NONE, 0);
    sw_node(OP_BRZ, 0, 0, j_more, WIRE_NONE, WIRE_NONE, (int32_t)found);
    uint16_t sidx = sw_node(OP_ADD, FLAG_PURE, 0, start, j, WIRE_NONE, 0);
    uint16_t saddr = sw_array_elem_addr(p, s.w[0], sidx, line);
    uint16_t sc = sw_node(OP_MEM_LD, FLAG_PURE, aux, saddr, WIRE_NONE,
                          WIRE_NONE, 0);
    uint16_t naddr = sw_array_elem_addr(p, needle.w[0], j, line);
    uint16_t nc = sw_node(OP_MEM_LD, FLAG_PURE, aux, naddr, WIRE_NONE,
                          WIRE_NONE, 0);
    uint16_t eq = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, sc, nc,
                          WIRE_NONE, 0);
    sw_node(OP_BRNZ, 0, 0, eq, WIRE_NONE, WIRE_NONE, (int32_t)match_next);
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)next_start);

    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)match_next);
    sw_write_slot(j_slot, sw_node(OP_ADD, FLAG_PURE, 0, j, sw_const(1),
                                  WIRE_NONE, 0));
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)match_loop);

    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)next_start);
    sw_write_slot(start_slot, sw_node(OP_ADD, FLAG_PURE, 0, start,
                                      sw_const(1), WIRE_NONE, 0));
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)loop);

    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)found);
    sw_write_slot(res_slot, sw_const(1));

    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);
    SwVal out;
    memset(&out, 0, sizeof(out));
    out.type = SW_TYPE_BOOL;
    out.n = 1;
    out.w[0] = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE,
                       sw_read_slot(res_slot), sw_const(0), WIRE_NONE, 0);
    if (range) {
        int bounds = sw_type_intern(p, SW_T_RANGE, SW_TYPE_INT, 0);
        out.type = sw_type_intern(p, SW_T_OPTIONAL, 0, bounds);
        out.n = 3;
        out.w[1] = sw_read_slot(start_slot);
        out.w[2] = sw_node(OP_ADD, FLAG_PURE, 0, out.w[1], needle.w[1], WIRE_NONE, 0);
    }
    return out;
}

SwVal sw_data_range(SwiftParser *p, SwVal data, int line) {
    sw_expect_sym(p, "(");
    sw_expect_word(p, "of");
    sw_expect_sym(p, ":");
    SwVal needle = sw_convert(p, sw_expr(p, 1), data.type, line);
    sw_expect_sym(p, ")");
    return sw_sequence_match(p, data, needle, line, 1);
}

SwVal sw_string_contains(SwiftParser *p, SwVal s, SwVal needle, int line) {
    return sw_sequence_match(p, s, needle, line, 0);
}



/* S7e: ASCII case conversion (a-z / A-Z only). */
/* Foundation CharacterSet restricted to the ASCII string representation.
 * Keep a half-open interval so empty and all-whitespace strings never load
 * before the start or after the end. */
SwVal sw_trim_view(SwiftParser *p, SwVal s, int spaces, int newlines, int json, int line) {
    unsigned lo = sw_new_slot(p->core), hi = sw_new_slot(p->core);
    sw_write_slot(lo, sw_const(0));
    sw_write_slot(hi, s.w[1]);
    for (int back = 0; back < 2; back++) {
        uint32_t loop = cf_new_label(line), done = cf_new_label(line);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
        uint16_t left = sw_read_slot(lo), right = sw_read_slot(hi);
        uint16_t more = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, left, right, WIRE_NONE, 0);
        sw_node(OP_BRZ, 0, 0, more, WIRE_NONE, WIRE_NONE, done);
        uint16_t index = back ? sw_node(OP_SUB, FLAG_PURE, 0, right, sw_const(1), WIRE_NONE, 0) : left;
        uint16_t addr = sw_array_elem_addr(p, s.w[0], index, line);
        uint16_t ch = sw_node(OP_MEM_LD, FLAG_PURE, sw_mem_aux_i64(), addr, WIRE_NONE, WIRE_NONE, 0);
        uint16_t min = sw_const(spaces ? 9 : 10), max = sw_const(newlines ? 13 : 9);
        uint16_t ge = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_GE, ch, min, WIRE_NONE, 0);
        uint16_t le = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LE, ch, max, WIRE_NONE, 0);
        uint16_t trim = sw_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, ge, le, WIRE_NONE, 0);
        if (json) {
            /* JSON excludes vertical tab and form feed. */
            uint16_t lf = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LE, ch, sw_const(10), WIRE_NONE, 0);
            uint16_t cr = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, ch, sw_const(13), WIRE_NONE, 0);
            trim = sw_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, trim, lf, WIRE_NONE, 0);
            trim = sw_node(OP_OR, FLAG_PURE | FLAG_BOOL, 0, trim, cr, WIRE_NONE, 0);
        }
        if (spaces) {
            uint16_t space = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, ch, sw_const(32), WIRE_NONE, 0);
            trim = sw_node(OP_OR, FLAG_PURE | FLAG_BOOL, 0, trim, space, WIRE_NONE, 0);
        }
        sw_node(OP_BRZ, 0, 0, trim, WIRE_NONE, WIRE_NONE, done);
        if (back) sw_write_slot(hi, index);
        else sw_write_slot(lo, sw_node(OP_ADD, FLAG_PURE, 0, left, sw_const(1), WIRE_NONE, 0));
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    }
    uint16_t start = sw_read_slot(lo);
    return (SwVal){.type = SW_TYPE_STRING, .n = 2,
                   .w = {sw_array_elem_addr(p, s.w[0], start, line),
                         sw_node(OP_SUB, FLAG_PURE, 0, sw_read_slot(hi), start, WIRE_NONE, 0)}};
}

SwVal sw_string_trim(SwiftParser *p, SwVal s, int spaces, int newlines, int line) {
    SwVal view = sw_trim_view(p, s, spaces, newlines, 0, line);
    SwVal out = {.type = SW_TYPE_STRING, .n = 2};
    out.w[0] = sw_glob_addr(sw_string_alloc_site(p, p->string_limit, "trimmed string", line));
    out.w[0] = sw_string_buffer(p, out.w[0], view.w[1], line);
    out.w[1] = view.w[1];
    sw_array_copy_dynamic(p, out.w[0], view.w[0], out.w[1], line);
    return out;
}

SwVal sw_string_case(SwiftParser *p, SwVal s, int upper, int line) {
    if (s.n != 2) sw_die(line, "malformed String value");
    uint32_t off = sw_string_alloc_site(p, p->string_limit,
                                        upper ? "String uppercased"
                                              : "String lowercased", line);
    uint16_t dst = sw_string_buffer(p, sw_glob_addr(off), s.w[1], line);
    uint8_t aux = sw_mem_aux_i64();
    unsigned i_slot = sw_new_slot(p->core);
    sw_write_slot(i_slot, sw_const(0));
    uint32_t loop = cf_new_label(line);
    uint32_t done = cf_new_label(line);
    uint16_t low = sw_const(upper ? 'a' : 'A');
    uint16_t high = sw_const(upper ? 'z' : 'Z');

    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)loop);
    uint16_t i = sw_read_slot(i_slot);
    uint16_t more = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, i, s.w[1],
                            WIRE_NONE, 0);
    sw_node(OP_BRZ, 0, 0, more, WIRE_NONE, WIRE_NONE, (int32_t)done);
    uint16_t saddr = sw_array_elem_addr(p, s.w[0], i, line);
    uint16_t ch = sw_node(OP_MEM_LD, FLAG_PURE, aux, saddr, WIRE_NONE,
                          WIRE_NONE, 0);
    uint16_t ge = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_GE, ch, low,
                          WIRE_NONE, 0);
    uint16_t le = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LE, ch, high,
                          WIRE_NONE, 0);
    uint16_t in_range = sw_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, ge, le,
                                WIRE_NONE, 0);
    uint16_t shifted = upper
        ? sw_node(OP_SUB, FLAG_PURE, 0, ch, sw_const(32), WIRE_NONE, 0)
        : sw_node(OP_ADD, FLAG_PURE, 0, ch, sw_const(32), WIRE_NONE, 0);
    uint16_t outch = sw_node(OP_MUX, FLAG_PURE, 0, shifted, ch, in_range, 0);
    uint16_t daddr = sw_array_elem_addr(p, dst, i, line);
    sw_node(OP_MEM_ST, 0, aux, daddr, WIRE_NONE, outch, 0);
    sw_write_slot(i_slot, sw_node(OP_ADD, FLAG_PURE, 0, i, sw_const(1),
                                  WIRE_NONE, 0));
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)loop);

    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);
    SwVal out;
    memset(&out, 0, sizeof(out));
    out.type = SW_TYPE_STRING;
    out.n = 2;
    out.w[0] = dst;
    out.w[1] = s.w[1];
    return out;
}



/* S7e: replace non-overlapping occurrences of `from` with `to`, scanning
 * left to right and clamping the result to the 64-character storage. An empty
 * pattern leaves the source unchanged. */
SwVal sw_string_replace(SwiftParser *p, SwVal s, SwVal from,
                               SwVal to, int line) {
    if (s.n != 2 || from.n != 2 || to.n != 2)
        sw_die(line, "malformed String value");
    uint32_t off = sw_string_alloc_site(p, p->string_limit, "string replacement",
                                        line);
    uint16_t dst = sw_glob_addr(off);
    uint8_t aux = sw_mem_aux_i64();
    unsigned i_slot = sw_new_slot(p->core);
    unsigned j_slot = sw_new_slot(p->core);
    unsigned out_slot = sw_new_slot(p->core);
    sw_write_slot(i_slot, sw_const(0));
    sw_write_slot(out_slot, sw_const(0));
    uint32_t loop = cf_new_label(line);
    uint32_t copy_char = cf_new_label(line);
    uint32_t match_loop = cf_new_label(line);
    uint32_t match_next = cf_new_label(line);
    uint32_t append_match = cf_new_label(line);
    uint32_t app_loop = cf_new_label(line);
    uint32_t after_match = cf_new_label(line);
    uint32_t done = cf_new_label(line);

    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)loop);
    uint16_t i = sw_read_slot(i_slot);
    uint16_t more_src = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT,
                                i, s.w[1], WIRE_NONE, 0);
    sw_node(OP_BRZ, 0, 0, more_src, WIRE_NONE, WIRE_NONE, (int32_t)done);
    uint16_t out_len = sw_read_slot(out_slot);
    uint16_t has_room = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT,
                                out_len, sw_const(p->string_limit), WIRE_NONE, 0);
    sw_node(OP_BRZ, 0, 0, has_room, WIRE_NONE, WIRE_NONE, (int32_t)done);
    uint16_t from_nz = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_GT,
                               from.w[1], sw_const(0), WIRE_NONE, 0);
    uint16_t end = sw_node(OP_ADD, FLAG_PURE, 0, i, from.w[1], WIRE_NONE, 0);
    uint16_t in_bounds = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LE,
                                 end, s.w[1], WIRE_NONE, 0);
    uint16_t possible = sw_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, from_nz,
                                in_bounds, WIRE_NONE, 0);
    sw_node(OP_BRZ, 0, 0, possible, WIRE_NONE, WIRE_NONE, (int32_t)copy_char);
    sw_write_slot(j_slot, sw_const(0));

    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)match_loop);
    uint16_t j = sw_read_slot(j_slot);
    uint16_t j_more = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT,
                              j, from.w[1], WIRE_NONE, 0);
    sw_node(OP_BRZ, 0, 0, j_more, WIRE_NONE, WIRE_NONE, (int32_t)append_match);
    uint16_t sidx = sw_node(OP_ADD, FLAG_PURE, 0, i, j, WIRE_NONE, 0);
    uint16_t saddr = sw_array_elem_addr(p, s.w[0], sidx, line);
    uint16_t sc = sw_node(OP_MEM_LD, FLAG_PURE, aux, saddr, WIRE_NONE,
                          WIRE_NONE, 0);
    uint16_t faddr = sw_array_elem_addr(p, from.w[0], j, line);
    uint16_t fc = sw_node(OP_MEM_LD, FLAG_PURE, aux, faddr, WIRE_NONE,
                          WIRE_NONE, 0);
    uint16_t eq = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, sc, fc,
                          WIRE_NONE, 0);
    sw_node(OP_BRNZ, 0, 0, eq, WIRE_NONE, WIRE_NONE, (int32_t)match_next);
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)copy_char);

    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)match_next);
    sw_write_slot(j_slot, sw_node(OP_ADD, FLAG_PURE, 0, j, sw_const(1),
                                  WIRE_NONE, 0));
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)match_loop);

    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)copy_char);
    uint16_t schar_addr = sw_array_elem_addr(p, s.w[0], i, line);
    uint16_t schar = sw_node(OP_MEM_LD, FLAG_PURE, aux, schar_addr,
                             WIRE_NONE, WIRE_NONE, 0);
    uint16_t caddr = sw_array_elem_addr(p, dst, out_len, line);
    sw_node(OP_MEM_ST, 0, aux, caddr, WIRE_NONE, schar, 0);
    sw_write_slot(out_slot, sw_node(OP_ADD, FLAG_PURE, 0, out_len,
                                    sw_const(1), WIRE_NONE, 0));
    sw_write_slot(i_slot, sw_node(OP_ADD, FLAG_PURE, 0, i, sw_const(1),
                                  WIRE_NONE, 0));
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)loop);

    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)append_match);
    sw_write_slot(j_slot, sw_const(0));
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)app_loop);
    uint16_t aj = sw_read_slot(j_slot);
    uint16_t aj_more = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT,
                               aj, to.w[1], WIRE_NONE, 0);
    sw_node(OP_BRZ, 0, 0, aj_more, WIRE_NONE, WIRE_NONE, (int32_t)after_match);
    uint16_t aout = sw_read_slot(out_slot);
    uint16_t aroom = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT,
                             aout, sw_const(p->string_limit), WIRE_NONE, 0);
    sw_node(OP_BRZ, 0, 0, aroom, WIRE_NONE, WIRE_NONE, (int32_t)done);
    uint16_t taddr = sw_array_elem_addr(p, to.w[0], aj, line);
    uint16_t tch = sw_node(OP_MEM_LD, FLAG_PURE, aux, taddr, WIRE_NONE,
                           WIRE_NONE, 0);
    uint16_t daddr = sw_array_elem_addr(p, dst, aout, line);
    sw_node(OP_MEM_ST, 0, aux, daddr, WIRE_NONE, tch, 0);
    sw_write_slot(out_slot, sw_node(OP_ADD, FLAG_PURE, 0, aout, sw_const(1),
                                    WIRE_NONE, 0));
    sw_write_slot(j_slot, sw_node(OP_ADD, FLAG_PURE, 0, aj, sw_const(1),
                                  WIRE_NONE, 0));
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)app_loop);

    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)after_match);
    sw_write_slot(i_slot, sw_node(OP_ADD, FLAG_PURE, 0, i, from.w[1],
                                  WIRE_NONE, 0));
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)loop);

    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, (int32_t)done);
    SwVal out;
    memset(&out, 0, sizeof(out));
    out.type = SW_TYPE_STRING;
    out.n = 2;
    out.w[0] = dst;
    out.w[1] = sw_read_slot(out_slot);
    out.w[1] = sw_utf8_length(p, out, 1, line);
    return out;
}



/* S12: structural equality for nested optionals, with content comparison at
 * String/[Int] leaves. A value is equal when both tags are absent, or both
 * are present and the payloads compare equal recursively. */
static uint16_t sw_equal_body(SwiftParser *p, int type, SwVal a, SwVal b,
                                    int line) {
    if (sw_is_class(p, type)) {
        SwClass *cd = &p->classes[p->types[type].ref];
        if (!cd->equality_core) sw_die(line, "class '%s' requires static func ==", cd->name);
        uint16_t operands[] = {a.w[0], b.w[0]};
        return sw_call_flat(p, cd->equality_core, operands, 2, SW_TYPE_BOOL, NULL, 0, line).w[0];
    }
    if (type == SW_TYPE_DOUBLE || type == SW_TYPE_FLOAT || p->types[type].kind == SW_T_DATE) {
        uint16_t lhs = sw_double_bits(p, a.w[0], 1);
        uint16_t rhs = sw_double_bits(p, b.w[0], 1);
        return sw_node(OP_FCMP, FLAG_PURE | FLAG_BOOL, CC_EQ, lhs, rhs, WIRE_NONE, 0);
    }
    if (sw_is_optional(p, type)) {
        int inner = p->types[type].inner;
        int n = sw_type_nvals(p, inner);
        if (a.n != 1 + n || b.n != 1 + n)
            sw_die(line, "malformed optional comparison");
        uint16_t a_some = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE,
                                  a.w[0], sw_const(0), WIRE_NONE, 0);
        uint16_t b_some = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_NE,
                                  b.w[0], sw_const(0), WIRE_NONE, 0);
        uint16_t both_none = sw_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0,
            sw_node(OP_LNOT, FLAG_PURE | FLAG_BOOL, 0, a_some, WIRE_NONE, WIRE_NONE, 0),
            sw_node(OP_LNOT, FLAG_PURE | FLAG_BOOL, 0, b_some, WIRE_NONE, WIRE_NONE, 0),
            WIRE_NONE, 0);
        uint16_t both_some = sw_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0,
                                     a_some, b_some, WIRE_NONE, 0);
        SwVal ap, bp;
        memset(&ap, 0, sizeof(ap));
        memset(&bp, 0, sizeof(bp));
        ap.type = bp.type = inner;
        ap.n = bp.n = n;
        for (int i = 0; i < n; i++) {
            ap.w[i] = a.w[1 + i];
            bp.w[i] = b.w[1 + i];
        }
        /* A user-defined comparison must never run on absent payloads. */
        unsigned result = sw_new_slot(p->core);
        uint32_t done = cf_new_label(line);
        sw_write_slot(result, both_none);
        sw_node(OP_BRZ, 0, 0, both_some, WIRE_NONE, WIRE_NONE, done);
        sw_write_slot(result, sw_equal_value_wire(p, inner, ap, bp, line));
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
        return sw_read_slot(result);
    }
    unsigned custom = sw_is_enum(p, type) ? p->enums[p->types[type].ref].equality_core :
                      sw_is_struct(p, type) ? p->structs[p->types[type].ref].equality_core : 0;
    if (custom) {
        uint16_t args[MAX_CALL_ARGS];
        if (a.n != sw_type_nvals(p, type) || b.n != a.n || 2 * sw_value_arg_count(a.n) > MAX_CALL_ARGS)
            sw_die(line, "invalid operands for static ==");
        unsigned count = sw_value_args(p, &a, args, line);
        count += sw_value_args(p, &b, args + count, line);
        return sw_call_flat(p, custom, args, count, SW_TYPE_BOOL, NULL, 0, line).w[0];
    }
    if (sw_is_enum(p, type) && p->enums[p->types[type].ref].has_payload) {
        SwEnum *en = &p->enums[p->types[type].ref];
        if (!en->equatable) sw_die(line, "enum payload comparison requires Equatable");
        /* Only the selected case has valid payload words. In particular a
         * string address can overlap an integer in a different case. */
        unsigned result = sw_new_slot(p->core);
        uint32_t done = cf_new_label(line);
        sw_write_slot(result, sw_const(0));
        uint16_t same = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, a.w[0], b.w[0], WIRE_NONE, 0);
        sw_node(OP_BRZ, 0, 0, same, WIRE_NONE, WIRE_NONE, done);
        for (int i = 0; i < en->ncases; i++) {
            SwEnumCase *ec = &en->cases[i];
            if (!ec->nfields) continue;
            uint32_t next = cf_new_label(line);
            uint16_t active = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, a.w[0],
                                      sw_const(ec->value), WIRE_NONE, 0);
            sw_node(OP_BRZ, 0, 0, active, WIRE_NONE, WIRE_NONE, next);
            for (int j = 0; j < ec->nfields; j++) {
                int ft = ec->field_types[j], offset = 1 + ec->field_off[j];
                SwVal x = {.type = ft, .n = sw_type_nvals(p, ft)}, y = x;
                for (int k = 0; k < x.n; k++) {
                    x.w[k] = a.w[offset+k];
                    y.w[k] = b.w[offset+k];
                }
                uint16_t equal = sw_equal_value_wire(p, ft, x, y, line);
                sw_node(OP_BRZ, 0, 0, equal, WIRE_NONE, WIRE_NONE, done);
            }
            sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, next);
        }
        sw_write_slot(result, sw_const(1));
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
        return sw_read_slot(result);
    }
    if (sw_is_struct(p, type) && p->structs[p->types[type].ref].equatable) {
        SwStruct *sd = &p->structs[p->types[type].ref];
        uint16_t eq = sw_const(1);
        for (int i = 0; i < sd->nfields; i++) {
            int ft = sd->fields[i].type, n = sw_type_nvals(p, ft);
            SwVal x = {.type = ft, .n = n}, y = x;
            for (int j = 0; j < n; j++) {
                x.w[j] = a.w[sd->field_off[i] + j];
                y.w[j] = b.w[sd->field_off[i] + j];
            }
            uint16_t same = sw_equal_value_wire(p, ft, x, y, line);
            eq = sw_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, eq, same, WIRE_NONE, 0);
        }
        return eq;
    }
    if (p->types[type].kind == SW_T_URL) {
        uint16_t same = sw_string_compare(p, a, b, "==", line).w[0];
        uint16_t dir = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, a.w[2], b.w[2], WIRE_NONE, 0);
        return sw_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, same, dir, WIRE_NONE, 0);
    }
    if (sw_is_string(p, type) || p->types[type].kind == SW_T_DATA || p->types[type].kind == SW_T_USER_INFO_KEY || p->types[type].kind == SW_T_ATTRIBUTE_KEY ||
        p->types[type].kind == SW_T_SUBSTRING || p->types[type].kind == SW_T_CHARACTER || p->types[type].kind == SW_T_SCALAR)
        return sw_string_compare(p, a, b, "==", line).w[0];
    if (sw_is_array(p, type) || p->types[type].kind == SW_T_VALUE_ARRAY ||
        p->types[type].kind == SW_T_SET || p->types[type].kind == SW_T_DICT)
        return sw_array_equal_wire(p, a, b, line);
    int n = sw_type_nvals(p, type);
    if (a.n != n || b.n != n)
        sw_die(line, "comparison value has the wrong shape");
    uint16_t eq = sw_const(1);
    for (int i = 0; i < n; i++) {
        uint16_t c = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ,
                             a.w[i], b.w[i], WIRE_NONE, 0);
        eq = sw_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, eq, c, WIRE_NONE, 0);
    }
    return eq;
}


/* Inline ordinary comparisons. When a collection leads back to a type
 * already being expanded, call a shared comparison function for that type.
 * Its body must be emitted after the caller's contiguous node range. */
uint16_t sw_equal_value_wire(SwiftParser *p, int type, SwVal a, SwVal b, int line) {
    if (!sw_is_enum(p, type) && !sw_is_struct(p, type))
        return sw_equal_body(p, type, a, b, line);
    int *core = &p->equality_core[type];
    if (!*core) {
        *core = -1;
        uint16_t result = sw_equal_body(p, type, a, b, line);
        if (*core == -1) *core = 0;
        return result;
    }
    int n = sw_type_nvals(p, type);
    if (a.n != n || b.n != n || 2 * n > MAX_CALL_ARGS)
        sw_die(line, "invalid operands for recursive equality");
    if (*core == -1) {
        if (g_cf.core_count == MAX_CORES) sw_die(line, "too many comparison functions");
        *core = (int)g_cf.core_count++;
        p->pending_equality[p->equality_count++] = type;
    }
    uint16_t args[2 * SW_MAX_WIRES];
    for (int i = 0; i < n; i++) {
        args[i] = a.w[i];
        args[n+i] = b.w[i];
    }
    return sw_call_flat(p, *core, args, 2*n, SW_TYPE_BOOL, NULL, 0, line).w[0];
}

void sw_emit_equalities(SwiftParser *p) {
    IPCore *saved = p->core;
    for (int i = 0; i < p->equality_count; i++) {
        int type = p->pending_equality[i];
        SwType t = p->types[type];
        int line = t.kind == SW_T_ENUM ? p->enums[t.ref].decl_line : p->structs[t.ref].decl_line;
        int n = sw_type_nvals(p, type);
        IPCore *core = &g_cf.cores[p->equality_core[type]];
        cf_reset_core(core);
        snprintf(core->name, sizeof(core->name), "__swift_equal_%d", type);
        core->is_static = core->is_defined = true;
        core->ret_type = (CType){.base = TY_I64};
        core->num_params = (uint8_t)(2*n);
        core->param_offset = cf_reserve_param_types(core->num_params);
        for (int j = 0; j < 2*n; j++) {
            g_cf.param_types[core->param_offset+j] = (CType){.base = TY_I64};
            (void)sw_new_slot(core);
        }
        p->core = core;
        core->start_node = g_cf.node_count;
        SwVal a = {.type = type, .n = n}, b = a;
        for (int j = 0; j < n; j++) {
            a.w[j] = sw_read_slot(j);
            b.w[j] = sw_read_slot(n+j);
        }
        uint16_t equal = sw_equal_body(p, type, a, b, line);
        sw_node(OP_RET, 0, 0, equal, WIRE_NONE, WIRE_NONE, 0);
        core->end_node = g_cf.node_count;
        sw_batch_boundary();
    }
    p->core = saved;
}

/* Dictionaries use a base/count pair over immutable, interleaved key/value
 * words. A write publishes a new block so copies remain independent. */
int sw_dict_type(SwiftParser *p, int key, int value, int line) {
    if (key < 0 || value < 0) sw_die(line, "cannot infer dictionary entry type");
    int base = key;
    while (sw_is_optional(p, base)) base = p->types[base].inner;
    SwTKind k = p->types[base].kind;
    if (!(k == SW_T_STRUCT && p->structs[p->types[base].ref].hashable) &&
        k != SW_T_OBJECT_ID && k != SW_T_INT && k != SW_T_STRING && k != SW_T_CHARACTER && k != SW_T_UUID && k != SW_T_USER_INFO_KEY && k != SW_T_ATTRIBUTE_KEY && k != SW_T_URL &&
        k != SW_T_BOOL && !sw_fixed_integer(p, base))
        sw_die(line, "unsupported dictionary key type");
    if (sw_type_has_param(p, value)) sw_die(line, "unsupported dictionary value type");
    int type = sw_type_intern(p, SW_T_DICT, key, value);
    /* A dictionary is always a base/count pair. Its payload stride is
     * needed only after declarations, when forward references resolve. */
    int leaf = value;
    while (sw_is_optional(p, leaf)) leaf = p->types[leaf].inner;
    if ((sw_is_struct(p, base) && p->structs[p->types[base].ref].pending_layout) ||
        (sw_is_struct(p, leaf) && p->structs[p->types[leaf].ref].pending_layout) ||
        (sw_is_enum(p, leaf) && p->enums[p->types[leaf].ref].pending_layout)) {
        if (!p->pending_dict_line[type]) p->pending_dict_line[type] = line;
    } else if (sw_type_nvals(p, key) > SW_MAX_WIRES) {
        sw_die(line, "unsupported dictionary key width");
    } else if (sw_type_nvals(p, value) >= SW_MAX_WIRES) {
        sw_die(line, "unsupported dictionary value type");
    }
    return type;
}

static void dict_mutable(SwiftParser *p, SwVal dict, int line) {
    if (!sw_mutable_receiver(p, dict))
        sw_die(line, "dictionary mutation requires a variable");
}

static uint16_t sw_element_offset(uint16_t index, int stride) {
    return sw_node(OP_MUL, FLAG_PURE, 0, index, sw_const(stride), WIRE_NONE, 0);
}

/* Inline a single-expression transform. Allocate at the first produced
 * element, when both the result stride and the input count are available. */
static int sw_transform_parameter(SwiftParser *p, char name[48]) {
    if (p->lex.t.kind == SW_ID) {
        SwLexer look = p->lex;
        sw_next(&look);
        if ((look.t.kind == SW_ID && !strcmp(look.t.text, "in")) || !strcmp(look.t.text, "->")) {
            cf_str_copy(name, 48, p->lex.t.text);
            p->lex = look;
            int type = sw_accept_sym(p, "->") ? sw_parse_type(p) : SW_TYPE_INVALID;
            sw_expect_word(p, "in");
            return type;
        }
    }
    return SW_TYPE_INVALID;
}

/* The input collection or optional owns the element throughout the
 * nonescaping transform. Only a result that escapes needs its own retain. */
static void sw_transform_binding(SwiftParser *p, const char *name, SwVal item, int line) {
    sw_add_local(p, name, item.type, (SwVal){.type = SW_TYPE_INVALID}, line);
    sw_write_var(p, &p->vars[p->var_count - 1], item);
}

/* Each explicit return joins the current iteration, including returns
 * from guard and switch arms inside nested transforms. */
SwVal sw_transform_body(SwiftParser *p, int declared, int elem, int compact, int line) {
    int statements = 0;
    if (p->lex.t.kind == SW_ID && (!strcmp(p->lex.t.text, "if") || !strcmp(p->lex.t.text, "switch"))) {
        SwLexer look = p->lex;
        int depth = 0;
        while (look.t.kind != SW_EOF) {
            if (look.t.kind == SW_SYM && !strcmp(look.t.text, "{")) depth++;
            if (look.t.kind == SW_SYM && !strcmp(look.t.text, "}") && --depth < 0) break;
            if (look.t.kind == SW_ID && !strcmp(look.t.text, "return")) {
                statements = 1;
                break;
            }
            sw_next(&look);
        }
    }
    if (p->lex.t.kind != SW_ID || (strcmp(p->lex.t.text, "var") && strcmp(p->lex.t.text, "let") &&
        strcmp(p->lex.t.text, "guard") && !statements)) {
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "return")) sw_next(&p->lex);
        SwVal value = sw_typed_expr(p, declared);
        (void)sw_accept_sym(p, ";");
        return value;
    }
    return sw_transform_statements(p, declared, elem, compact, line);
}

SwVal sw_transform_statements(SwiftParser *p, int declared, int elem, int compact, int line) {
    SwTransformScope *outer = p->transform;
    SwTransformScope scope = {.core = p->core, .cleanup = p->cleanup, .first = p->var_count,
                              .done = cf_new_label(line), .type = declared, .hint = elem, .compact = compact};
    p->transform = &scope;
    int floor = p->break_floor;
    p->break_floor = p->break_depth;
    while (p->lex.t.kind != SW_SYM || strcmp(p->lex.t.text, "}")) {
        if (p->lex.t.kind == SW_EOF) sw_die(line, "unterminated transform");
        sw_stmt(p);
    }
    if (declared == SW_TYPE_VOID) {
        sw_release_locals(p, scope.first, line);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, scope.done);
        p->break_floor = floor;
        p->transform = outer;
        p->var_count = scope.first;
        return sw_void_value();
    }
    if (!scope.returns) sw_die(line, "expected return in transform closure");
    /* Falling through a value-producing closure cannot produce a value. */
    sw_node(OP_BREAKPOINT, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
    if (scope.pending_nil) {
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, scope.nil_label);
        for (int j = 0; j < sw_type_nvals(p, scope.type); j++) sw_write_slot(scope.slots[j], sw_const(0));
    }
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, scope.done);
    p->break_floor = floor;
    p->transform = outer;
    p->var_count = scope.first;
    SwVal value = {.type = scope.type, .n = sw_type_nvals(p, scope.type)};
    for (int i = 0; i < value.n; i++) value.w[i] = sw_read_slot(scope.slots[i]);
    if (sw_managed_type(p, value.type)) sw_owned_result(p, value, line);
    return value;
}

uint16_t sw_character_predicate(SwiftParser *p, SwVal item, int line) {
    unsigned first = p->var_count;
    SwCleanup scope;
    sw_cleanup_begin(p, &scope);
    sw_expect_sym(p, "{");
    char name[48] = "$0";
    (void)sw_transform_parameter(p, name);
    if (item.type < 0 || (p->types[item.type].kind != SW_T_SCALAR && p->types[item.type].kind != SW_T_STRING_INDEX))
        item.type = sw_type_intern(p, SW_T_CHARACTER, 0, 0);
    sw_transform_binding(p, name, item, line);
    SwVal value = sw_transform_body(p, SW_TYPE_BOOL, item.type, 0, line);
    sw_expect_sym(p, "}");
    uint16_t test = sw_bool_wire(p, value, "character predicate", line);
    sw_release_locals(p, first, line);
    p->var_count = first;
    sw_cleanup_end(p, &scope, line);
    return test;
}

SwVal sw_with_data_bytes(SwiftParser *p, SwVal data, int line) {
    int parens = sw_accept_sym(p, "(");
    sw_expect_sym(p, "{");
    char name[48] = "$0";
    int declared = sw_transform_parameter(p, name);
    unsigned first = p->var_count;
    SwVal buffer = {.type = sw_type_intern(p, SW_T_RAW_BUFFER, 0, 0), .n = 2,
                    .w = {sw_packed_bytes(p, data, 0, line), data.w[1]}};
    sw_transform_binding(p, name, buffer, line);
    SwVal result = sw_transform_body(p, declared, buffer.type, 0, line);
    if (declared >= 0) result = sw_convert(p, result, declared, line);
    sw_expect_sym(p, "}");
    if (parens) sw_expect_sym(p, ")");
    p->var_count = first;
    result.lv_var = NULL;
    return result;
}

SwVal sw_optional_transform(SwiftParser *p, SwVal input, int flat, int line) {
    int parens = sw_accept_sym(p, "(");
    if (flat && parens && p->lex.t.kind == SW_ID &&
        (!strcmp(p->lex.t.text, "Int32") || !strcmp(p->lex.t.text, "UInt32") || !strcmp(p->lex.t.text, "UInt8"))) {
        SwTKind kind = p->types[sw_named_type(p, p->lex.t.text)].kind;
        sw_next(&p->lex);
        sw_expect_sym(p, ".");
        sw_expect_word(p, "init");
        sw_expect_sym(p, "(");
        sw_expect_word(p, "exactly");
        sw_expect_sym(p, ":");
        sw_expect_sym(p, ")");
        sw_expect_sym(p, ")");
        SwVal payload = {.type = p->types[input.type].inner, .n = 1, .w = {input.w[1]}};
        SwVal result = sw_exact_integer(p, payload, kind, line);
        result.w[0] = sw_node(OP_AND, FLAG_PURE | FLAG_BOOL, 0, input.w[0], result.w[0], WIRE_NONE, 0);
        result.w[1] = sw_node(OP_MUX, FLAG_PURE, 0, result.w[1], sw_const(0), result.w[0], 0);
        return result;
    }
    int elem = p->types[input.type].inner;
    uint32_t none = cf_new_label(line), done = cf_new_label(line);
    sw_node(OP_BRZ, 0, 0, input.w[0], WIRE_NONE, WIRE_NONE, none);
    unsigned saved = p->var_count;
    SwCleanup scope;
    sw_cleanup_begin(p, &scope);
    SwVal item = {.type = elem, .n = input.n - 1};
    for (int j = 0; j < item.n; j++) item.w[j] = input.w[j+1];
    SwVal value;
    if (parens && p->lex.t.kind == SW_ID) value = sw_unary_transform(p, item, line);
    else {
        sw_expect_sym(p, "{");
        char name[48] = "$0";
        int declared = sw_transform_parameter(p, name);
        sw_transform_binding(p, name, item, line);
        value = sw_transform_body(p, declared, elem, flat, line);
        if (declared >= 0) value = sw_convert(p, value, declared, line);
        p->var_count = saved;
        sw_expect_sym(p, "}");
    }
    if (parens) sw_expect_sym(p, ")");
    if (value.type < 0) sw_die(line, "expected an optional transform result");
    if (sw_managed_type(p, value.type)) sw_retain_value(p, value, line);
    sw_cleanup_end(p, &scope, line);
    int wrap = !flat || !sw_is_optional(p, value.type);
    if (value.n + wrap > SW_MAX_WIRES) sw_die(line, "optional transform result too wide");
    SwVal out = {.type = wrap ? sw_type_intern(p, SW_T_OPTIONAL, 0, value.type) : value.type,
                 .n = value.n + wrap};
    unsigned slots[SW_MAX_WIRES];
    for (int i = 0; i < out.n; i++) {
        slots[i] = sw_new_slot(p->core);
        sw_write_slot(slots[i], i < wrap ? sw_const(1) : value.w[i-wrap]);
    }
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, none);
    for (int i = 0; i < out.n; i++) sw_write_slot(slots[i], sw_const(0));
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    for (int i = 0; i < out.n; i++) out.w[i] = sw_read_slot(slots[i]);
    if (sw_managed_type(p, out.type)) sw_owned_result(p, out, line);
    return out;
}

static SwVal sw_project_component(SwiftParser *p, SwVal item, int line) {
    int elem = item.type;
    SwVal value;
    sw_expect_sym(p, ".");
    SwToken member = p->lex.t;
    sw_next(&p->lex);
    if (sw_float_property(&item, member.text, &value)) return value;
    if ((sw_is_string(p, elem) || p->types[elem].kind == SW_T_SUBSTRING) &&
        !strcmp(member.text, "count")) {
        value = (SwVal){.type = SW_TYPE_INT, .n = 1, .w = {sw_utf8_length(p, item, 0, line)}};
    } else if (sw_is_protocol(p, elem)) {
        SwProtocol *pr = &p->protocols[p->types[elem].ref];
        int pi = sw_protocol_prop_index(pr, member.text);
        if (pi < 0) sw_die(line, "unknown protocol key path");
        value = sw_proto_get_property(p, pr, &pr->props[pi], item, line);
    } else if (sw_is_enum(p, elem)) {
        SwEnum *en = &p->enums[p->types[elem].ref];
        int mi = sw_enum_method_index(en, member.text);
        if (mi < 0 || !en->methods[mi].is_getter) sw_die(line, "unknown enum key path");
        value = sw_value_call_method(p, elem, en->name, &en->methods[mi], item, line);
    } else {
        if (!sw_is_struct(p, elem)) sw_die(line, "collection key path requires a struct or enum");
        SwStruct *sd = &p->structs[p->types[elem].ref];
        int fi = sw_struct_field_index(sd, member.text);
        int mi = fi < 0 ? sw_struct_method_index(sd, member.text) : -1;
        if (fi >= 0) value = sw_struct_field(p, item, fi);
        else if (mi >= 0 && sd->methods[mi].is_getter)
            value = sw_value_call_method(p, elem, sd->name, &sd->methods[mi], item, line);
        else sw_die(line, "unknown collection key path");
    }
    return value;
}

static SwVal sw_project_member(SwiftParser *p, SwVal item, int line) {
    do {
        item = sw_project_component(p, item, line);
    } while (p->lex.t.kind == SW_SYM && !strcmp(p->lex.t.text, "."));
    return item;
}

static SwVal sw_transform_loop(SwiftParser *p, SwVal input, SwTransform op, int line,
                               SwLexer *first, int backwards, unsigned visible, const SwVal *zip) {
    int lazy_filter = op == SW_LAZY_FILTER;
    uint16_t limit = WIRE_NONE;
    SwLexer consumer = {0};
    if (lazy_filter && !strcmp(p->lex.t.text, "{")) {
        /* Evaluate a prefix count once, outside the predicate scope. */
        SwLexer body = p->lex;
        sw_skip_block(p);
        if (sw_accept_sym(p, ".") && p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "prefix")) {
            sw_next(&p->lex);
            limit = sw_slice_count(p, 0, line);
            consumer = p->lex;
        }
        p->lex = body;
    }
    if (lazy_filter) op = SW_FILTER;
    int map_values = op == SW_MAP_VALUES;
    if (map_values) op = SW_MAP;
    int reverse = op == SW_LAST_INDEX || backwards;
    int into = 0, inline_closure = 0;
    char binary[2] = {0};
    unsigned length = 0;
    int dictionary_result = 0;
    int counting = op == SW_COUNT_WHERE;
    int prefix = op == SW_PREFIX_COUNT;
    int all = op == SW_ALL_SATISFY || prefix;
    int search = op == SW_LAST_INDEX || op == SW_FIRST_INDEX || all;
    int accumulator = SW_TYPE_INVALID;
    unsigned result = 0;
    if (counting) {
        result = sw_new_slot(p->core);
        sw_write_slot(result, sw_const(0));
    } else if (op == SW_REDUCE) {
        sw_expect_sym(p, "(");
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "into")) {
            SwLexer saved = p->lex;
            sw_next(&p->lex);
            into = sw_accept_sym(p, ":");
            if (!into) p->lex = saved;
        }
        int hint = p->expression_type;
        if (sw_is_optional(p, hint)) hint = p->types[hint].inner;
        SwVal initial = sw_expr(p, 1);
        if (initial.integer_literal && sw_fixed_integer(p, hint))
            initial = sw_convert(p, initial, hint, line);
        inline_closure = sw_accept_sym(p, ",");
        if (!inline_closure) sw_expect_sym(p, ")");
        else if (!into && p->lex.t.kind == SW_SYM && strlen(p->lex.t.text) == 1 &&
                 strchr("+-*/", p->lex.t.text[0])) {
            binary[0] = p->lex.t.text[0];
            sw_next(&p->lex);
            int element = sw_collection_element(p, input.type);
            if (initial.integer_literal && (element == SW_TYPE_DOUBLE || element == SW_TYPE_FLOAT))
                initial = sw_convert(p, initial, element, line);
        }
        if (initial.integer_literal && (p->expression_type == SW_TYPE_DOUBLE ||
            (zip && p->expression_type < 0 && sw_collection_element(p, input.type) == SW_TYPE_DOUBLE &&
             sw_collection_element(p, zip->type) == SW_TYPE_DOUBLE)))
            initial = sw_convert(p, initial, SW_TYPE_DOUBLE, line);
        if (into && initial.type == SW_TYPE_EMPTY_DICT) {
            int target = p->expression_type;
            if (target < 0 || p->types[target].kind != SW_T_DICT) target = input.type;
            initial = sw_convert(p, initial, target, line);
        }
        accumulator = initial.type;
        dictionary_result = into && accumulator >= 0 && p->types[accumulator].kind == SW_T_DICT;
        if (dictionary_result) {
            if (sw_managed_type(p, accumulator)) sw_die(line, "managed dictionary accumulator is unsupported");
            length = sw_new_slot(p->core);
            sw_write_slot(length, initial.w[1]);
        } else if (accumulator != SW_TYPE_INT && accumulator != SW_TYPE_BOOL && accumulator != SW_TYPE_DOUBLE &&
                   !sw_fixed_integer(p, accumulator))
            sw_die(line, "reduce requires an integer, Bool or Double accumulator");
        result = sw_new_slot(p->core);
        sw_write_slot(result, initial.w[0]);
    }
    int collect = op == SW_COLLECT;
    int parens = !collect && (inline_closure || sw_accept_sym(p, "("));
    if (parens && (op == SW_FIRST_INDEX || op == SW_LAST_INDEX) && !strcmp(p->lex.t.text, "of")) {
        int elem = sw_collection_element(p, input.type);
        if (elem < 0 || input.n != 2) sw_die(line, "expected an indexed collection");
        sw_next(&p->lex);
        sw_expect_sym(p, ":");
        SwVal needle = sw_convert(p, sw_typed_expr(p, elem), elem, line);
        sw_expect_sym(p, ")");
        return sw_index_of(p, input, needle, reverse, line);
    }
    if (parens && prefix) {
        sw_expect_word(p, "while");
        sw_expect_sym(p, ":");
    } else if (parens && (counting || (search && !all) || op == SW_REMOVE_WHERE)) {
        if (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "where")) sw_die(line, "expected where:");
        sw_next(&p->lex);
        sw_expect_sym(p, ":");
    }
    int path = parens && (counting || search || op == SW_REMOVE_WHERE || op == SW_FILTER || op == SW_MAP ||
                          op == SW_FLAT_MAP || op == SW_COMPACT_MAP) && sw_accept_sym(p, "\\");
    int function = parens && !path && p->lex.t.kind == SW_ID;
    if (!collect && !binary[0] && !path && !function) sw_expect_sym(p, "{");
    char name[48] = "$0";
    SwType source = p->types[input.type];
    char second[48] = "";
    int declared = SW_TYPE_INVALID;
    SwLexer look = p->lex;
    sw_next(&look);
    if (!collect && !function && !path && p->lex.t.kind == SW_ID && !strcmp(look.t.text, ",")) {
        if (source.kind == SW_T_ENUMERATED && op != SW_MAP && op != SW_COMPACT_MAP && op != SW_REDUCE)
            sw_die(line, "expected map or compactMap on enumerated elements");
        cf_str_copy(name, sizeof(name), p->lex.t.text);
        sw_next(&p->lex);
        sw_expect_sym(p, ",");
        if (p->lex.t.kind != SW_ID) sw_die(line, "expected an element binding");
        cf_str_copy(second, sizeof(second), p->lex.t.text);
        sw_next(&p->lex);
        if (sw_accept_sym(p, "->")) declared = sw_parse_type(p);
        sw_expect_word(p, "in");
    } else if (!collect && !function && !binary[0]) declared = sw_transform_parameter(p, name);
    if (map_values && declared < 0 && p->expression_type >= 0) {
        SwType expected = p->types[p->expression_type];
        if (expected.kind == SW_T_DICT && expected.ref == source.ref &&
            sw_is_enum(p, expected.inner))
            declared = expected.inner;
    }
    int scalars = source.kind == SW_T_SCALAR_VIEW || source.kind == SW_T_SCALAR_ARRAY ||
                  source.kind == SW_T_SCALAR_SLICE;
    int text = scalars || source.kind == SW_T_STRING || source.kind == SW_T_SUBSTRING;
    int range = source.kind == SW_T_RANGE;
    if (range) {
        if (source.ref != SW_TYPE_INT || source.inner)
            sw_die(line, "expected a half-open Int range for collection transform");
        input.w[1] = sw_node(OP_SUB, FLAG_PURE, 0, input.w[1], input.w[0], WIRE_NONE, 0);
    }
    int dict = source.kind == SW_T_DICT;
    int elem = range || sw_is_array(p, input.type) ? SW_TYPE_INT : source.inner;
    if (source.kind == SW_T_KEYS) elem = source.ref;
    if (text) elem = sw_type_intern(p, scalars ? SW_T_SCALAR : SW_T_CHARACTER, 0, 0);
    if (map_values) {
        if (sw_managed_type(p, source.ref) || sw_managed_type(p, elem))
            sw_die(line, "managed dictionary transforms are unsupported");
        dict = 0;
    } else if (dict) {
        elem = sw_entry_type(p, source, line);
        if (sw_managed_type(p, elem)) sw_die(line, "managed dictionary transforms are unsupported");
    }
    unsigned index = sw_new_slot(p->core), count = 0, base = 0;
    uint16_t last = reverse ? sw_node(OP_SUB, FLAG_PURE, 0, input.w[1], sw_const(1), WIRE_NONE, 0) : sw_const(0);
    sw_write_slot(index, last);
    if (!counting && !search && op != SW_REDUCE && op != SW_FOR_EACH) {
        count = sw_new_slot(p->core);
        base = sw_new_slot(p->core);
        sw_write_slot(count, sw_const(0));
        sw_write_slot(base, sw_const(0));
        if (op == SW_FLAT_MAP) {
            result = sw_new_slot(p->core);
            sw_write_slot(result, sw_const(0));
        }
    }
    uint32_t loop = cf_new_label(line), done = cf_new_label(line);
    uint32_t next = cf_new_label(line), store = cf_new_label(line);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
    if (limit != WIRE_NONE) {
        uint16_t full = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, sw_read_slot(count), limit, WIRE_NONE, 0);
        sw_node(OP_BRNZ, 0, 0, full, WIRE_NONE, WIRE_NONE, done);
    }
    uint16_t i = sw_read_slot(index);
    uint16_t more = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, i, input.w[1], WIRE_NONE, 0);
    sw_node(OP_BRZ, 0, 0, more, WIRE_NONE, WIRE_NONE, done);
    SwVal item = {.type = elem, .n = sw_type_nvals(p, elem)};
    SwVal key = {0};
    uint16_t after = WIRE_NONE;
    if (text) {
        item.w[0] = sw_array_elem_addr(p, input.w[0], i, line);
        uint16_t lead = sw_node(OP_MEM_LD, FLAG_PURE, sw_mem_aux_i64(), item.w[0], WIRE_NONE, WIRE_NONE, 0);
        after = sw_utf8_next(i, lead);
        item.w[1] = sw_node(OP_SUB, FLAG_PURE, 0, after, i, WIRE_NONE, 0);
    } else if (range) item.w[0] = sw_node(OP_ADD, FLAG_PURE, 0, input.w[0], i, WIRE_NONE, 0);
    else {
        /* mapValues borrows the payload directly, including array values
         * that cannot appear in a user-defined tuple. */
        if (map_values) {
            key.type = source.ref;
            key.n = sw_type_nvals(p, key.type);
        }
        uint16_t src = sw_sequence_address(p, input, i, key.n + item.n, line);
        for (int j = 0; j < key.n; j++)
            key.w[j] = sw_node(OP_MEM_LD, FLAG_PURE, sw_mem_aux_i64(), src, WIRE_NONE, WIRE_NONE, j*8);
        for (int j = 0; j < item.n; j++)
            item.w[j] = sw_node(OP_MEM_LD, FLAG_PURE, sw_mem_aux_i64(), src, WIRE_NONE, WIRE_NONE, (key.n + j)*8);
    }
    if (zip) {
        int types[] = {elem, sw_collection_element(p, zip->type)};
        char labels[][48] = {"0", "1"};
        elem = sw_tuple_type(p, types, labels, 2, line);
        int width = sw_type_nvals(p, types[1]);
        uint16_t addr = sw_sequence_address(p, *zip, i, width, line);
        for (int j = 0; j < width; j++)
            item.w[item.n++] = sw_node(OP_MEM_LD, FLAG_PURE, sw_mem_aux_i64(), addr, WIRE_NONE, WIRE_NONE, j*8);
        item.type = elem;
        if (op != SW_REDUCE && !second[0] && !strcmp(name, "$0")) strcpy(second, "$1");
    }
    if (source.kind == SW_T_ENUMERATED && (!second[0] || op == SW_REDUCE)) {
        if (item.n >= SW_MAX_WIRES) sw_die(line, "enumerated tuple exceeds wire limit");
        int types[] = {SW_TYPE_INT, elem};
        char labels[][48] = {"offset", "element"};
        elem = sw_tuple_type(p, types, labels, 2, line);
        memmove(item.w + 1, item.w, item.n * sizeof(item.w[0]));
        item.w[0] = i;
        item.n++;
        item.type = elem;
    }
    unsigned saved = p->var_count;
    char hidden[SW_MAX_VARS];
    for (unsigned k = visible; k < saved; k++) {
        hidden[k] = p->vars[k].name[0];
        p->vars[k].name[0] = 0;
    }
    SwCleanup scope;
    sw_cleanup_begin(p, &scope);
    uint32_t rejected = UINT32_MAX;
    SwVal value;
    if (collect) value = item;
    else if (binary[0]) {
        SwVal acc = {.type = accumulator, .n = 1, .w = {sw_read_slot(result)}};
        value = sw_binary(p, acc, binary, item, line);
    } else if (function) {
        if (op == SW_REDUCE) sw_die(line, "expected a reduce closure");
        value = sw_unary_transform(p, item, line);
    } else if (path) {
        value = sw_project_member(p, item, line);
    } else {
        if (op == SW_REDUCE) {
            SwVal acc = {.type = accumulator, .n = 1, .w = {sw_read_slot(result)}};
            if (dictionary_result) acc.w[acc.n++] = sw_read_slot(length);
            sw_add_local(p, name, accumulator, acc, line);
            if (into) p->vars[p->var_count - 1].is_var = 1;
            sw_transform_binding(p, second[0] ? second : "$1", item, line);
        } else if (second[0] && source.kind != SW_T_ENUMERATED) {
            if (!sw_is_struct(p, elem) || !p->structs[p->types[elem].ref].is_tuple ||
                p->structs[p->types[elem].ref].nfields != 2)
                sw_die(line, "two transform parameters require a pair");
            sw_transform_binding(p, name, sw_struct_field(p, item, 0), line);
            sw_transform_binding(p, second, sw_struct_field(p, item, 1), line);
        } else if (second[0]) {
            SwVal offset = {.type = SW_TYPE_INT, .n = 1, .w = {i}};
            sw_transform_binding(p, name, offset, line);
            sw_transform_binding(p, second, item, line);
        } else sw_transform_binding(p, name, item, line);
        /* Explicit result types allow arbitrary early returns. The short
         * rejection path only handles an inferred nil or false result. */
        if (declared < 0 && (op == SW_COMPACT_MAP || all) &&
            p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "guard")) {
            sw_next(&p->lex);
            rejected = cf_new_label(line);
            sw_condition_clauses(p, rejected);
            sw_expect_word(p, "else");
            sw_expect_sym(p, "{");
            sw_expect_word(p, "return");
            sw_expect_word(p, all ? "false" : "nil");
            sw_expect_sym(p, "}");
        }
        if (into) {
            /* Bare returns end this iteration and preserve all mutations. */
            sw_transform_statements(p, SW_TYPE_VOID, elem, 0, line);
            value = sw_read_var(p, &p->vars[saved]);
        } else value = sw_transform_body(p, declared, elem, op == SW_COMPACT_MAP, line);
        if (declared >= 0) value = sw_convert(p, value, declared, line);
        sw_expect_sym(p, "}");
    }
    for (unsigned k = visible; k < saved; k++) p->vars[k].name[0] = hidden[k];
    if (parens) sw_expect_sym(p, ")");
    if (counting || search || op == SW_REDUCE || op == SW_FOR_EACH) {
        if (counting) {
            uint16_t match = sw_bool_wire(p, value, "count predicate", line);
            sw_write_slot(result, sw_node(OP_ADD, FLAG_PURE, 0, sw_read_slot(result), match, WIRE_NONE, 0));
        }
        if (op == SW_REDUCE) {
            value = sw_convert(p, value, accumulator, line);
            sw_write_slot(result, value.w[0]);
            if (dictionary_result) sw_write_slot(length, value.w[1]);
        }
        sw_release_locals(p, saved, line);
        p->var_count = saved;
        if (all) {
            uint16_t ok = sw_bool_wire(p, value, "allSatisfy predicate", line);
            if (rejected != UINT32_MAX) {
                unsigned pass = sw_new_slot(p->core);
                sw_write_slot(pass, ok);
                sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, next);
                sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, rejected);
                sw_write_slot(pass, sw_const(0));
                sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, next);
                ok = sw_read_slot(pass);
            }
            value.w[0] = ok;
        }
        sw_cleanup_end(p, &scope, line);
        if (search) {
            uint16_t match = sw_bool_wire(p, value, "index predicate", line);
            sw_node(all ? OP_BRZ : OP_BRNZ, 0, 0, match, WIRE_NONE, WIRE_NONE, done);
        }
        sw_write_slot(index, text ? after : sw_node(reverse ? OP_SUB : OP_ADD, FLAG_PURE, 0, i, sw_const(1), WIRE_NONE, 0));
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
        if (op == SW_FOR_EACH) return sw_void_value();
        if (dictionary_result)
            return (SwVal){.type = accumulator, .n = 2, .w = {sw_read_slot(result), sw_read_slot(length)}};
        if (counting || op == SW_REDUCE)
            return (SwVal){.type = counting ? SW_TYPE_INT : accumulator, .n = 1, .w = {sw_read_slot(result)}};
        uint16_t pos = sw_read_slot(index);
        if (prefix) return (SwVal){.type = SW_TYPE_INT, .n = 1, .w = {pos}};
        if (all) {
            uint16_t passed = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, pos, input.w[1], WIRE_NONE, 0);
            return (SwVal){.type = SW_TYPE_BOOL, .n = 1, .w = {passed}};
        }
        uint16_t found = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, pos, input.w[1], WIRE_NONE, 0);
        if (range) pos = sw_node(OP_ADD, FLAG_PURE, 0, input.w[0], pos, WIRE_NONE, 0);
        pos = sw_node(OP_MUX, FLAG_PURE, 0, pos, sw_const(0), found, 0);
        return (SwVal){.type = sw_type_intern(p, SW_T_OPTIONAL, 0, SW_TYPE_INT), .n = 2,
                       .w = {found, pos}};
    }
    if (op == SW_FILTER || op == SW_REMOVE_WHERE) {
        uint16_t keep = sw_bool_wire(p, value, "filter predicate", line);
        sw_node(op == SW_FILTER ? OP_BRZ : OP_BRNZ, 0, 0, keep, WIRE_NONE, WIRE_NONE, next);
        /* A key path applied to a lazy filter needs no intermediate
         * buffer of (possibly wide) source elements. */
        if (limit != WIRE_NONE) p->lex = consumer;
        if (lazy_filter && !strcmp(p->lex.t.text, ".")) {
            SwLexer saved_lex = p->lex;
            sw_next(&p->lex);
            if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "map")) {
                sw_next(&p->lex);
                if (sw_accept_sym(p, "(") && sw_accept_sym(p, "\\")) {
                    value = sw_project_member(p, item, line);
                    sw_expect_sym(p, ")");
                    op = SW_MAP;
                } else p->lex = saved_lex;
            } else p->lex = saved_lex;
        }
        if (op != SW_MAP) value = item;
    } else if (op == SW_COMPACT_MAP && sw_is_optional(p, value.type)) {
        sw_node(OP_BRZ, 0, 0, value.w[0], WIRE_NONE, WIRE_NONE, next);
        value.type = p->types[value.type].inner;
        value.n--;
        memmove(value.w, value.w + 1, value.n * sizeof(value.w[0]));
    }
    if (first) {
        p->lex = *first;
        int wrapped = sw_accept_sym(p, "(");
        if (wrapped) {
            sw_expect_word(p, "where");
            sw_expect_sym(p, ":");
        }
        if (wrapped || !strcmp(p->lex.t.text, "{")) {
            sw_expect_sym(p, "{");
            char param[48] = "$0";
            (void)sw_transform_parameter(p, param);
            for (unsigned k = saved; k < p->var_count; k++) p->vars[k].name[0] = 0;
            sw_transform_binding(p, param, value, line);
            SwVal predicate = sw_transform_body(p, SW_TYPE_BOOL, value.type, 0, line);
            sw_expect_sym(p, "}");
            if (wrapped) sw_expect_sym(p, ")");
            uint16_t match = sw_bool_wire(p, predicate, "first predicate", line);
            sw_node(OP_BRZ, 0, 0, match, WIRE_NONE, WIRE_NONE, next);
        }
        *first = p->lex;
    }
    int type;
    if (op == SW_FLAT_MAP) {
        type = value.type;
        if (type >= 0 && p->types[type].kind == SW_T_SET)
            type = sw_array_type(p, p->types[type].ref, line);
        if (type < 0 || (!sw_is_array(p, type) && p->types[type].kind != SW_T_VALUE_ARRAY))
            sw_die(line, "flatMap requires an array or set result");
        if (sw_is_array(p, type)) type = sw_array_type(p, SW_TYPE_INT, line);
        int width = sw_is_array(p, type) ? 1 : sw_type_nvals(p, p->types[type].inner);
        sw_node(OP_BRZ, 0, 0, value.w[1], WIRE_NONE, WIRE_NONE, next);
        uint16_t n = sw_read_slot(count), capacity = sw_read_slot(result);
        uint16_t total = sw_node(OP_ADD, FLAG_PURE, 0, n, value.w[1], WIRE_NONE, 0);
        uint16_t fits = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LS, total, capacity, WIRE_NONE, 0);
        sw_node(OP_BRNZ, 0, 0, fits, WIRE_NONE, WIRE_NONE, store);
        /* Grow geometrically, copying the populated prefix only on growth. */
        uint16_t doubled = sw_node(OP_ADD, FLAG_PURE, 0, capacity, capacity, WIRE_NONE, 0);
        uint16_t larger = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_HI, total, doubled, WIRE_NONE, 0);
        uint16_t size = sw_node(OP_MUX, FLAG_PURE, 0, total, doubled, larger, 0);
        uint16_t buf = sw_field_arena_alloc_words(p, sw_element_offset(size, width), line);
        uint32_t empty = cf_new_label(line);
        sw_node(OP_BRZ, 0, 0, n, WIRE_NONE, WIRE_NONE, empty);
        sw_array_copy_dynamic(p, buf, sw_read_slot(base), sw_element_offset(n, width), line);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, empty);
        sw_write_slot(base, buf);
        sw_write_slot(result, size);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, store);
        if (sw_managed_type(p, type)) sw_retain_value(p, value, line);
        uint16_t dest = sw_array_elem_addr(p, sw_read_slot(base), sw_element_offset(n, width), line);
        sw_array_copy_dynamic(p, dest, value.w[0], sw_element_offset(value.w[1], width), line);
        sw_write_slot(count, total);
    } else {
        type = map_values ? sw_dict_type(p, key.type, value.type, line) :
               (dict || source.kind == SW_T_SET) && op == SW_FILTER ? input.type : sw_array_type(p, value.type, line);
        if (sw_managed_type(p, value.type)) sw_retain_value(p, value, line);
        value = sw_copy_aggregate_field(p, value, value.type, line);
        if (map_values) {
            if (value.n + key.n > SW_MAX_WIRES) sw_die(line, "mapped dictionary entry exceeds wire limit");
            memmove(value.w + key.n, value.w, value.n * sizeof(value.w[0]));
            memcpy(value.w, key.w, key.n * sizeof(key.w[0]));
            value.n += key.n;
        }
        uint16_t n = sw_read_slot(count);
        sw_node(OP_BRNZ, 0, 0, n, WIRE_NONE, WIRE_NONE, store);
        uint16_t capacity = input.w[1];
        if (limit != WIRE_NONE) {
            uint16_t smaller = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, limit, capacity, WIRE_NONE, 0);
            capacity = sw_node(OP_MUX, FLAG_PURE, 0, limit, capacity, smaller, 0);
        }
        sw_write_slot(base, sw_field_arena_alloc_words(p, first ? sw_const(value.n) : sw_element_offset(capacity, value.n), line));
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, store);
        uint16_t dest = sw_array_elem_addr(p, sw_read_slot(base), sw_element_offset(n, value.n), line);
        for (int j = 0; j < value.n; j++)
            sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), dest, WIRE_NONE, value.w[j], j*8);
        sw_write_slot(count, sw_node(OP_ADD, FLAG_PURE, 0, n, sw_const(1), WIRE_NONE, 0));
    }
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, next);
    sw_release_locals(p, saved, line);
    p->var_count = saved;
    if (rejected != UINT32_MAX) sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, rejected);
    sw_cleanup_end(p, &scope, line);
    if (first) sw_node(OP_BRNZ, 0, 0, sw_read_slot(count), WIRE_NONE, WIRE_NONE, done);
    sw_write_slot(index, text ? after : sw_node(reverse ? OP_SUB : OP_ADD, FLAG_PURE, 0, i, sw_const(1), WIRE_NONE, 0));
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    SwVal out = {.type = type, .n = 2, .w = {sw_read_slot(base), sw_read_slot(count)}};
    if (sw_managed_type(p, type)) sw_owned_result(p, out, line);
    return out;
}


SwVal sw_array_transform(SwiftParser *p, SwVal input, SwTransform op, int line) {
    return sw_transform_loop(p, input, op, line, NULL, 0, p->var_count, NULL);
}

/* Delay lowering until a consumer supplies traversal order and a stopping
 * condition. The view owns the original array and borrows lexical bindings. */
SwVal sw_lazy_member(SwiftParser *p, SwVal input, const char *field, int line) {
    if (!strcmp(field, "lazy")) {
        sw_expect_sym(p, ".");
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "filter")) {
            sw_next(&p->lex);
            int reverse = p->types[input.type].kind == SW_T_REVERSED_ARRAY;
            if (reverse) {
                input.type = p->types[input.type].ref;
                if (p->types[input.type].kind == SW_T_ENUMERATED)
                    sw_die(line, "lazy filtering reversed enumerated pairs is unsupported");
            }
            return sw_transform_loop(p, input, SW_LAZY_FILTER, line, NULL, reverse, p->var_count, NULL);
        }
        if (p->types[input.type].kind == SW_T_REVERSED_ARRAY) sw_die(line, "expected filter after reversed().lazy");
        if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "flatMap")) {
            sw_next(&p->lex);
            return sw_array_transform(p, input, SW_FLAT_MAP, line);
        }
        sw_expect_word(p, "compactMap");
        if (p->lazy_count == SW_MAX_FUNCS) sw_die(line, "too many lazy transforms");
        int site = p->lazy_count++;
        p->lazy[site].body = (SwSave){p->lex.pos, p->lex.line, p->lex.t};
        p->lazy[site].core = p->core;
        p->lazy[site].scope = p->var_count;
        sw_skip_block(p);
        input.type = sw_type_intern(p, SW_T_LAZY_COMPACT, input.type, site);
        return input;
    }
    int reverse = !strcmp(field, "reversed");
    if (reverse) {
        sw_expect_sym(p, "(");
        sw_expect_sym(p, ")");
    } else if (strcmp(field, "first")) sw_die(line, "unsupported lazy compactMap consumer '%s'", field);
    SwType view = p->types[input.type];
    int site = view.inner;
    unsigned outer = p->lazy[site].scope;
    if (p->lazy[site].core != p->core || outer > p->var_count)
        sw_die(line, "lazy compactMap escaped its defining scope");
    SwLexer consumer = p->lex;
    SwSave body = p->lazy[site].body;
    p->lex.pos = body.pos;
    p->lex.t = body.t;
    p->lex.line = body.line;
    input.type = view.ref;
    SwVal items = sw_transform_loop(p, input, SW_COMPACT_MAP, line, reverse ? NULL : &consumer, reverse, outer, NULL);
    p->lex = consumer;
    return reverse ? items : sw_array_first_last(p, items, 0, 0, line);
}

typedef enum { SW_TABLE_READ, SW_TABLE_ASSIGN, SW_TABLE_APPEND, SW_TABLE_COMPOUND, SW_TABLE_NESTED } SwTableAccess;

static SwVal sw_table_access(SwiftParser *p, SwVal dict, SwVal key, const SwVal *update,
                             uint16_t *position, SwTableAccess access, int line) {
    SwType type = p->types[dict.type];
    key = sw_convert(p, key, type.ref, line);
    /* A set is a key-only table. Its lookup returns membership directly. */
    int mutating_set = type.kind == SW_T_SET && update;
    int insert = mutating_set && update->type != SW_TYPE_NIL;
    int nk = key.n, nv = type.kind == SW_T_SET ? 0 : sw_type_nvals(p, type.inner);
    int stride = nk + nv;
    /* Subscript assignment consumes the position and presence bit only.
     * removeValue and read-modify-write operations still need the payload. */
    int saved = position || access == SW_TABLE_ASSIGN ? 0 : mutating_set ? nk : nv;
    if (saved >= SW_MAX_WIRES) sw_die(line, "collection result exceeds the wire limit");
    unsigned index = sw_new_slot(p->core), payload[SW_MAX_WIRES];
    sw_write_slot(index, sw_const(0));
    for (int j = 0; j < saved; j++) {
        payload[j] = sw_new_slot(p->core);
        sw_write_slot(payload[j], sw_const(0));
    }
    uint32_t loop = cf_new_label(line), hit = cf_new_label(line), end = cf_new_label(line);
    uint8_t aux = sw_mem_aux_i64();
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
    uint16_t i = sw_read_slot(index);
    uint16_t more = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, i, dict.w[1], WIRE_NONE, 0);
    sw_node(OP_BRZ, 0, 0, more, WIRE_NONE, WIRE_NONE, end);
    uint16_t entry = sw_array_elem_addr(p, dict.w[0], sw_element_offset(i, stride), line);
    SwVal candidate = {.type = type.ref, .n = nk};
    for (int j = 0; j < nk; j++)
        candidate.w[j] = sw_node(OP_MEM_LD, 0, aux, entry, WIRE_NONE, WIRE_NONE, j * 8);
    uint16_t eq = sw_equal_value_wire(p, type.ref, key, candidate, line);
    sw_node(OP_BRNZ, 0, 0, eq, WIRE_NONE, WIRE_NONE, hit);
    sw_write_slot(index, sw_node(OP_ADD, FLAG_PURE, 0, i, sw_const(1), WIRE_NONE, 0));
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, hit);
    for (int j = 0; j < saved; j++)
        sw_write_slot(payload[j], mutating_set ? candidate.w[j] :
                      sw_node(OP_MEM_LD, 0, aux, entry, WIRE_NONE, WIRE_NONE, (nk + j) * 8));
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, end);

    i = sw_read_slot(index);
    if (position) *position = i;
    int result = type.kind == SW_T_SET ? SW_TYPE_BOOL : sw_type_intern(p, SW_T_OPTIONAL, 0, type.inner);
    if (mutating_set)
        result = insert ? sw_set_insert_type(p, type.ref, line) : sw_type_intern(p, SW_T_OPTIONAL, 0, type.ref);
    SwVal old = {.type = result, .n = saved + 1};
    old.w[0] = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, i, dict.w[1], WIRE_NONE, 0);
    if (!insert)
        for (int j = 0; j < saved; j++) old.w[j+1] = sw_read_slot(payload[j]);
    SwVal modified;
    if (access == SW_TABLE_NESTED) {
        /* Evaluate the default only on a miss. Mutate a private pair of
         * slots, then reuse the outer lookup for the final writeback. */
        SwVal previous = sw_coalesce(p, old, 0, line);
        sw_expect_sym(p, "]");
        sw_expect_sym(p, "[");
        SwVal subkey = sw_typed_expr(p, p->types[type.inner].ref);
        sw_expect_sym(p, "]");
        sw_expect_sym(p, "=");
        int optional = sw_type_intern(p, SW_T_OPTIONAL, 0, p->types[type.inner].inner);
        SwVal input = sw_typed_expr(p, optional);
        SwVar local = {.type = type.inner, .n = 2, .is_var = 1};
        for (int j = 0; j < 2; j++) local.slots[j] = sw_new_slot(p->core);
        sw_write_var(p, &local, previous);
        sw_dict_access(p, sw_read_var(p, &local), subkey, &input, line);
        modified = sw_read_var(p, &local);
        modified.lv_var = NULL;
        update = &modified;
    } else if (access == SW_TABLE_COMPOUND) {
        SwVal previous = sw_coalesce(p, old, 0, line);
        sw_expect_sym(p, "]");
        int subtract = sw_accept_sym(p, "-=");
        if (!subtract) sw_expect_sym(p, "+=");
        SwVal operand = sw_typed_expr(p, type.inner);
        modified = sw_binary(p, previous, subtract ? "-" : "+", operand, line);
        update = &modified;
    } else if (access == SW_TABLE_APPEND) {
        /* A miss already has the zero base/count pair for the empty
         * default. Reuse this lookup position for the writeback. */
        SwVal previous = {.type = type.inner, .n = 2, .w = {old.w[1], old.w[2]}};
        modified = sw_inserting_value(p, previous, 0, line);
        update = &modified;
    }
    if (!update) return old;
    dict_mutable(p, dict, line);
    /* removeValue transfers the previous payload across the store that
     * releases the dictionary's ownership of the old entries. */
    if (type.kind == SW_T_DICT && saved && sw_managed_type(p, result)) {
        sw_retain_value(p, old, line);
        sw_owned_result(p, old, line);
    }
    SwVal next = {.type = dict.type, .n = 2};
    uint16_t words = sw_element_offset(dict.w[1], stride);
    /* Assigning Optional<Value> removes on nil and replaces on some.
     * Both paths share the search and only the taken path copies storage. */
    int conditional = type.kind == SW_T_DICT && update->type == result;
    uint32_t replace = 0, finished = 0;
    SwVal payload_value;
    if (conditional) {
        replace = cf_new_label(line);
        finished = cf_new_label(line);
        sw_node(OP_BRNZ, 0, 0, update->w[0], WIRE_NONE, WIRE_NONE, replace);
        payload_value = (SwVal){.type = type.inner, .n = nv};
        memcpy(payload_value.w, update->w + 1, nv * sizeof(uint16_t));
        update = &payload_value;
    }
    if (conditional || update->type == SW_TYPE_NIL) {
        uint32_t skip = cf_new_label(line);
        sw_node(OP_BRZ, 0, 0, old.w[0], WIRE_NONE, WIRE_NONE, skip);
        next.w[1] = sw_node(OP_SUB, FLAG_PURE, 0, dict.w[1], sw_const(1), WIRE_NONE, 0);
        next.w[0] = sw_field_arena_alloc_words(p, words, line);
        sw_array_copy_dynamic(p, next.w[0], dict.w[0], words, line);
        /* Fill the hole with the last entry. Dictionary order is unspecified. */
        uint16_t last = sw_array_elem_addr(p, dict.w[0], sw_element_offset(next.w[1], stride), line);
        uint16_t hole = sw_array_elem_addr(p, next.w[0], sw_element_offset(i, stride), line);
        sw_array_copy_dynamic(p, hole, last, sw_const(stride), line);
        sw_lv_store_value(p, dict, next, line);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, skip);
        if (!conditional) return old;
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, finished);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, replace);
    }
    {
        uint16_t add = sw_node(OP_LNOT, FLAG_PURE | FLAG_BOOL, 0, old.w[0], WIRE_NONE, WIRE_NONE, 0);
        uint32_t done = insert ? cf_new_label(line) : 0;
        if (insert) sw_node(OP_BRZ, 0, 0, add, WIRE_NONE, WIRE_NONE, done);
        if (type.kind == SW_T_SET && sw_managed_type(p, type.ref))
            sw_die(line, "collection elements with managed references are unsupported");
        key = sw_copy_aggregate_field(p, key, type.ref, line);
        SwVal value = {0};
        if (insert) {
            for (int j = 0; j < nk; j++) sw_write_slot(payload[j], key.w[j]);
        } else {
            value = sw_convert(p, *update, type.inner, line);
            value = sw_copy_aggregate_field(p, value, type.inner, line);
        }
        next.w[1] = sw_node(OP_ADD, FLAG_PURE, 0, dict.w[1], add, WIRE_NONE, 0);
        next.w[0] = sw_field_arena_alloc_words(p, sw_element_offset(next.w[1], stride), line);
        sw_array_copy_dynamic(p, next.w[0], dict.w[0], words, line);
        uint16_t dest = sw_array_elem_addr(p, next.w[0], sw_element_offset(i, stride), line);
        for (int j = 0; j < stride; j++)
            sw_node(OP_MEM_ST, 0, aux, dest, WIRE_NONE, j < nk ? key.w[j] : value.w[j-nk], j*8);
        sw_lv_store_value(p, dict, next, line);
        if (insert) {
            sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
            old.w[0] = add;
            for (int j = 0; j < nk; j++) old.w[j+1] = sw_read_slot(payload[j]);
        }
    }
    if (conditional) sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, finished);
    return old;
}

SwVal sw_dict_default_modify(SwiftParser *p, SwVal dict, SwVal key, int line) {
    int type = p->types[dict.type].inner;
    sw_expect_word(p, "default");
    sw_expect_sym(p, ":");
    if (!sw_is_array(p, type) && p->types[type].kind != SW_T_VALUE_ARRAY) {
        SwTableAccess mode = p->types[type].kind == SW_T_DICT ? SW_TABLE_NESTED : SW_TABLE_COMPOUND;
        sw_table_access(p, dict, key, NULL, NULL, mode, line);
        return sw_void_value();
    }
    sw_expect_sym(p, "[");
    sw_expect_sym(p, "]");
    sw_expect_sym(p, "]");
    sw_expect_sym(p, ".");
    sw_expect_word(p, "append");
    sw_table_access(p, dict, key, NULL, NULL, SW_TABLE_APPEND, line);
    return sw_void_value();
}

uint16_t sw_dict_position(SwiftParser *p, SwVal dict, SwVal key, uint16_t *index, int line) {
    return sw_table_access(p, dict, key, NULL, index, SW_TABLE_READ, line).w[0];
}

SwVal sw_dict_access(SwiftParser *p, SwVal dict, SwVal key, const SwVal *update, int line) {
    if (p->types[dict.type].kind == SW_T_SET && update) sw_die(line, "cannot subscript a set");
    if (!update) return sw_table_access(p, dict, key, NULL, NULL, SW_TABLE_READ, line);
    sw_table_access(p, dict, key, update, NULL, SW_TABLE_ASSIGN, line);
    return sw_void_value();
}

/* Build directly into a private key/value block. A lookup returns the
 * insertion position, so duplicate resolution never copies the prefix. */
static int sw_dictionary_selector(SwiftParser *p, int line) {
    sw_expect_sym(p, "{");
    SwToken first = p->lex.t;
    sw_next(&p->lex);
    sw_expect_sym(p, ",");
    SwToken second = p->lex.t;
    sw_next(&p->lex);
    sw_expect_word(p, "in");
    int last = !strcmp(p->lex.t.text, second.text);
    if (p->lex.t.kind != SW_ID || !strcmp(p->lex.t.text, "_") ||
        (!last && strcmp(p->lex.t.text, first.text)))
        sw_die(line, "expected a first or last value selector");
    sw_next(&p->lex);
    sw_expect_sym(p, "}");
    return last;
}

static SwVal sw_dictionary_build(SwiftParser *p, int type, const SwVal *prefix, SwVal input, int stride,
                                 int offset, const SwVal *keys, int unique, int last, int line) {
    int grouping = keys != NULL || offset >= 0;
    int key = p->types[type].ref;
    int arrays = grouping && p->types[type].inner != SW_TYPE_INT;
    int width = grouping ? sw_type_nvals(p, key) + 1 + arrays : stride;
    uint16_t entries = WIRE_NONE;
    if (arrays) {
        uint16_t size = sw_node(OP_MUX, FLAG_PURE, 0, input.w[1], sw_const(1), input.w[1], 0);
        entries = sw_field_arena_alloc_words(p, size, line);
    }
    uint16_t initial = prefix ? prefix->w[1] : sw_const(0);
    uint16_t capacity = sw_node(OP_ADD, FLAG_PURE, 0, initial, input.w[1], WIRE_NONE, 0);
    uint16_t words = sw_element_offset(capacity, width);
    uint16_t base = sw_field_arena_alloc_words(p, sw_node(OP_MUX, FLAG_PURE, 0, words, sw_const(1), words, 0), line);
    unsigned index = sw_new_slot(p->core), count = sw_new_slot(p->core);
    sw_write_slot(index, sw_const(0));
    sw_write_slot(count, initial);
    if (prefix) sw_array_copy_dynamic(p, base, prefix->w[0], sw_element_offset(initial, width), line);
    uint32_t loop = cf_new_label(line), done = cf_new_label(line), next = cf_new_label(line);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
    uint16_t i = sw_read_slot(index);
    uint16_t more = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, i, input.w[1], WIRE_NONE, 0);
    sw_node(OP_BRZ, 0, 0, more, WIRE_NONE, WIRE_NONE, done);
    uint16_t src = keys ? sw_sequence_address(p, *keys, i, sw_type_nvals(p, key), line)
                        : sw_sequence_address(p, input, i, stride, line);
    if (offset > 0) src = sw_array_elem_addr(p, src, sw_const(offset), line);
    SwVal k = {.type = key, .n = sw_type_nvals(p, key)};
    for (int j = 0; j < k.n; j++)
        k.w[j] = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), src, WIRE_NONE, WIRE_NONE, j*8);
    uint16_t n = sw_read_slot(count), pos;
    SwVal dict = {.type = type, .n = 2, .w = {base, n}};
    uint16_t found = sw_dict_position(p, dict, k, &pos, line);
    if (unique) {
        uint32_t ok = cf_new_label(line);
        sw_node(OP_BRZ, 0, 0, found, WIRE_NONE, WIRE_NONE, ok);
        sw_node(OP_BREAKPOINT, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, ok);
    } else if (!last && !grouping) sw_node(OP_BRNZ, 0, 0, found, WIRE_NONE, WIRE_NONE, next);
    uint16_t dest = sw_array_elem_addr(p, base, sw_element_offset(pos, width), line);
    if (grouping) {
        if (arrays) {
            uint16_t slot = sw_array_elem_addr(p, entries, i, line);
            sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), slot, WIRE_NONE, dest, 0);
        }
        uint32_t fresh = cf_new_label(line);
        sw_node(OP_BRZ, 0, 0, found, WIRE_NONE, WIRE_NONE, fresh);
        uint16_t old = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), dest, WIRE_NONE, WIRE_NONE, (width - 1) * 8);
        uint16_t inc = sw_node(OP_ADD, FLAG_PURE, 0, old, sw_const(1), WIRE_NONE, 0);
        sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), dest, WIRE_NONE, inc, (width - 1) * 8);
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, next);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, fresh);
        sw_array_copy_dynamic(p, dest, src, sw_const(k.n), line);
        sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), dest, WIRE_NONE, sw_const(1), (width - 1) * 8);
        if (arrays) sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), dest, WIRE_NONE, sw_const(0), k.n * 8);
    } else sw_array_copy_dynamic(p, dest, src, sw_const(width), line);
    uint16_t added = sw_node(OP_ADD, FLAG_PURE, 0, n, sw_const(1), WIRE_NONE, 0);
    sw_write_slot(count, sw_node(OP_MUX, FLAG_PURE, 0, n, added, found, 0));
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, next);
    sw_write_slot(index, sw_node(OP_ADD, FLAG_PURE, 0, i, sw_const(1), WIRE_NONE, 0));
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    if (arrays) {
        /* Revisit entries in input order. On the first visit allocate exactly
         * the counted capacity, then reuse the count as the append cursor. */
        sw_write_slot(index, sw_const(0));
        loop = cf_new_label(line);
        done = cf_new_label(line);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
        i = sw_read_slot(index);
        sw_node(OP_BRZ, 0, 0, sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, i, input.w[1], WIRE_NONE, 0), WIRE_NONE, WIRE_NONE, done);
        uint16_t slot = sw_array_elem_addr(p, entries, i, line);
        uint16_t entry = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), slot, WIRE_NONE, WIRE_NONE, 0);
        uint16_t ptr = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), entry, WIRE_NONE, WIRE_NONE, k.n * 8);
        int length = (k.n + 1) * 8;
        uint32_t ready = cf_new_label(line);
        sw_node(OP_BRNZ, 0, 0, ptr, WIRE_NONE, WIRE_NONE, ready);
        uint16_t total = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), entry, WIRE_NONE, WIRE_NONE, length);
        uint16_t block = sw_field_arena_alloc_words(p, sw_element_offset(total, stride), line);
        sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), entry, WIRE_NONE, block, k.n * 8);
        sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), entry, WIRE_NONE, sw_const(0), length);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, ready);
        ptr = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), entry, WIRE_NONE, WIRE_NONE, k.n * 8);
        uint16_t used = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), entry, WIRE_NONE, WIRE_NONE, length);
        uint16_t target = sw_array_elem_addr(p, ptr, sw_element_offset(used, stride), line);
        sw_array_copy_dynamic(p, target, sw_sequence_address(p, input, i, stride, line), sw_const(stride), line);
        uint16_t size = sw_node(OP_ADD, FLAG_PURE, 0, used, sw_const(1), WIRE_NONE, 0);
        sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), entry, WIRE_NONE, size, length);
        sw_write_slot(index, sw_node(OP_ADD, FLAG_PURE, 0, i, sw_const(1), WIRE_NONE, 0));
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    }
    dict.w[1] = sw_read_slot(count);
    return dict;
}

SwVal sw_dictionary_pairs(SwiftParser *p, int line) {
    int unique = !strcmp(p->lex.t.text, "uniqueKeysWithValues");
    int grouping = !strcmp(p->lex.t.text, "grouping");
    if (unique || grouping) {
        sw_next(&p->lex);
        sw_expect_sym(p, ":");
    }
    SwVal input = sw_expr(p, 1);
    if (input.type < 0 || p->types[input.type].kind != SW_T_VALUE_ARRAY)
        sw_die(line, "Dictionary requires an array of key/value pairs");
    int elem = p->types[input.type].inner;
    SwStruct *pair = sw_is_struct(p, elem) ? &p->structs[p->types[elem].ref] : NULL;
    int key, value, offset = 0, last = 0;
    if (grouping) {
        SwVal projected;
        const SwVal *keys = NULL;
        int trailing = sw_accept_sym(p, ")");
        if (!trailing) {
            sw_expect_sym(p, ",");
            sw_expect_word(p, "by");
            sw_expect_sym(p, ":");
        }
        if (!trailing && sw_accept_sym(p, "\\")) {
            sw_expect_sym(p, ".");
            if (!pair) sw_die(line, "expected a struct grouping key path");
            int field = sw_struct_field_index(pair, p->lex.t.text);
            if (field < 0) sw_die(line, "expected stored grouping key");
            key = pair->fields[field].type;
            offset = pair->field_off[field];
            sw_next(&p->lex);
        } else {
            /* Evaluate a computed key once per element, in source order. */
            projected = sw_array_transform(p, input, SW_MAP, line);
            key = sw_collection_element(p, projected.type);
            keys = &projected;
        }
        if (!trailing) sw_expect_sym(p, ")");
        /* Keep frequency tables free of group arrays and record copies. */
        value = SW_TYPE_INT;
        SwLexer look = p->lex;
        const char *suffix[] = {".", "mapValues", "(", "\\", ".", "count", ")"};
        unsigned tokens = sizeof(suffix) / sizeof(*suffix);
        for (unsigned j = 0; j < tokens; j++) {
            if (strcmp(look.t.text, suffix[j])) {
                if (sw_managed_type(p, elem)) sw_die(line, "grouping requires unmanaged elements");
                value = sw_array_type(p, elem, line);
                break;
            }
            sw_next(&look);
            if (j + 1 == tokens) p->lex = look;
        }
        int type = sw_dict_type(p, key, value, line);
        return sw_dictionary_build(p, type, NULL, input, sw_type_nvals(p, elem), offset, keys, 0, 0, line);
    } else {
        if (!pair || !pair->is_tuple || pair->nfields != 2 || sw_managed_type(p, elem))
            sw_die(line, "expected unmanaged key/value pairs");
        key = pair->fields[0].type;
        value = pair->fields[1].type;
    }
    int type = sw_dict_type(p, key, value, line);
    if (!unique) {
        sw_expect_sym(p, ",");
        sw_expect_word(p, "uniquingKeysWith");
        sw_expect_sym(p, ":");
        last = sw_dictionary_selector(p, line);
    }
    sw_expect_sym(p, ")");
    return sw_dictionary_build(p, type, NULL, input, pair->total_nvals, -1, NULL, unique, last, line);
}

SwVal sw_set_update(SwiftParser *p, SwVal set, SwVal key, int insert, int line) {
    if (!sw_mutable_receiver(p, set))
        sw_die(line, "Set mutation requires a mutable local or isolated field");
    SwVal nil = {.type = SW_TYPE_NIL};
    return sw_table_access(p, set, key, insert ? &key : &nil, NULL, SW_TABLE_READ, line);
}

/* Compact unique keys into one fresh block. Value arrays already own
 * immutable snapshots of their elements. */
typedef enum { SW_UNION, SW_DISJOINT, SW_INTERSECTION, SW_SUBTRACT, SW_SUBSET } SwSetOp;
static SwVal sw_extend_set(SwiftParser *p, int type, const SwVal *prefix, SwVal array, SwSetOp op, int line);

SwVal sw_set_disjoint(SwiftParser *p, SwVal set, SwVal other, int line) {
    return sw_extend_set(p, set.type, &set, other, SW_DISJOINT, line);
}

SwVal sw_set_union(SwiftParser *p, SwVal set, SwVal other, int line) {
    return sw_extend_set(p, set.type, &set, other, SW_UNION, line);
}

SwVal sw_rebase_slice(SwiftParser *p, SwVal v, int line) {
    int elem = p->types[v.type].inner;
    uint16_t start = v.w[2];
    uint16_t size = sw_node(OP_SUB, FLAG_PURE, 0, v.w[1], start, WIRE_NONE, 0);
    uint16_t base = sw_sequence_address(p, v, start, sw_type_nvals(p, elem), line);
    return (SwVal){.type = sw_array_type(p, elem, line), .n = 2, .w = {base, size}};
}

SwVal sw_make_set(SwiftParser *p, int type, SwVal array, int line) {
    if (sw_is_range(p, array.type) && p->types[array.type].ref == SW_TYPE_INT && !p->types[array.type].inner) {
        /* A half-open range is already unique. Materialize each key once. */
        if (type < 0) type = sw_set_type(p, SW_TYPE_INT, line);
        if (p->types[type].inner != SW_TYPE_INT) sw_die(line, "Set element type mismatch");
        uint16_t count = sw_node(OP_SUB, FLAG_PURE, 0, array.w[1], array.w[0], WIRE_NONE, 0);
        uint16_t fits = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LS, count,
                                sw_const(SW_FIELD_ARENA_WORDS), WIRE_NONE, 0);
        uint32_t valid = cf_new_label(line), loop = cf_new_label(line), done = cf_new_label(line);
        sw_node(OP_BRNZ, 0, 0, fits, WIRE_NONE, WIRE_NONE, valid);
        sw_node(OP_BREAKPOINT, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, 0);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, valid);
        uint16_t words = sw_node(OP_MUX, FLAG_PURE, 0, count, sw_const(1), count, 0);
        uint16_t base = sw_field_arena_alloc_words(p, words, line);
        unsigned cursor = sw_new_slot(p->core);
        sw_write_slot(cursor, sw_const(0));
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
        uint16_t i = sw_read_slot(cursor);
        uint16_t more = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LO, i, count, WIRE_NONE, 0);
        sw_node(OP_BRZ, 0, 0, more, WIRE_NONE, WIRE_NONE, done);
        uint16_t key = sw_node(OP_ADD, FLAG_PURE, 0, array.w[0], i, WIRE_NONE, 0);
        sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), sw_array_elem_addr(p, base, i, line), WIRE_NONE, key, 0);
        sw_write_slot(cursor, sw_node(OP_ADD, FLAG_PURE, 0, i, sw_const(1), WIRE_NONE, 0));
        sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
        sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
        return (SwVal){.type = type, .n = 2, .w = {base, count}};
    }
    return sw_extend_set(p, type, NULL, array, SW_UNION, line);
}

static SwVal sw_extend_set(SwiftParser *p, int type, const SwVal *prefix, SwVal array, SwSetOp op, int line) {
    int test = op == SW_DISJOINT || op == SW_SUBSET;
    if (array.type == SW_TYPE_EMPTY_ARRAY) {
        if (test) return (SwVal){.type = SW_TYPE_BOOL, .n = 1, .w = {sw_const(1)}};
        if (prefix) return *prefix;
        if (type < 0) sw_die(line, "cannot infer Set element type");
        return (SwVal){.type = type, .n = 2, .w = {sw_const(0), sw_const(0)}};
    }
    if (array.type < 0) sw_die(line, "Set requires an array of supported elements");
    if (p->types[array.type].kind == SW_T_VALUE_SLICE) array = sw_rebase_slice(p, array, line);
    SwType input = p->types[array.type];
    int scalars = input.kind == SW_T_SCALAR_VIEW || input.kind == SW_T_SCALAR_ARRAY;
    if (!scalars && input.kind != SW_T_ARRAY && input.kind != SW_T_VALUE_ARRAY && input.kind != SW_T_KEYS && input.kind != SW_T_SET)
        sw_die(line, "Set requires an array of supported elements");
    int elem = input.kind == SW_T_KEYS || input.kind == SW_T_ARRAY ? input.ref : input.inner;
    if (scalars) elem = sw_type_intern(p, SW_T_SCALAR, 0, 0);
    if (type < 0) type = sw_set_type(p, elem, line);
    if (p->types[type].inner != elem) sw_die(line, "Set element type mismatch");
    int stride = sw_type_nvals(p, elem);
    int source_stride = stride + (input.kind == SW_T_KEYS ? sw_type_nvals(p, input.inner) : 0);
    uint16_t initial = prefix && op == SW_UNION ? prefix->w[1] : sw_const(0);
    uint16_t base;
    if (test) base = prefix->w[0];
    else {
        uint16_t capacity = sw_node(OP_ADD, FLAG_PURE, 0, initial, array.w[1], WIRE_NONE, 0);
        uint16_t words = sw_element_offset(capacity, stride);
        words = sw_node(OP_MUX, FLAG_PURE, 0, words, sw_const(1), capacity, 0);
        base = sw_field_arena_alloc_words(p, words, line);
    }
    unsigned index = sw_new_slot(p->core), count = sw_new_slot(p->core);
    sw_write_slot(index, sw_const(0));
    if (prefix && op == SW_UNION) sw_array_copy_dynamic(p, base, prefix->w[0], sw_element_offset(initial, stride), line);
    sw_write_slot(count, initial);
    uint32_t loop = cf_new_label(line), next = cf_new_label(line), done = cf_new_label(line);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
    uint16_t i = sw_read_slot(index);
    uint16_t more = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_LT, i, array.w[1], WIRE_NONE, 0);
    sw_node(OP_BRZ, 0, 0, more, WIRE_NONE, WIRE_NONE, done);
    SwVal key = {.type = elem, .n = stride};
    uint16_t after;
    if (scalars) {
        key.w[0] = sw_array_elem_addr(p, array.w[0], i, line);
        uint16_t lead = sw_node(OP_MEM_LD, FLAG_PURE, sw_mem_aux_i64(), key.w[0], WIRE_NONE, WIRE_NONE, 0);
        after = sw_utf8_next(i, lead);
        key.w[1] = sw_node(OP_SUB, FLAG_PURE, 0, after, i, WIRE_NONE, 0);
    } else {
        uint16_t src = sw_array_elem_addr(p, array.w[0], sw_element_offset(i, source_stride), line);
        for (int j = 0; j < stride; j++)
            key.w[j] = sw_node(OP_MEM_LD, 0, sw_mem_aux_i64(), src, WIRE_NONE, WIRE_NONE, j*8);
        after = sw_node(OP_ADD, FLAG_PURE, 0, i, sw_const(1), WIRE_NONE, 0);
    }
    uint16_t n = sw_read_slot(count);
    SwVal set = {.type = type, .n = 2, .w = {base, n}};
    uint16_t found = sw_dict_access(p, op == SW_UNION ? set : *prefix, key, NULL, line).w[0];
    if (test) {
        sw_node(op == SW_SUBSET ? OP_BRZ : OP_BRNZ, 0, 0, found, WIRE_NONE, WIRE_NONE, done);
    } else {
        sw_node(op == SW_INTERSECTION ? OP_BRZ : OP_BRNZ, 0, 0, found, WIRE_NONE, WIRE_NONE, next);
        uint16_t dst = sw_array_elem_addr(p, base, sw_element_offset(n, stride), line);
        for (int j = 0; j < stride; j++)
            sw_node(OP_MEM_ST, 0, sw_mem_aux_i64(), dst, WIRE_NONE, key.w[j], j*8);
        sw_write_slot(count, sw_node(OP_ADD, FLAG_PURE, 0, n, sw_const(1), WIRE_NONE, 0));
    }
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, next);
    sw_write_slot(index, after);
    sw_node(OP_JMP, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, loop);
    sw_node(OP_LABEL, 0, 0, WIRE_NONE, WIRE_NONE, WIRE_NONE, done);
    if (test) {
        uint16_t exhausted = sw_node(OP_CMP, FLAG_PURE | FLAG_BOOL, CC_EQ, sw_read_slot(index), array.w[1], WIRE_NONE, 0);
        return (SwVal){.type = SW_TYPE_BOOL, .n = 1, .w = {exhausted}};
    }
    set.w[1] = sw_read_slot(count);
    return set;
}

SwVal sw_set_operation(SwiftParser *p, SwVal set, const char *member, int line) {
    int mutate = !strcmp(member, "formUnion") || !strcmp(member, "subtract");
    if (mutate && !sw_mutable_receiver(p, set)) sw_die(line, "Set mutation requires a mutable receiver");
    int subset = !strcmp(member, "isSubset"), superset = !strcmp(member, "isSuperset");
    sw_expect_sym(p, "(");
    if (subset || superset) {
        sw_expect_word(p, "of");
        sw_expect_sym(p, ":");
    }
    SwVal other = sw_expr(p, 1);
    sw_expect_sym(p, ")");
    if (superset) return sw_extend_set(p, set.type, &set, other, SW_SUBSET, line);
    SwVal result;
    if (!strcmp(member, "formUnion")) result = sw_set_union(p, set, other, line);
    else {
        if (other.type != set.type) other = sw_make_set(p, set.type, other, line);
        SwSetOp op = subset ? SW_SUBSET : !strcmp(member, "intersection") ? SW_INTERSECTION : SW_SUBTRACT;
        result = sw_extend_set(p, set.type, &other, set, op, line);
    }
    if (!mutate) return result;
    sw_lv_store_value(p, set, result, line);
    return sw_void_value();
}

SwVal sw_collection_clear(SwiftParser *p, SwVal v, int line) {
    if (!sw_mutable_receiver(p, v))
        sw_die(line, "removeAll requires a mutable collection");
    if (p->types[v.type].kind == SW_T_VALUE_ARRAY) {
        SwLexer look = p->lex;
        if (!strcmp(look.t.text, "(")) sw_next(&look);
        if (!strcmp(look.t.text, "where") || !strcmp(look.t.text, "{")) {
            SwVal filtered = sw_array_transform(p, v, SW_REMOVE_WHERE, line);
            sw_lv_store_value(p, v, filtered, line);
            return sw_void_value();
        }
    }
    sw_expect_sym(p, "(");
    if (p->lex.t.kind == SW_ID && !strcmp(p->lex.t.text, "keepingCapacity")) {
        sw_next(&p->lex);
        sw_expect_sym(p, ":");
        (void)sw_bool_wire(p, sw_expr(p, 1), "keepingCapacity", line);
    }
    sw_expect_sym(p, ")");
    SwVal empty = {.type = v.type, .n = 2};
    empty.w[0] = empty.w[1] = sw_const(0);
    sw_lv_store_value(p, v, empty, line);
    return sw_void_value();
}

SwVal sw_dict_member(SwiftParser *p, SwVal dict, const char *name, int line) {
    if (!strcmp(name, "reduce")) return sw_array_transform(p, dict, SW_REDUCE, line);
    if (!strcmp(name, "merging") || !strcmp(name, "merge")) {
        int mutate = !strcmp(name, "merge");
        if (mutate) dict_mutable(p, dict, line);
        SwType t = p->types[dict.type];
        if (sw_managed_type(p, t.ref) || sw_managed_type(p, t.inner))
            sw_die(line, "merging requires unmanaged dictionary entries");
        sw_expect_sym(p, "(");
        SwVal input = sw_convert(p, sw_typed_expr(p, dict.type), dict.type, line);
        int labeled = sw_accept_sym(p, ",");
        if (labeled) {
            sw_expect_word(p, "uniquingKeysWith");
            sw_expect_sym(p, ":");
        } else sw_expect_sym(p, ")");
        int last = sw_dictionary_selector(p, line);
        if (labeled) sw_expect_sym(p, ")");
        int stride = sw_type_nvals(p, t.ref) + sw_type_nvals(p, t.inner);
        SwVal merged = sw_dictionary_build(p, dict.type, &dict, input, stride, -1, NULL, 0, last, line);
        if (!mutate) return merged;
        sw_lv_store_value(p, dict, merged, line);
        return sw_void_value();
    }
    if (!strcmp(name, "forEach")) return sw_array_transform(p, dict, SW_FOR_EACH, line);
    if (!strcmp(name, "mapValues")) return sw_array_transform(p, dict, SW_MAP_VALUES, line);
    if (!strcmp(name, "filter")) return sw_array_transform(p, dict, SW_FILTER, line);
    if (!strcmp(name, "map")) return sw_array_transform(p, dict, SW_MAP, line);
    if (!strcmp(name, "compactMap")) return sw_array_transform(p, dict, SW_COMPACT_MAP, line);
    if (!strcmp(name, "flatMap")) return sw_array_transform(p, dict, SW_FLAT_MAP, line);
    if (!strcmp(name, "values") || !strcmp(name, "keys")) {
        SwType t = p->types[dict.type];
        int type = sw_type_intern(p, !strcmp(name, "keys") ? SW_T_KEYS : SW_T_VALUES, t.ref, t.inner);
        return (SwVal){.type = type, .n = 2, .w = {dict.w[0], dict.w[1]}};
    }
    if (!strcmp(name, "count")) return (SwVal){.type = SW_TYPE_INT, .n = 1, .w = {dict.w[1]}};
    if (!strcmp(name, "isEmpty")) {
        uint16_t empty = sw_node(OP_LNOT, FLAG_PURE | FLAG_BOOL, 0, dict.w[1], WIRE_NONE, WIRE_NONE, 0);
        return (SwVal){.type = SW_TYPE_BOOL, .n = 1, .w = {empty}};
    }
    if (!strcmp(name, "removeValue")) {
        sw_expect_sym(p, "(");
        if (p->lex.t.kind != SW_ID || strcmp(p->lex.t.text, "forKey"))
            sw_die(line, "expected removeValue(forKey:)");
        sw_next(&p->lex);
        sw_expect_sym(p, ":");
        SwVal key = sw_expr(p, 1);
        sw_expect_sym(p, ")");
        SwVal nil = {.type = SW_TYPE_NIL};
        return sw_table_access(p, dict, key, &nil, NULL, SW_TABLE_READ, line);
    }
    if (!strcmp(name, "removeAll")) return sw_collection_clear(p, dict, line);
    sw_die(line, "unsupported dictionary member '%s'", name);
}
