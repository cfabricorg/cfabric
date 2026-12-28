typedef struct {
    uint16_t address, mutable_local;
    VType target;
    CfStr spelling;
    uint32_t left, right;
    bool interface_check, mutable_test, member_only;
} VNarrowing;

static CF_VEC(VNarrowing) narrowing;

static uint32_t save_narrowing(VNarrowing fact, int at) {
    VNarrowing *data = V_RESERVE(narrowing, narrowing.count + 1, at, "V: cannot record checked types");
    data[narrowing.count++] = fact;
    return (uint32_t)narrowing.count;
}

static uint32_t join_narrowing(uint32_t left, uint32_t right, int at) {
    if (!left) return right;
    if (!right || left == right) return left;
    return save_narrowing((VNarrowing){.left = left, .right = right}, at);
}

/* Re-reading a local or a field can produce fresh wires for the same storage. */
static bool same_value_address(uint16_t first, uint16_t second, unsigned depth) {
    if (first == second) return true;
    if (depth == V_MAX_DEPTH || first == WIRE_NONE || second == WIRE_NONE) return false;
    const Node *a = &g_cf.nodes[first], *b = &g_cf.nodes[second];
    if (a->op != b->op || a->aux != b->aux) return false;
    switch (a->op) {
    case OP_FFLOP_RD: case OP_STACK_ADDR: case OP_GLOB_ADDR:
        return a->imm == b->imm;
    case OP_CONST:
        return g_cf.consts[a->imm] == g_cf.consts[b->imm];
    case OP_MEM_LD:
        return a->imm == b->imm && same_value_address(a->in0, b->in0, depth + 1) &&
               same_value_address(a->in1, b->in1, depth + 1);
    case OP_ADD: case OP_MUL:
        return same_value_address(a->in0, b->in0, depth + 1) &&
               same_value_address(a->in1, b->in1, depth + 1);
    default:
        return false;
    }
}

static bool contains_narrowing(uint32_t root, uint32_t id) {
    if (!root || root < id) return false;
    if (root == id) return true;
    const VNarrowing *fact = &narrowing.data[root - 1];
    return contains_narrowing(fact->left, id) || contains_narrowing(fact->right, id);
}

/* Retain facts that were known on entry and still hold after a branch. */
static uint32_t surviving_narrowing(uint32_t entry, uint32_t exit, int at) {
    if (!entry || !exit) return 0;
    if (contains_narrowing(exit, entry)) return entry;
    VNarrowing fact = narrowing.data[entry - 1];
    if (!fact.left) return 0;
    uint32_t left = surviving_narrowing(fact.left, exit, at);
    uint32_t right = surviving_narrowing(fact.right, exit, at);
    return left == fact.left && right == fact.right ? entry : join_narrowing(left, right, at);
}

/* Replacing a record also replaces the inline fields at its address. */
static uint32_t after_record_store(uint32_t id, uint16_t address, VType replacement, int at) {
    if (!id) return 0;
    VNarrowing fact = narrowing.data[id - 1];
    if (fact.left) {
        uint32_t left = after_record_store(fact.left, address, replacement, at);
        uint32_t right = after_record_store(fact.right, address, replacement, at);
        return left == fact.left && right == fact.right ? id : join_narrowing(left, right, at);
    }
    if (!fact.target) return id;
    uint16_t field = fact.address;
    while (!same_value_address(field, address, 0)) {
        const Node *node = &g_cf.nodes[field];
        if (node->op != OP_ADD || g_cf.nodes[node->in1].op != OP_CONST) return id;
        field = node->in0;
    }
    if (field != fact.address) return 0;
    if (replacement == fact.target) return id;
    /* Drop the projected local on replacement. Member selection can
     * still use the guard after rechecking the new tag at runtime. */
    if (!fact.mutable_test || !sum_type(replacement)) return 0;
    fact.mutable_local = 0;
    fact.member_only = true;
    return save_narrowing(fact, at);
}

static const VNarrowing *find_narrowing(uint32_t id, uint16_t address, bool typed) {
    if (!id) return NULL;
    const VNarrowing *fact = &narrowing.data[id - 1];
    if (!fact->left) {
        return (fact->target != VT_VOID) == typed && same_value_address(fact->address, address, 0) ? fact : NULL;
    }
    const VNarrowing *left = find_narrowing(fact->left, address, typed);
    return left ? left : find_narrowing(fact->right, address, typed);
}

static uint16_t option_address(VValue value) {
    return value.option_address ? value.option_address - 1 : value.wire;
}

static const VNarrowing *find_local_narrowing(uint32_t id, int local, uint32_t offset, bool typed) {
    if (!id) return NULL;
    const VNarrowing *fact = &narrowing.data[id - 1];
    if (fact->left) {
        const VNarrowing *left = find_local_narrowing(fact->left, local, offset, typed);
        return left ? left : find_local_narrowing(fact->right, local, offset, typed);
    }
    const Node *address = &g_cf.nodes[fact->address];
    if (offset) {
        if (address->op != OP_ADD) return NULL;
        const Node *delta = &g_cf.nodes[address->in1];
        if (delta->op != OP_CONST || g_cf.consts[delta->imm] != offset) return NULL;
        address = &g_cf.nodes[address->in0];
    }
    return (fact->target != VT_VOID) == typed && address->op == OP_FFLOP_RD && address->imm == local ? fact : NULL;
}

static VType narrowed_local_type(uint32_t id, int local) {
    const VNarrowing *fact = find_local_narrowing(id, local, 0, true);
    return fact ? fact->target : VT_VOID;
}

static uint32_t member_only_facts(uint32_t id, int at) {
    if (!id) return 0;
    VNarrowing fact = narrowing.data[id - 1];
    if (fact.left)
        return join_narrowing(member_only_facts(fact.left, at), member_only_facts(fact.right, at), at);
    if (fact.target || fact.member_only) return id;
    fact.member_only = true;
    return save_narrowing(fact, at);
}

static bool narrowed_option(const VParser *p, VValue value) {
    return option_type(value.type) && find_narrowing(p->narrowing, option_address(value), false);
}

static VValue narrow_option_member(VParser *p, VValue value) {
    if (!narrowed_option(p, value)) return value;
    /* A call in the guarded path may have modified an aliased field. */
    guard_or_panic(p, load_field(p, value, &sum_tag_field).wire, "option member accessed after its value was cleared");
    return load_option_payload(p, value);
}

static VValue narrow_option_declaration(VParser *p, VValue value) {
    const VNarrowing *fact = option_type(value.type) ?
        find_narrowing(p->narrowing, option_address(value), false) : NULL;
    return fact && !fact->member_only ? narrow_option_member(p, value) : value;
}

static VValue narrow_variant_until(VParser *p, VValue value, int at, VType target, CfStr spelling) {
    if (!p->narrowing) return value;
    /* A repeated type test needs the enclosing tag even when an earlier
     * assertion already identified a nested sum's active payload. */
    if (target && sum_type(value.type) && sum_variant_index(record_of(value.type), target, spelling) >= 0)
        return value;
    uint16_t address = value.wire;
    if (option_type(value.type)) {
        VType payload = record_of(value.type)->fields[0].type;
        if (!sum_type(payload) && !interface_type(payload)) return value;
        if (!find_narrowing(p->narrowing, option_address(value), false)) return value;
        /* Look up the inline payload by address. Only unwrap the option
         * when a second guard actually selected a concrete variant. */
        address = load_option_payload(p, value).wire;
    }
    const VNarrowing *fact = find_narrowing(p->narrowing, address, true);
    if (!fact) return value;
    value = variant_receiver(p, value);
    bool sum = sum_type(value.type);
    if (!sum && !interface_type(value.type) && underlying(value.type) != VT_ERROR) return value;
    VType type = fact->target;
    if (!sum && interface_type(type)) return dynamic_interface_cast(p, value, type, at);
    VToken test = {.text = CF_STR_LIT("is"), .kind = V_IS, .line = at};
    VValue matches = variant_test(p, value, type, fact->spelling, test);
    if (sum) {
        guard_or_panic(p, matches.wire, "sum value changed after a type check");
        uint32_t index = sum_type_index(value.type, type, fact->spelling, at);
        VValue payload = load_field(p, value, &record_of(value.type)->fields[index]);
        payload.writable |= value.writable;
        if (integer_width(type)) payload.numeric_spelling = record_of(value.type)->fields[index].name;
        /* A second guard may select a concrete type inside an interface
         * payload. A new test still needs the interface itself. */
        if (interface_type(single_pointer_target(payload.type))) payload = variant_receiver(p, payload);
        if (sum_type(payload.type) || (!target && interface_type(payload.type)))
            return narrow_variant_until(p, payload, at, target, spelling);
        return payload;
    }
    guard_or_panic(p, matches.wire, "interface value changed after a type check");
    /* A boxed struct's interface payload is a reference to the concrete value. */
    if (record_type(type)) type = typed_pointer_tag(type, 1, at);
    VValue payload = interface_payload(p, value, type, at);
    if (record_type(single_pointer_target(type))) payload.writable = value.writable;
    return payload;
}

static VValue narrow_variant_value(VParser *p, VValue value, int at) {
    return narrow_variant_until(p, value, at, VT_VOID, (CfStr){0});
}
