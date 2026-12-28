/* SQLite's exec methods own statement preparation and binding. Keep values
 * out of the generated SQL, including literals in a where clause. */
typedef struct {
    char text[4096];
    size_t used;
    int at;
} VSqlQuery;

static void sql_append(VSqlQuery *q, const char *s) {
    size_t n = strlen(s);
    if (n >= sizeof(q->text) - q->used) cf_die(q->at, "V: SQL statement too long");
    memcpy(q->text + q->used, s, n + 1);
    q->used += n;
}

static const VFieldAttribute *sql_attribute(VMemberAttributes attrs, CfStr name) {
    for (uint32_t i = 0; i < attrs.count; i++) {
        const VFieldAttribute *a = &field_attributes.data[attrs.start + i];
        if (cf_str_eq(a->name, name)) return a;
    }
    return NULL;
}

static void sql_identifier(VSqlQuery *q, CfStr name, VMemberAttributes attrs, CfStr key) {
    const VFieldAttribute *a = sql_attribute(attrs, key);
    if (a && (a->argument.kind == V_STRING || a->argument.kind == V_RAWSTRING)) {
        uint32_t offset = store_v_literal(a->argument);
        name = cf_str_cstr(g_cf.str_pool + offset);
        if (name.len >= 2 && name.ptr[0] == '"' && name.ptr[name.len - 1] == '"') {
            name.ptr++;
            name.len -= 2;
        }
    }
    bool default_table = !a && cf_str_eq(key, CF_STR_LIT("table"));
    if (default_table) {
        for (size_t i = name.len; i; i--) {
            if (name.ptr[i - 1] != '.') continue;
            name.ptr += i;
            name.len -= i;
            break;
        }
    }
    sql_append(q, "\"");
    for (size_t i = 0; i < name.len; i++) {
        char c[] = {default_table ? (char)tolower((unsigned char)name.ptr[i]) : name.ptr[i], 0};
        if (*c == '"') sql_append(q, "\"");
        sql_append(q, c);
    }
    sql_append(q, "\"");
}

static bool sql_take(VParser *p, CfStr word) {
    if (!cf_str_eq(token(p).text, word)) return false;
    v_advance(&p->lex);
    return true;
}

static VValue sql_execute(VParser *p, VValue db, VSqlQuery *query, VValue params) {
    CfStr name = params.type ? CF_STR_LIT("exec_param_many") : CF_STR_LIT("exec");
    int id = find_method(p, db, (VToken){name, V_NAME, query->at}, true);
    VFunction *fn = &functions[id];
    if (fn->param_count != (params.type ? 3 : 2) || !result_type(fn->result) ||
        !array_type(result_payload_type(fn->result)) || fn->params[1] != VT_STRING)
        cf_die(query->at, "V: expected SQLite query method");
    VValue args[] = {db, string_constant(p, query->text), params};
    if (params.type) args[2] = coerce(p, fn->params[2], params, query->at, false);
    return invoke(p, OP_CORE_CALL, id, fn->result, args, fn->param_count);
}

static VValue sql_text(VParser *p, VValue value, int at) {
    value.type = underlying(value.type);
    if (value.type == VT_STRING) return value;
    if (!integer_width(value.type) && !floating(value.type)) cf_die(at, "V: unsupported SQL parameter type '%s'", type_name(value.type));
    return interpolated_value(p, value, at);
}

static VType sql_column_type(VType type) {
    return option_type(type) ? record_of(type)->fields[0].type : type;
}

static VValue sql_rows(VParser *p, VValue rows, VType type, uint32_t columns, int at) {
    const VRecord *record = record_of(type);
    VType row = array_of(rows.type).element;
    int vals = record_type(row) ? field_index(record_of(row), CF_STR_LIT("vals")) : -1;
    if (vals < 0 || record_of(row)->fields[vals].type != array_tag(VT_STRING, 0, at))
        cf_die(at, "V: expected SQLite rows");
    VValue n = array_length(p, rows);
    p->array_scope_used = true;
    VValue output = allocate_array(p, array_tag(type, 0, at), n, n, p->array_scope);
    uint16_t index = slot(p);
    write_slot(p, index, constant(p, VT_INT, 0));
    uint32_t loop = label(p), done = label(p);
    mark(p, loop);
    VValue i = read_slot(p, VT_INT, index);
    branch(p, OP_BRZ, compare(p, CC_LT, i, n).wire, done);
    VValue values = load_field(p, load_element(p, rows, i), &record_of(row)->fields[vals]);
    VValue dest = element_address(p, output, i);
    guard_or_panic(p, compare(p, CC_EQ, array_length(p, values), constant(p, VT_INT, columns)).wire,
                   "unexpected SQL column count");
    uint32_t column = 0;
    for (uint32_t k = 0; k < record->field_count; k++) {
        const VField *field = &record->fields[k];
        VType scalar = sql_column_type(field->type);
        VValue item = load_element(p, values, constant(p, VT_INT, column++));
        if (floating(underlying(scalar))) {
            item.type = VT_POINTER;
            item = native_call(p, "atof", VT_F64, &item, 1, 1);
            item = coerce(p, underlying(scalar), item, at, true);
        } else if (integer_width(underlying(scalar))) {
            item.type = VT_POINTER;
            item = native_call(p, "atoll", VT_I64, &item, 1, 1);
            item = coerce(p, underlying(scalar), item, at, true);
        }
        item.type = scalar;
        if (option_type(field->type)) {
            /* sqlite.Row maps NULL to an empty string. Preserve presence
             * with a separate IS NOT NULL column in the projection. */
            VValue flag = load_element(p, values, constant(p, VT_INT, column++));
            flag.type = VT_POINTER;
            VValue present = native_call(p, "atoll", VT_I64, &flag, 1, 1);
            item = pack_option(p, field->type, item, at);
            store_field(p, item, &sum_tag_field, present);
        }
        store_field(p, dest, field, item);
    }
    write_slot(p, index, int_op(p, OP_ADD, i, constant(p, VT_INT, 1)));
    jump(p, loop);
    mark(p, done);
    return output;
}

static bool sql_start(VParser *p) {
    return kind(p) == V_NAME && peek(p) == V_NAME && cf_str_eq(token(p).text, CF_STR_LIT("sql"));
}

static const VField *sql_field(VParser *p, const VRecord *record) {
    VToken key = expect(p, V_NAME, "a column");
    int k = field_index(record, key.text);
    if (k < 0) cf_die(key.line, "V: unknown SQL column '%.*s'", CF_STR_FMT(key.text));
    return &record->fields[k];
}

static void sql_column(VSqlQuery *query, const VField *field) {
    sql_identifier(query, field->name, field->attributes, CF_STR_LIT("sql"));
}

/* A bulk update binds one row of parameters per source element, in
 * placeholder order. Scalar operands are evaluated once for the batch. */
typedef struct {
    VValue value;
    const VField *field;
} VSqlOperand;

static VSqlOperand sql_operand(VParser *p, VType type, int *source, int at) {
    if (kind(p) == V_NAME && peek(p) == '.') {
        int id = find_local(p, token(p).text);
        if (id >= 0 && array_type(p->locals[id].type)) {
            VType element = array_of(p->locals[id].type).element;
            if (comptime_struct_type(element)) {
                if (*source >= 0 && *source != id) cf_die(at, "V: bulk update requires a single source array");
                *source = id;
                v_advance(&p->lex);
                v_advance(&p->lex);
                return (VSqlOperand){.field = sql_field(p, record_of(element))};
            }
        }
    }
    return (VSqlOperand){.value = sql_text(p, typed_expression(p, 1, type), at)};
}

static VValue sql_update(VParser *p, VSqlQuery *q, const VRecord *record) {
    if (!sql_take(p, CF_STR_LIT("set"))) cf_die(q->at, "V: expected set after SQL table");
    VSqlOperand args[MAX_CALL_ARGS];
    unsigned count = 0;
    int source = -1;
    sql_append(q, " SET ");
    do {
        if (count == MAX_CALL_ARGS) cf_die(q->at, "V: too many SQL update columns");
        const VField *field = sql_field(p, record);
        if (count) sql_append(q, ", ");
        sql_column(q, field);
        expect(p, '=', "'=' in SQL update");
        sql_append(q, " = ?");
        args[count++] = sql_operand(p, sql_column_type(field->type), &source, q->at);
    } while (take(p, ','));
    if (sql_take(p, CF_STR_LIT("where"))) {
        if (count == MAX_CALL_ARGS) cf_die(q->at, "V: too many SQL parameters");
        const VField *field = sql_field(p, record);
        expect(p, V_EQ, "'==' in SQL filter");
        sql_append(q, " WHERE ");
        sql_column(q, field);
        sql_append(q, " = ?");
        args[count++] = sql_operand(p, sql_column_type(field->type), &source, q->at);
    }
    VType strings = array_tag(VT_STRING, 0, q->at);
    if (source < 0) {
        VValue params = reserve_array_literal(p, strings, count);
        for (unsigned i = 0; i < count; i++) store_array_literal_element(p, params, i, args[i].value);
        return params;
    }
    VValue input = local_value(p, source), n = array_length(p, input);
    p->array_scope_used = true;
    VValue batch = allocate_array(p, array_tag(strings, 0, q->at), n, n, p->array_scope);
    uint16_t index = slot(p);
    write_slot(p, index, constant(p, VT_INT, 0));
    uint32_t loop = label(p), done = label(p);
    mark(p, loop);
    VValue i = read_slot(p, VT_INT, index);
    branch(p, OP_BRZ, compare(p, CC_LT, i, n).wire, done);
    VValue row = load_element(p, input, i), size = constant(p, VT_INT, count);
    VValue params = allocate_array(p, strings, size, size, p->array_scope);
    for (unsigned k = 0; k < count; k++) {
        VValue item = args[k].field ? sql_text(p, load_field(p, row, args[k].field), q->at) : args[k].value;
        store_array_literal_element(p, params, k, item);
    }
    store_field(p, element_address(p, batch, i), &(VField){.type = strings}, params);
    write_slot(p, index, int_op(p, OP_ADD, i, constant(p, VT_INT, 1)));
    jump(p, loop);
    mark(p, done);
    return batch;
}

static VValue sql_expression(VParser *p) {
    int at = line(p);
    v_advance(&p->lex);
    VToken database = expect(p, V_NAME, "a database variable");
    int local = find_local(p, database.text);
    if (local < 0) cf_die(at, "V: expected local SQLite connection");
    VValue db = local_value(p, local);
    while (take(p, '.')) {
        VType owner = method_receiver_type(db.type);
        if (!record_type(owner)) cf_die(at, "V: expected a database field");
        db = load_field(p, db, sql_field(p, record_of(owner)));
    }
    if (!record_type(db.type) || record_of(db.type)->module >= p->program->module_count ||
        !cf_str_eq(p->program->modules[record_of(db.type)->module].name, CF_STR_LIT("sqlite")))
        cf_die(at, "V: SQL requires a SQLite connection");
    expect(p, '{', "'{' before SQL");
    uint32_t done = label(p);
    VValue result = {0};
    do {
        VSqlQuery query = {.at = at};
        bool create = sql_take(p, CF_STR_LIT("create"));
        bool drop = !create && sql_take(p, CF_STR_LIT("drop"));
        bool insert = !create && !drop && sql_take(p, CF_STR_LIT("insert"));
        bool select = !create && !drop && !insert && sql_take(p, CF_STR_LIT("select"));
        bool update = !create && !drop && !insert && !select && sql_take(p, CF_STR_LIT("update"));
        VValue object = {0}, params = {0};
        if (insert) {
            VToken source = expect(p, V_NAME, "an insert variable");
            int id = find_local(p, source.text);
            if (id < 0 || !sql_take(p, CF_STR_LIT("into"))) cf_die(at, "V: expected insert variable into table");
            object = local_value(p, id);
        } else if (select) {
            if (!sql_take(p, CF_STR_LIT("from"))) cf_die(at, "V: expected select from table");
        } else if (!update && (!(create || drop) || !sql_take(p, CF_STR_LIT("table")))) {
            cf_die(line(p), "V: unsupported SQL statement");
        }
        VType type = parse_type(p);
        bool bulk = insert && array_type(object.type);
        if (!comptime_struct_type(type) || (insert && type != (bulk ? array_of(object.type).element : object.type))) cf_die(at, "V: expected matching SQL record");
        VRecord *record = record_of(type);
        layout_record(p, record);
        if (!result.type) result = new_result(p, result_tag(select ? array_tag(type, 0, at) : VT_INT, at));
        else if (select) cf_die(at, "V: select must be the only query in its block");
        sql_append(&query, select ? "SELECT " : create ? "CREATE TABLE " : drop ? "DROP TABLE " :
                   update ? "UPDATE " : "INSERT INTO ");
        if (!select) {
            sql_identifier(&query, cf_str_cstr(record->name), record->attributes, CF_STR_LIT("table"));
            if (insert || create) sql_append(&query, " (");
        }
        uint32_t columns = 0;
        for (uint32_t i = 0; !drop && !update && i < record->field_count; i++) {
            const VField *f = &record->fields[i];
            if (create && array_type(f->type) && sql_attribute(f->attributes, CF_STR_LIT("fkey"))) continue;
            VType scalar = underlying(sql_column_type(f->type));
            bool text = scalar == VT_STRING;
            bool real = floating(scalar);
            if (!text && !real && !integer_width(scalar))
                cf_die(at, "V: unsupported SQL field '%.*s'", CF_STR_FMT(f->name));
            if (columns++) sql_append(&query, ", ");
            sql_identifier(&query, f->name, f->attributes, CF_STR_LIT("sql"));
            if (option_type(f->type)) {
                if (select) {
                    sql_append(&query, ", ");
                    sql_identifier(&query, f->name, f->attributes, CF_STR_LIT("sql"));
                    sql_append(&query, " IS NOT NULL");
                }
                if (!create) columns++;
            }
            if (create) {
                sql_append(&query, text ? " TEXT" : real ? " REAL" : " INTEGER");
                /* INTEGER PRIMARY KEY already assigns SQLite row ids. */
                if (sql_attribute(f->attributes, CF_STR_LIT("primary"))) sql_append(&query, " PRIMARY KEY");
            }
        }
        if (update) params = sql_update(p, &query, record);
        else if (select) {
            sql_append(&query, " FROM ");
            sql_identifier(&query, cf_str_cstr(record->name), record->attributes, CF_STR_LIT("table"));
            if (sql_take(p, CF_STR_LIT("where"))) {
                VToken key = expect(p, V_NAME, "a column");
                int k = field_index(record, key.text);
                if (k < 0) cf_die(key.line, "V: unknown SQL column");
                expect(p, V_EQ, "'==' in SQL filter");
                sql_append(&query, " WHERE ");
                sql_identifier(&query, key.text, record->fields[k].attributes, CF_STR_LIT("sql"));
                sql_append(&query, " = ?");
                params = reserve_array_literal(p, array_tag(VT_STRING, 0, at), 1);
                VValue rhs = typed_expression(p, 1, sql_column_type(record->fields[k].type));
                store_array_literal_element(p, params, 0, sql_text(p, rhs, at));
            }
            if (sql_take(p, CF_STR_LIT("order"))) {
                if (!sql_take(p, CF_STR_LIT("by"))) cf_die(at, "V: expected by after order");
                sql_append(&query, " ORDER BY ");
                do {
                    sql_column(&query, sql_field(p, record));
                    if (sql_take(p, CF_STR_LIT("desc"))) sql_append(&query, " DESC");
                    else sql_take(p, CF_STR_LIT("asc"));
                    if (!take(p, ',')) break;
                    sql_append(&query, ", ");
                } while (true);
            }
            if (sql_take(p, CF_STR_LIT("limit"))) {
                VValue limit = typed_expression(p, 1, VT_INT);
                if (!integer_width(underlying(limit.type))) cf_die(at, "V: expected integer SQL limit");
                sql_append(&query, " LIMIT ?");
                VValue args = reserve_array_literal(p, array_tag(VT_STRING, 0, at), params.type ? 2 : 1);
                if (params.type)
                    store_array_literal_element(p, args, 0, load_element(p, params, constant(p, VT_INT, 0)));
                store_array_literal_element(p, args, params.type ? 1 : 0, sql_text(p, limit, at));
                params = args;
            }
        } else if (insert) {
            if (!columns) cf_die(at, "V: insert requires a stored column");
            sql_append(&query, ") VALUES (");
            VType strings = array_tag(VT_STRING, 0, at);
            uint16_t index = 0;
            uint32_t loop = 0, end = 0;
            VValue batch = {0}, irow = {0};
            if (bulk) {
                p->array_scope_used = true;
                VValue n = array_length(p, object);
                batch = allocate_array(p, array_tag(strings, 0, at), n, n, p->array_scope);
                index = slot(p);
                write_slot(p, index, constant(p, VT_INT, 0));
                loop = label(p);
                end = label(p);
                mark(p, loop);
                irow = read_slot(p, VT_INT, index);
                branch(p, OP_BRZ, compare(p, CC_LT, irow, n).wire, end);
                object = load_element(p, object, irow);
                VValue size = constant(p, VT_INT, columns);
                params = allocate_array(p, strings, size, size, p->array_scope);
            } else params = reserve_array_literal(p, strings, columns);
            uint32_t k = 0;
            for (uint32_t i = 0; i < record->field_count; i++) {
                const VField *f = &record->fields[i];
                const VFieldAttribute *sql = sql_attribute(f->attributes, CF_STR_LIT("sql"));
                bool serial = sql && cf_str_eq(sql->argument.text, CF_STR_LIT("serial"));
                if (k) sql_append(&query, ", ");
                VValue item = load_field(p, object, f);
                if (option_type(f->type)) {
                    sql_append(&query, "CASE WHEN ? = '1' THEN ? ELSE NULL END");
                    VValue present = load_field(p, item, &sum_tag_field);
                    store_array_literal_element(p, params, k++, sql_text(p, present, at));
                    uint32_t absent = label(p), finish = label(p);
                    branch(p, OP_BRZ, present.wire, absent);
                    store_array_literal_element(p, params, k, sql_text(p, load_option_payload(p, item), at));
                    jump(p, finish);
                    mark(p, absent);
                    store_array_literal_element(p, params, k++, string_constant(p, ""));
                    mark(p, finish);
                } else {
                    sql_append(&query, serial ? "NULLIF(?, '0')" : "?");
                    store_array_literal_element(p, params, k++, sql_text(p, item, at));
                }
            }
            if (bulk) {
                store_field(p, element_address(p, batch, irow), &(VField){.type = strings}, params);
                write_slot(p, index, int_op(p, OP_ADD, irow, constant(p, VT_INT, 1)));
                jump(p, loop);
                mark(p, end);
                params = batch;
            }
        }
        if (create || insert) sql_append(&query, ")");
        VValue response = sql_execute(p, db, &query, params);
        VValue error = load_field(p, response, &result_error_field);
        store_field(p, result, &result_error_field, error);
        branch(p, OP_BRNZ, error.wire, done);
        if (select) store_result_payload(p, result, sql_rows(p, load_result_payload(p, response), type, columns, at));
        else if (insert || update) {
            VToken changes = {CF_STR_LIT("get_affected_rows_count"), V_NAME, at};
            int id = find_method(p, db, changes, true);
            if (functions[id].param_count != 1 || functions[id].result != VT_INT)
                cf_die(at, "V: expected SQLite row count method");
            store_result_payload(p, result, invoke(p, OP_CORE_CALL, id, VT_INT, &db, 1));
        } else store_result_payload(p, result, constant(p, VT_INT, 0));
        take(p, ';');
        if (select) break;
    } while (kind(p) != '}');
    expect(p, '}', "'}' after SQL");
    mark(p, done);
    return result;
}
