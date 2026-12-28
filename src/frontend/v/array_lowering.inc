static VValue grown_array_capacity(VParser *p, VValue capacity) {
    VValue growth = int_op(p, OP_ADD, int_op(p, OP_ADD, capacity, capacity), constant(p, VT_INT, 4));
    VValue saturate = compare(p, CC_GT, capacity, constant(p, VT_INT, (INT32_MAX - 4) / 2));
    VValue limit = constant(p, VT_INT, INT32_MAX);
    growth.wire = emit(p, OP_MUX, FLAG_PURE, 0, limit.wire, growth.wire, saturate.wire, 0);
    return growth;
}

static VValue copy_array_storage(VParser *p, VValue source, VValue length, VValue capacity, VValue owner) {
    VValue replacement = allocate_array(p, source.type, length, capacity, owner);
    uint32_t done = label(p);
    branch(p, OP_BRZ, length.wire, done);
    VValue stride = constant(p, VT_USIZE, element_stride(array_of(source.type).element));
    VValue args[] = {
        {.type = VT_POINTER, .wire = array_data(p, replacement)},
        {.type = VT_POINTER, .wire = array_data(p, source)},
        {.type = VT_USIZE, .wire = op(p, OP_MUL, length.wire, stride.wire)},
    };
    native_call(p, "memcpy", VT_POINTER, args, 3, 3);
    mark(p, done);
    return replacement;
}

static void replace_array_storage(VParser *p, VValue array, VValue length, VValue capacity, VValue owner, VValue flags) {
    /* Earlier views keep the old backing until its allocation owner exits. */
    VValue replacement = copy_array_storage(p, array, length, capacity, owner);
    init_array_capacity(p, array, array_data(p, replacement), length, capacity, constant(p, VT_USIZE, 0), flags);
    share_array_backing(p, array, replacement);
}

static void reserve_array_growth(VParser *p, VValue array, VValue length, VValue next, VValue owner, uint16_t owns_data) {
    VValue capacity = array_capacity(p, array);
    uint32_t insert = label(p);
    VValue space = compare(p, CC_LE, next, capacity);
    /* A binding can reuse spare capacity only after it has its own backing. */
    uint16_t reuse = owns_data == WIRE_NONE ? space.wire : op(p, OP_AND, space.wire, owns_data);
    branch(p, OP_BRNZ, reuse, insert);
    VValue flags = owned_array_flags(p, array);
    uint16_t nogrow = op(p, OP_AND, flags.wire, constant(p, array_flags_type, V_ARRAY_NOGROW).wire);
    uint16_t can_grow = compare(p, CC_EQ, (VValue){.type = array_flags_type, .wire = nogrow},
                                 constant(p, array_flags_type, 0)).wire;
    guard_or_panic(p, op(p, OP_OR, space.wire, can_grow), "array cannot grow");
    VValue growth = grown_array_capacity(p, capacity);
    VValue sufficient = compare(p, CC_GE, growth, next);
    growth.wire = emit(p, OP_MUX, FLAG_PURE, 0, growth.wire, next.wire, sufficient.wire, 0);
    growth.wire = emit(p, OP_MUX, FLAG_PURE, 0, capacity.wire, growth.wire, space.wire, 0);
    replace_array_storage(p, array, length, growth, owner, flags);
    mark(p, insert);
    if (owns_data != WIRE_NONE) store_field(p, array, &array_field_writer, array);
}

static void move_array_items(VParser *p, VType element, VValue destination, VValue source, VValue count);

static void open_array_gap(VParser *p, VValue array, VValue length, VValue next, VValue index,
                           VValue count, VValue owner, uint16_t owns_data, VValue source) {
    VType element = array_of(array.type).element;
    VValue shifted_index = int_op(p, OP_ADD, index, count);
    VValue moved = int_op(p, OP_SUB, length, index);
    uint16_t reuse = typed_slot(p, VT_BOOL);
    uint32_t unshared = label(p), reserve = label(p);
    write_slot(p, reuse, constant(p, VT_BOOL, 0));
    branch(p, OP_BRZ, owns_data, reserve);
    branch_if_array_unshared(p, array, array_flags(p, array), unshared);
    jump(p, reserve);
    mark(p, unshared);
    if (source.type != VT_VOID) {
        /* Detach when moving the old elements would overwrite any input bytes. */
        uint16_t data = array_data(p, array);
        VValue shifted = {.type = VT_USIZE, .wire = offset_elements(p, data, shifted_index, element)};
        VValue shifted_end = {.type = VT_USIZE, .wire = offset_elements(p, data, next, element)};
        VValue source_end = {.type = VT_USIZE, .wire = offset_elements(p, source.wire, count, element)};
        source.type = VT_USIZE;
        uint16_t overlap = op(p, OP_AND, compare(p, CC_LT, source, shifted_end).wire,
                              compare(p, CC_LT, shifted, source_end).wire);
        branch(p, OP_BRNZ, overlap, reserve);
    }
    write_slot(p, reuse, constant(p, VT_BOOL, 1));
    mark(p, reserve);
    reserve_array_growth(p, array, length, next, owner, read_slot(p, VT_BOOL, reuse).wire);
    move_array_items(p, element, element_address(p, array, shifted_index), element_address(p, array, index), moved);
}

static void extend_array_range(VParser *p, VValue array, VValue source, VValue count,
                               VValue owner, uint16_t owns_data, VValue index, VRecordOperation operation) {
    uint32_t done = label(p);
    branch(p, OP_BRZ, count.wire, done);
    VType element = array_of(array.type).element;
    VValue length = array_length(p, array);
    VValue room = int_op(p, OP_SUB, constant(p, VT_INT, INT32_MAX), length);
    guard_or_panic(p, compare(p, CC_LE, count, room).wire, "array is too large");
    VValue next = int_op(p, OP_ADD, length, count);
    VValue start = length, end = next;
    if (index.type) {
        open_array_gap(p, array, length, next, index, count, owner, owns_data, source);
        start = index;
        end = int_op(p, OP_ADD, index, count);
    } else {
        reserve_array_growth(p, array, length, next, owner, owns_data);
    }
    VValue stride = constant(p, VT_USIZE, element_stride(element));
    VValue args[] = {
        element_address(p, array, start),
        source,
        {.type = VT_USIZE, .wire = op(p, OP_MUL, count.wire, stride.wire)},
    };
    native_call(p, "memmove", VT_POINTER, args, 3, 3);
    if (borrows_array(element)) {
        /* Copy the range first so an overlapping source survives element transfers. */
        uint16_t counter = typed_slot(p, VT_INT);
        uint32_t loop = label(p), finish = label(p);
        write_slot(p, counter, start);
        mark(p, loop);
        VValue index = read_slot(p, VT_INT, counter);
        branch(p, OP_BRNZ, compare(p, CC_GE, index, end).wire, finish);
        VValue address = element_address(p, array, index);
        VField field = {.type = element};
        VValue item = copy_array_value(p, load_field(p, address, &field), owner, operation);
        store_field(p, address, &field, item);
        write_slot(p, counter, int_op(p, OP_ADD, index, constant(p, VT_INT, 1)));
        jump(p, loop);
        mark(p, finish);
    }
    store_field(p, array, &(VField){.type = VT_INT, .offset = V_ARRAY_LENGTH}, next);
    mark(p, done);
}

/* Evaluate the source once and materialize converted elements before the
 * destination grows. This also keeps self-insertion and slices independent
 * of any movement of the destination's backing store. */
static VValue convert_array_elements(VParser *p, VType type, VValue source, int at) {
    VType element = array_of(type).element;
    VValue count = array_length(p, source);
    p->array_scope_used = true;
    uint32_t fixed = array_of(type).length;
    if (fixed) {
        VValue required = constant(p, VT_INT, fixed);
        guard_or_panic(p, compare(p, CC_GE, count, required).wire, "array too short for fixed array cast");
        count = required;
    }
    VValue converted = fixed ? reserve_array_literal(p, type, fixed)
                             : allocate_array(p, type, count, count, p->array_scope);
    uint16_t counter = typed_slot(p, VT_INT);
    uint32_t loop = label(p), done = label(p);
    write_slot(p, counter, constant(p, VT_INT, 0));
    mark(p, loop);
    VValue index = read_slot(p, VT_INT, counter);
    branch(p, OP_BRNZ, compare(p, CC_GE, index, count).wire, done);
    VValue item = coerce(p, element, load_element(p, source, index), at, false);
    store_field(p, element_address(p, converted, index), &(VField){.type = element}, item);
    write_slot(p, counter, int_op(p, OP_ADD, index, constant(p, VT_INT, 1)));
    jump(p, loop);
    mark(p, done);
    return converted;
}

static VValue convert_interface_map(VParser *p, VType type, VValue source, int at) {
    /* Interface method slots depend on the destination type. Rebuild the
     * value column and copy the keys so later inserts keep them in sync. */
    VValue result = new_record(p, type);
    const VRecord *from = record_of(source.type), *to = record_of(type);
    for (unsigned i = 0; i < 2; i++) {
        VValue column = load_field(p, source, &from->fields[i]);
        VValue converted = convert_array_elements(p, to->fields[i].type, column, at);
        store_field(p, result, &to->fields[i], converted);
    }
    set_local_map_owner(p, result);
    return result;
}

static VValue array_growth_argument(VParser *p, VType element, int at) {
    bool spread = take(p, V_INCLUSIVE);
    if (kind(p) == '[' && peek(p) != ']' && (array_type(element) || sum_type(element))) {
        VLexer after = p->lex;
        if (v_skip_group(&after, '[') && ends_expression(after.token.kind)) {
            unsigned depth = empty_array_depth(p->lex);
            for (VType inner = element; depth && array_type(inner); inner = array_of(inner).element)
                depth--;
            /* One extra dimension supplies a batch of elements. */
            bool batch = array_type(element) && depth == 1;
            if (sum_type(element) && !option_type(element)) {
                const VRecord *sum = record_of(element);
                batch = true;
                for (uint32_t i = 0; i < sum->field_count; i++)
                    if (array_type(sum->fields[i].type)) batch = false;
            }
            if (batch) {
                enter(p);
                VValue values = array_literal(p, array_tag(element, 0, at));
                p->depth--;
                return values;
            }
        }
    }
    /* A nonempty literal may supply one row or a batch of rows. Infer its
     * dimensions before deciding which form of append to use. */
    bool infer = array_type(element) && kind(p) == '[' && peek(p) != ']' && !empty_array_depth(p->lex);
    VValue source = infer ? expression(p, 1) : typed_expression(p, 1, element);
    if (!array_type(source.type)) return source;
    /* A recursive sum can contain the very array being appended. Only
     * an explicit spread unpacks that variant into separate elements. */
    if (!spread && sum_type(element) && !option_type(element) &&
        sum_variant_index(record_of(element), source.type, (CfStr){0}) >= 0)
        return pack_sum(p, element, source, at);
    VArrayType input = array_of(source.type);
    if (array_type(element) && !array_of(element).length && array_type(input.element) &&
        array_of(input.element).length && array_of(input.element).element == array_of(element).element)
        return convert_array_elements(p, array_tag(element, 0, at), source, at);
    if (!input.length && underlying(input.element) == underlying(element)) return source;
    if (!spread) {
        if (interface_type(element)) {
            if (!record_of(element)->field_count) return source;
        } else if ((!sum_type(element) || option_type(element)) && underlying(element) != VT_ERROR) {
            return source;
        }
    }
    return convert_array_elements(p, array_tag(element, 0, at), source, at);
}

static void extend_array_at(VParser *p, VValue array, VValue item, VValue owner, uint16_t owns_data,
                            VValue index, int at) {
    VType element = array_of(array.type).element;
    if (array_type(item.type) && !array_of(item.type).length &&
        underlying(array_of(item.type).element) == underlying(element)) {
        VValue data = {.type = VT_POINTER, .wire = array_data(p, item)};
        extend_array_range(p, array, data, array_length(p, item), owner, owns_data, index, V_RECORD_SHARE);
        return;
    }
    item = coerce(p, element, item, at, false);
    if (borrows_array(element)) item = copy_array_value(p, item, owner, V_RECORD_SHARE);
    else if (index.type && record_type(element)) item = snapshot_record(p, item);
    VValue length = array_length(p, array);
    VValue limit = constant(p, VT_INT, INT32_MAX);
    guard_or_panic(p, compare(p, CC_LT, length, limit).wire, "array is too large");
    VValue one = constant(p, VT_INT, 1), next = int_op(p, OP_ADD, length, one);
    if (index.type) {
        open_array_gap(p, array, length, next, index, one, owner, owns_data, (VValue){0});
    } else {
        reserve_array_growth(p, array, length, next, owner, owns_data);
        index = length;
    }
    store_field(p, element_address(p, array, index), &(VField){.type = element}, item);
    store_field(p, array, &(VField){.type = VT_INT, .offset = V_ARRAY_LENGTH}, next);
}

static void extend_array(VParser *p, VValue array, VValue item, VValue owner, uint16_t owns_data,
                         bool prepend, int at) {
    VValue index = prepend ? constant(p, VT_INT, 0) : (VValue){0};
    extend_array_at(p, array, item, owner, owns_data, index, at);
}

static VValue array_binding_owner(VParser *p, VValue binding) {
    VValue owner = load_field(p, binding, &array_field_owner);
    guard_or_panic(p, owner.wire, "array mutation requires an allocation owner");
    owner.shared_owner = true;
    return owner;
}

static VValue ensure_array_capacity(VParser *p, VValue array, VToken method) {
    int at = method.line;
    bool length = cf_str_eq(method.text, CF_STR_LIT("grow_len"));
    bool additional = cf_str_eq(method.text, CF_STR_LIT("grow_cap"));
    if (length && !p->unsafe) cf_die(at, "V: array.grow_len requires unsafe");
    VValue required = coerce(p, VT_INT, typed_expression(p, 1, VT_INT), at, false);
    expect(p, ')', "')' after capacity argument");

    array = array_method_binding(p, array, length ? "grow_len" : additional ? "grow_cap" : "ensure_cap", at);
    VValue capacity = array_capacity(p, array);
    if (length || additional) {
        VValue base = length ? array_length(p, array) : capacity;
        VValue remaining = int_op(p, OP_SUB, constant(p, VT_INT, INT32_MAX), base);
        guard_or_panic(p, compare(p, CC_LE, required, remaining).wire, "array capacity is too large");
        required = int_op(p, OP_ADD, base, required);
        if (length)
            guard_or_panic(p, compare(p, CC_GE, required, constant(p, VT_INT, 0)).wire, "negative array length");
    }
    uint32_t done = label(p);
    branch(p, OP_BRNZ, compare(p, CC_LE, required, capacity).wire, done);
    VValue flags = owned_array_flags(p, array);
    uint16_t nogrow = op(p, OP_AND, flags.wire, constant(p, array_flags_type, V_ARRAY_NOGROW).wire);
    guard_or_panic(p, op(p, OP_LNOT, nogrow, WIRE_NONE), "array cannot grow");

    uint32_t double_capacity = label(p), grow = label(p);
    uint16_t capacity_slot = typed_slot(p, VT_I64);
    VValue two = constant(p, VT_I64, 2);
    capacity.type = VT_I64;
    capacity.wire = emit(p, OP_MUX, FLAG_PURE, 0, capacity.wire, two.wire, capacity.wire, 0);
    write_slot(p, capacity_slot, capacity);
    mark(p, double_capacity);
    capacity = read_slot(p, VT_I64, capacity_slot);
    branch(p, OP_BRNZ, compare(p, CC_GE, capacity, required).wire, grow);
    write_slot(p, capacity_slot, int_op(p, OP_ADD, capacity, capacity));
    jump(p, double_capacity);
    mark(p, grow);
    VValue maximum = constant(p, VT_I64, INT32_MAX);
    uint16_t too_large = compare(p, CC_GT, capacity, maximum).wire;
    capacity.wire = emit(p, OP_MUX, FLAG_PURE, 0, maximum.wire, capacity.wire, too_large, 0);
    capacity.type = VT_INT;
    replace_array_storage(p, array, array_length(p, array), capacity, array_binding_owner(p, array), flags);
    store_field(p, array, &array_field_writer, array);
    mark(p, done);
    if (length) store_field(p, array, &(VField){.type = VT_INT, .offset = V_ARRAY_LENGTH}, required);
    return (VValue){.type = VT_VOID, .wire = WIRE_NONE};
}

static VValue array_method_item(VParser *p, VType element, int at) {
    if (record_type(element) && word_token(token(p)) && peek(p) == ':')
        return record_init(p, record_of(element), ')', at);
    VValue item = array_growth_argument(p, element, at);
    if (array_type(item.type) && array_of(item.type).length &&
        underlying(array_of(item.type).element) == underlying(element))
        item.type = array_tag(element, 0, at);
    return item;
}

static VValue insert_array_elements(VParser *p, VValue array, int at) {
    array = array_method_binding(p, array, "insert", at);
    VValue index = coerce(p, VT_INT, typed_expression(p, 1, VT_INT), at, false);
    expect(p, ',', "',' before the insertion value");
    VType element = array_of(array.type).element;
    VValue item = array_method_item(p, element, at);
    expect(p, ')', "')' after insert arguments");
    VValue length = array_length(p, array);
    uint16_t low = compare(p, CC_GE, index, constant(p, VT_INT, 0)).wire;
    uint16_t high = compare(p, CC_LE, index, length).wire;
    guard_or_panic(p, op(p, OP_AND, low, high), "array insertion index out of bounds");
    VValue writer = load_field(p, array, &array_field_writer);
    VValue owned = compare(p, CC_EQ, writer, array);
    extend_array_at(p, array, item, array_binding_owner(p, array), owned.wire, index, at);
    return (VValue){.type = VT_VOID, .wire = WIRE_NONE};
}

static void shrink_array(VParser *p, VValue array, VValue size, bool clear_last) {
    uint32_t done = label(p), empty = label(p), unshared = label(p);
    VValue flags = array_flags(p, array);
    branch_if_array_unshared(p, array, flags, unshared);
    branch(p, OP_BRZ, size.wire, empty);
    VValue owner = array_binding_owner(p, array);
    replace_array_storage(p, array, size, size, owner, owned_array_flags(p, array));
    store_field(p, array, &array_field_writer, array);
    jump(p, done);
    mark(p, empty);
    detach_empty_array(p, array, flags);
    jump(p, done);
    mark(p, unshared);
    if (clear_last) {
        VValue bytes = constant(p, VT_USIZE, element_stride(array_of(array.type).element));
        VValue clear[] = {element_address(p, array, size), constant(p, VT_INT, 0), bytes};
        native_call(p, "memset", VT_POINTER, clear, 3, 3);
    }
    store_field(p, array, &(VField){.type = VT_INT, .offset = V_ARRAY_LENGTH}, size);
    mark(p, done);
}

static void move_array_items(VParser *p, VType element, VValue destination, VValue source, VValue count) {
    uint32_t done = label(p);
    branch(p, OP_BRZ, count.wire, done);
    VValue stride = constant(p, VT_USIZE, element_stride(element));
    VValue bytes = {.type = VT_USIZE, .wire = op(p, OP_MUL, count.wire, stride.wire)};
    VValue args[] = {destination, source, bytes};
    native_call(p, "memmove", VT_POINTER, args, 3, 3);
    mark(p, done);
}

static void erase_array_items(VParser *p, VValue array, VValue index, VValue count, VValue length) {
    VType element = array_of(array.type).element;
    VValue next = int_op(p, OP_SUB, length, count);
    VValue suffix = int_op(p, OP_ADD, index, count);
    VValue suffix_count = int_op(p, OP_SUB, length, suffix);
    move_array_items(p, element, element_address(p, array, index), element_address(p, array, suffix), suffix_count);
    VValue stride = constant(p, VT_USIZE, element_stride(element));
    VValue bytes = {.type = VT_USIZE, .wire = op(p, OP_MUL, count.wire, stride.wire)};
    VValue clear[] = {element_address(p, array, next), constant(p, VT_INT, 0), bytes};
    native_call(p, "memset", VT_POINTER, clear, 3, 3);
    store_field(p, array, &(VField){.type = VT_INT, .offset = V_ARRAY_LENGTH}, next);
}

static VValue delete_array_elements(VParser *p, VValue array, VToken method) {
    int at = method.line;
    bool many = cf_str_eq(method.text, CF_STR_LIT("delete_many"));
    array = array_method_binding(p, array, many ? "delete_many" : "delete", at);
    VType element = array_of(array.type).element;
    VValue index = coerce(p, VT_INT, typed_expression(p, 1, VT_INT), at, false);
    VValue count = constant(p, VT_INT, 1);
    if (many) {
        expect(p, ',', "',' before the deletion count");
        count = coerce(p, VT_INT, typed_expression(p, 1, VT_INT), at, false);
    }
    expect(p, ')', "')' after array deletion arguments");
    VValue length = array_length(p, array), zero = constant(p, VT_INT, 0);
    uint16_t nonnegative = op(p, OP_AND, compare(p, CC_GE, index, zero).wire,
                              compare(p, CC_GE, count, zero).wire);
    guard_or_panic(p, nonnegative, "array deletion index or count is negative");
    VValue available = int_op(p, OP_SUB, length, index);
    guard_or_panic(p, compare(p, CC_LE, count, available).wire, "array deletion exceeds bounds");

    VValue next = int_op(p, OP_SUB, length, count);
    VValue suffix = int_op(p, OP_ADD, index, count);
    VValue suffix_count = int_op(p, OP_SUB, available, count);
    VValue flags = array_flags(p, array);
    uint32_t unique = label(p), empty = label(p), done = label(p);
    branch_if_array_unshared(p, array, flags, unique);
    branch(p, OP_BRZ, next.wire, empty);
    VValue owner = array_binding_owner(p, array);
    VValue replacement = allocate_array(p, array.type, next, next, owner);
    move_array_items(p, element, element_address(p, replacement, zero), element_address(p, array, zero), index);
    move_array_items(p, element, element_address(p, replacement, index), element_address(p, array, suffix), suffix_count);
    store_array_flags(p, replacement, owned_array_flags(p, array));
    store_array_binding(p, array, replacement, owner);
    store_field(p, array, &array_field_writer, array);
    jump(p, done);

    mark(p, empty);
    detach_empty_array(p, array, flags);
    jump(p, done);

    mark(p, unique);
    branch(p, OP_BRZ, count.wire, done);
    erase_array_items(p, array, index, count, length);
    mark(p, done);
    return (VValue){.type = VT_VOID, .wire = WIRE_NONE};
}

static VValue trim_array(VParser *p, VValue array, int at) {
    array = array_method_binding(p, array, "trim", at);
    VValue size = coerce(p, VT_INT, typed_expression(p, 1, VT_INT), at, false);
    expect(p, ')', "')' after trim");
    VValue zero = constant(p, VT_INT, 0);
    guard_or_panic(p, compare(p, CC_GE, size, zero).wire, "array.trim: negative length");
    uint32_t done = label(p);
    branch(p, OP_BRNZ, compare(p, CC_GE, size, array_length(p, array)).wire, done);
    shrink_array(p, array, size, false);
    mark(p, done);
    return (VValue){.type = VT_VOID, .wire = WIRE_NONE};
}

static VValue reverse_in_place(VParser *p, VValue array, int at) {
    expect(p, ')', "')' after reverse_in_place");
    array = array_method_binding(p, array, "reverse_in_place", at);
    uint32_t size = element_stride(array_of(array.type).element);
    VValue tmp = stack_value(p, VT_POINTER, reserve_stack(p, size, 8));
    VValue one = constant(p, VT_INT, 1);
    VValue last = int_op(p, OP_SUB, array_length(p, array), one);
    uint16_t cursor = typed_slot(p, VT_INT);
    uint32_t next = label(p), done = label(p);
    write_slot(p, cursor, constant(p, VT_INT, 0));
    mark(p, next);
    VValue left = read_slot(p, VT_INT, cursor), right = int_op(p, OP_SUB, last, left);
    branch(p, OP_BRNZ, compare(p, CC_GE, left, right).wire, done);
    VValue a = element_address(p, array, left), b = element_address(p, array, right);
    copy_bytes(p, tmp, a, size);
    copy_bytes(p, a, b, size);
    copy_bytes(p, b, tmp, size);
    write_slot(p, cursor, int_op(p, OP_ADD, left, one));
    jump(p, next);
    mark(p, done);
    return (VValue){.type = VT_VOID, .wire = WIRE_NONE};
}

static VValue copy_array_ordered(VParser *p, VValue array, VToken method, bool repeat) {
    VValue count = {0};
    if (repeat) {
        count = coerce(p, VT_INT, typed_expression(p, 1, VT_INT), method.line, false);
        guard_or_panic(p, compare(p, CC_GE, count, constant(p, VT_INT, 0)).wire, "array.repeat: count is negative");
    }
    expect(p, ')', "')' after array method");
    VType element = array_of(array.type).element;
    VValue length = array_length(p, array);
    VValue size = length;
    if (repeat) {
        guard_or_panic(p, compare(p, CC_LE, count, constant(p, VT_INT, INT32_MAX)).wire, "array.repeat: length overflow");
        count.type = VT_I64;
        size = int_op(p, OP_MUL, count, length);
        guard_or_panic(p, compare(p, CC_LE, size, constant(p, VT_I64, INT32_MAX)).wire, "array.repeat: length overflow");
        size.type = VT_INT;
    }
    VValue result = allocate_array(p, array.type, size, repeat ? size : array_capacity(p, array), p->array_scope);
    p->array_scope_used = true;
    uint16_t cursor = typed_slot(p, VT_INT);
    VValue one = constant(p, VT_INT, 1);
    VValue last = int_op(p, OP_SUB, length, one);
    uint32_t next = label(p), done = label(p);
    write_slot(p, cursor, constant(p, VT_INT, 0));
    mark(p, next);
    VValue index = read_slot(p, VT_INT, cursor);
    branch(p, OP_BRNZ, compare(p, CC_GE, index, size).wire, done);
    VValue source = repeat ? int_op(p, OP_SMOD, index, length) : int_op(p, OP_SUB, last, index);
    VValue item = load_element(p, array, source);
    if (borrows_array(element)) item = transfer_array_value(p, item, p->array_scope);
    store_field(p, element_address(p, result, index), &(VField){.type = element}, item);
    write_slot(p, cursor, int_op(p, OP_ADD, index, one));
    jump(p, next);
    mark(p, done);
    return result;
}

static VValue array_end(VParser *p, VValue array, VToken method) {
    bool drop = cf_str_eq(method.text, CF_STR_LIT("drop"));
    bool pop_left = cf_str_eq(method.text, CF_STR_LIT("pop_left"));
    if (drop || pop_left) {
        array = array_method_binding(p, array, drop ? "drop" : "pop_left", method.line);
        VValue count = drop ? coerce(p, VT_INT, typed_expression(p, 1, VT_INT), method.line, false)
                            : constant(p, VT_INT, 1);
        expect(p, ')', "')' after array method");
        VValue length = array_length(p, array);
        VValue zero = constant(p, VT_INT, 0);
        VValue item = {.type = VT_VOID, .wire = WIRE_NONE};
        if (drop) {
            uint16_t positive = compare(p, CC_GT, count, zero).wire;
            count.wire = emit(p, OP_MUX, FLAG_PURE, 0, count.wire, zero.wire, positive, 0);
            uint16_t fits = compare(p, CC_LE, count, length).wire;
            count.wire = emit(p, OP_MUX, FLAG_PURE, 0, count.wire, length.wire, fits, 0);
        } else {
            guard_or_panic(p, compare(p, CC_GT, length, zero).wire, "array.pop_left: array is empty");
            item = load_element(p, array, zero);
            if (record_type(item.type)) item = snapshot_record(p, item);
            item.writable = false;
        }
        /* Advance this descriptor only. Existing slices keep their original data. */
        VValue stride = constant(p, VT_USIZE, element_stride(array_of(array.type).element));
        VValue bytes = {.type = VT_USIZE, .wire = op(p, OP_MUL, count.wire, stride.wire)};
        uint16_t data = op(p, OP_ADD, array_data(p, array), bytes.wire);
        VValue offset = int_op(p, OP_ADD, load_field(p, array, &array_offset_field), bytes);
        VValue capacity = int_op(p, OP_SUB, array_capacity(p, array), count);
        init_array_capacity(p, array, data, int_op(p, OP_SUB, length, count), capacity, offset, array_flags(p, array));
        return item;
    }
    expect(p, ')', "')' after array method");
    bool pop = cf_str_eq(method.text, CF_STR_LIT("pop"));
    bool delete_last = cf_str_eq(method.text, CF_STR_LIT("delete_last"));
    bool first = cf_str_eq(method.text, CF_STR_LIT("first"));
    if (pop || delete_last) {
        array = array_method_binding(p, array, pop ? "pop" : "delete_last", method.line);
    } else {
        VType target = array_pointer_target(array.type);
        if (target) {
            guard_or_panic(p, array.wire, "nil array reference");
            array.type = target;
        }
    }
    VValue length = array_length(p, array);
    VValue zero = constant(p, VT_INT, 0);
    const char *empty = pop ? "array.pop: array is empty" : delete_last ? "array.delete_last: array is empty" :
                        first ? "array.first: array is empty" : "array.last: array is empty";
    guard_or_panic(p, compare(p, CC_GT, length, zero).wire, empty);
    VValue index = first ? zero : int_op(p, OP_SUB, length, constant(p, VT_INT, 1));
    if (delete_last) {
        shrink_array(p, array, index, true);
        return (VValue){.type = VT_VOID, .wire = WIRE_NONE};
    }
    VValue item = load_element(p, array, index);
    /* Project a borrowed field of first()/last() from the retained element. */
    if (record_type(item.type) && (pop || !item.stable_record || p->pointer_argument_depth != p->depth))
        item = snapshot_record(p, item);
    if (pop) shrink_array(p, array, index, false);
    item.writable = false;
    return item;
}

static void replace_array_binding(VParser *p, VValue binding, VValue value) {
    VValue owner = array_binding_owner(p, binding);
    /* Slices with a sufficiently long-lived owner must keep sharing
     * their backing even when assigned to separate fields. */
    store_array_binding(p, binding, copy_array_value(p, value, owner, V_RECORD_SHARE), owner);
}

static void copy_array_descriptor(VParser *p, VValue to, VType to_type, VValue from, VType from_type, VValue size, int at) {
    VValue descriptor_size = constant(p, VT_INT, V_ARRAY_DESCRIPTOR_SIZE);
    guard_or_panic(p, compare(p, CC_EQ, size, descriptor_size).wire, "array header copy requires the full descriptor");
    VValue from_owner = load_field(p, from, &array_field_owner);
    if (to_type == VT_ARRAY_VIEW) {
        copy_bytes(p, to, from, V_ARRAY_DESCRIPTOR_SIZE);
        init_array_owner(p, to, from_owner);
        share_array_backing(p, to, from);
        return;
    }
    VType element = array_of(to_type).element;
    if (from_type != VT_ARRAY_VIEW && underlying(array_of(from_type).element) != underlying(element))
        cf_die(at, "V: array header copy requires matching element types");
    uint32_t done = label(p), bind = label(p);
    branch(p, OP_BRNZ, compare(p, CC_EQ, to, from).wire, done);
    to.type = from.type = to_type;
    if (from_type == VT_ARRAY_VIEW) {
        VValue stride = load_field(p, from, &array_element_size);
        VValue expected = constant(p, VT_INT, element_stride(element));
        guard_or_panic(p, compare(p, CC_EQ, stride, expected).wire, "array header element size does not match");
        VValue length = array_length(p, from), capacity = array_capacity(p, from);
        VValue nonnegative = compare(p, CC_GE, length, constant(p, VT_INT, 0));
        VValue fits = compare(p, CC_LE, length, capacity);
        guard_or_panic(p, op(p, OP_AND, nonnegative.wire, fits.wire), "invalid array header bounds");
        VValue empty = compare(p, CC_EQ, capacity, constant(p, VT_INT, 0));
        guard_or_panic(p, op(p, OP_OR, empty.wire, array_data(p, from)), "array header has no backing storage");
    }
    VValue owner = array_binding_owner(p, to);
    uint16_t source = typed_slot(p, to_type);
    write_slot(p, source, from);
    /* A copied header can keep its data pointer only within the same lifetime. */
    branch(p, OP_BRNZ, compare(p, CC_EQ, owner, from_owner).wire, bind);
    write_slot(p, source, transfer_array_value(p, from, owner));
    mark(p, bind);
    store_array_binding(p, to, read_slot(p, to_type, source), owner);
    mark(p, done);
}

static VValue push_array_items(VParser *p, VValue array, int at) {
    if (!p->unsafe) cf_die(at, "V: push_many requires unsafe");
    if (!writable_array(array) || array_of(array.type).length)
        cf_die(at, "V: push_many requires a mutable dynamic array");
    VType element = underlying(array_of(array.type).element);
    if (!integer_width(element) && !floating(element) && element != VT_BOOL)
        cf_die(at, "V: push_many requires numeric or bool elements");
    const VType params[] = {VT_POINTER, VT_INT};
    VValue args[MAX_CALL_ARGS];
    parse_args(p, params, 0, 2, (VParameterMask){0}, false, args);

    uint32_t done = label(p);
    branch(p, OP_BRNZ, compare(p, CC_LE, args[1], constant(p, VT_INT, 0)).wire, done);
    branch(p, OP_BRZ, args[0].wire, done);

    array = mutable_argument(p, array);
    VValue writer = load_field(p, array, &array_field_writer);
    VValue owns_data = compare(p, CC_EQ, writer, array);
    extend_array_range(p, array, args[0], args[1], array_binding_owner(p, array), owns_data.wire, (VValue){0}, V_RECORD_SHARE);
    mark(p, done);
    return (VValue){.type = VT_VOID, .wire = WIRE_NONE};
}

static VValue copy_array_elements(VParser *p, int at) {
    expect(p, V_MUT, "'mut' before the copy destination");
    VValue destination = expression(p, 1);
    if (!array_type(destination.type) || !destination.writable)
        cf_die(at, "V: copy requires a mutable destination array");
    VType element = array_of(destination.type).element;
    if (borrows_array(element))
        cf_die(at, "V: copy does not yet support elements with borrowed arrays");
    expect(p, ',', "',' before the copy source");
    VValue source = expression(p, 1);
    expect(p, ')', "')' after copy arguments");
    bool string = underlying(source.type) == VT_STRING && element == VT_BYTE;
    if (!string && (!array_type(source.type) || array_of(source.type).element != element))
        cf_die(at, "V: copy source must match the destination element type '%s'", type_name(element));

    VValue available = collection_length(p, source, at);
    VValue capacity = array_length(p, destination);
    VValue shorter = compare(p, CC_LT, available, capacity);
    VValue count = {.type = VT_INT,
        .wire = emit(p, OP_MUX, FLAG_PURE, 0, available.wire, capacity.wire, shorter.wire, 0)};
    uint32_t done = label(p);
    branch(p, OP_BRZ, count.wire, done);
    VValue stride = constant(p, VT_USIZE, element_stride(element));
    VValue args[] = {
        {.type = VT_POINTER, .wire = array_data(p, destination)},
        {.type = VT_POINTER, .wire = string ? source.wire : array_data(p, source)},
        {.type = VT_USIZE, .wire = op(p, OP_MUL, count.wire, stride.wire)},
    };
    native_call(p, "memmove", VT_POINTER, args, 3, 3);
    mark(p, done);
    return count;
}
