/* All array callbacks receive (value, index, array), except reducers and
 * comparators. Read the element again on each step, using the initial length. */
static CfTsAny *cf_ts_type_error(const char *message) {
    if (!cf_ts_guard_depth) cf_ts_core_error(message);
    CfTsAny *error = cf_ts_native_error("TypeError", message);
    __cf_ts_raise(error, false);
    return 0;
}

static size_t cf_ts_array_like_length(CfTsAny *source);

double __cf_ts_math_list(double result, CfTsAny *args, bool maximum) {
    for (size_t i = 0; i < args->as.collection->length; i++)
        result = __cf_ts_math_extreme(result, __cf_ts_number(cf_ts_at(args, i)), maximum);
    return result;
}

CfTsAny *__cf_ts_array_visit(CfTsAny *array, CfTsAny *fn, CfTsAny *self, const CfTsString *op) {
    cf_ts_callable(fn);
    if (array->tag == CF_TS_OBJECT && ((TsAggregate *)array)->table && cf_ts_node_equal(op, "forEach"))
        return cf_ts_table_each(array, fn, self);
    bool map = cf_ts_node_equal(op, "map");
    bool flat = cf_ts_node_equal(op, "flatMap");
    bool filter = cf_ts_node_equal(op, "filter");
    bool some = cf_ts_node_equal(op, "some");
    bool every = cf_ts_node_equal(op, "every");
    bool find = cf_ts_node_equal(op, "find") || cf_ts_node_equal(op, "findLast");
    bool index = cf_ts_node_equal(op, "findIndex") || cf_ts_node_equal(op, "findLastIndex");
    bool reverse = cf_ts_node_equal(op, "findLast") || cf_ts_node_equal(op, "findLastIndex");
    CfTsAny *out = map || flat || filter ? __cf_ts_any_array() : __cf_ts_any_empty(false);
    size_t length = cf_ts_array_like_length(array);
    for (size_t j = 0; j < length; j++) {
        size_t i = reverse ? length-1-j : j;
        CfTsAny *key = __cf_ts_any_from_number(i);
        CfTsAny *item = array->tag == CF_TS_ARRAY ? __cf_ts_any_retain(cf_ts_at(array, i))
                                                 : __cf_ts_any_get(array, key);
        CfTsAny *value = cf_ts_apply(fn, self, item, key, array, 0);
        __cf_ts_any_release(key);
        if (!value) {
            __cf_ts_any_release(item);
            __cf_ts_any_release(out);
            return 0;
        }
        bool yes = __cf_ts_any_truthy(value);
        if (flat && value->tag == CF_TS_ARRAY) __cf_ts_array_extend(out, value);
        else if (flat || map) __cf_ts_array_push(out, value);
        else if (filter && yes) __cf_ts_array_push(out, item);
        __cf_ts_any_release(value);
        if (find && yes) return item;
        __cf_ts_any_release(item);
        if (index && yes) return __cf_ts_any_from_number(i);
        if ((some && yes) || (every && !yes)) return __cf_ts_any_from_bool(yes);
    }
    if (some || every) return __cf_ts_any_from_bool(every);
    if (index) return __cf_ts_any_from_number(-1);
    return out;
}

CfTsAny *__cf_ts_reduce(CfTsAny *array, CfTsAny *fn, CfTsAny *initial, long long flags) {
    cf_ts_core_expect_tag(array, CF_TS_ARRAY, "array");
    cf_ts_callable(fn);
    size_t length = array->as.collection->length;
    CfTsAny *acc = (flags & 1) ? __cf_ts_any_retain(initial) : 0;
    for (size_t j = 0; j < length; j++) {
        size_t i = (flags & 2) ? length-1-j : j;
        CfTsAny *item = cf_ts_at(array, i);
        if (!acc) acc = __cf_ts_any_retain(item);
        else {
            CfTsAny *key = __cf_ts_any_from_number(i);
            CfTsAny *next = cf_ts_apply(fn, __cf_ts_any_empty(false), acc, item, key, array);
            __cf_ts_any_release(key);
            __cf_ts_any_release(acc);
            if (!next) return 0;
            acc = next;
        }
    }
    return acc ? acc : cf_ts_type_error("reduce of empty array with no initial value");
}

static int cf_ts_sort_compare(CfTsAny *fn, CfTsAny *a, CfTsAny *b) {
    if (a->tag == CF_TS_UNDEFINED || b->tag == CF_TS_UNDEFINED)
        return (a->tag == CF_TS_UNDEFINED) - (b->tag == CF_TS_UNDEFINED);
    if (fn->tag != CF_TS_UNDEFINED) {
        CfTsAny *value = cf_ts_apply(fn, __cf_ts_any_empty(false), a, b, 0, 0);
        if (!value) return 2;
        double n = __cf_ts_any_expect_number(value);
        __cf_ts_any_release(value);
        return (n > 0) - (n < 0);
    }
    CfTsStringPart part;
    part.kind = CF_TS_PART_ANY;
    part.value.any = a;
    CfTsString *left = __cf_ts_join_parts(&part, 1);
    part.kind = CF_TS_PART_ANY;
    part.value.any = b;
    CfTsString *right = __cf_ts_join_parts(&part, 1);
    size_t i = 0;
    while (i < left->length && i < right->length && left->text[i] == right->text[i]) i++;
    int result = i == left->length || i == right->length ?
        (left->length > right->length) - (left->length < right->length) :
        (left->text[i] > right->text[i]) - (left->text[i] < right->text[i]);
    __cf_ts_string_release(left);
    __cf_ts_string_release(right);
    return result;
}

/* Stable merge sort on a snapshot. A comparator may throw or mutate the
 * source array, so write back only after all comparisons succeeded. */
CfTsAny *__cf_ts_sort(CfTsAny *array, CfTsAny *fn, bool copy) {
    cf_ts_core_expect_tag(array, CF_TS_ARRAY, "array");
    if (fn->tag != CF_TS_UNDEFINED) cf_ts_callable(fn);
    size_t n = array->as.collection->length;
    CfTsAny *out = __cf_ts_any_array();
    __cf_ts_array_extend(out, array);
    if (out->as.collection->dense_kind) cf_ts_collection_materialize(out->as.collection);
    CfTsProperty *items = out->as.collection->entries;
    CfTsProperty *temp = n > 1 ? malloc(n * sizeof(CfTsProperty)) : 0;
    if (n > 1 && !temp) abort();
    for (size_t width = 1; width < n; width *= 2) {
        for (size_t start = 0; start + width < n; start += 2 * width) {
            size_t mid = start + width;
            size_t end = mid + width < n ? mid + width : n;
            size_t l = start, r = mid;
            for (size_t i = start; i < end; i++) {
                /* Ask whether the later item precedes the earlier one.
                 * This keeps equal items stable and matches the operand
                 * order of Node's two-element sorts for JS callbacks. */
                if (l == mid) { temp[i] = items[r++]; continue; }
                if (r == end) { temp[i] = items[l++]; continue; }
                int cmp = cf_ts_sort_compare(fn, cf_ts_slot_box(out->as.collection, &items[r]),
                                             cf_ts_slot_box(out->as.collection, &items[l]));
                if (cmp == 2) {
                    free(temp);
                    __cf_ts_any_release(out);
                    return 0;
                }
                if (cmp >= 0) temp[i] = items[l++];
                else temp[i] = items[r++];
            }
            memcpy(items + start, temp + start, (end - start) * sizeof(CfTsProperty));
        }
    }
    free(temp);
    if (copy) return out;
    cf_ts_check_writable(array);
    if (array->as.collection->dense_kind) cf_ts_collection_materialize(array->as.collection);
    for (size_t i = 0; i < n; i++) {
        CfTsProperty *entry = &array->as.collection->entries[i], old = *entry;
        *entry = items[i];
        if (!entry->numeric) __cf_ts_any_retain(entry->slot.box);
        cf_ts_slot_drop(&old);
    }
    __cf_ts_any_release(out);
    return __cf_ts_any_retain(array);
}

bool __cf_ts_is_array(const CfTsAny *value) {
    return value->tag == CF_TS_ARRAY;
}

/* Use an explicit stack so deep arrays do not consume the native stack. */
CfTsAny *__cf_ts_flat(CfTsAny *array, double depth) {
    cf_ts_core_expect_tag(array, CF_TS_ARRAY, "array");
    typedef struct { CfTsCollection *items; size_t next; } Frame;
    size_t capacity = 0, level = 0;
    Frame *stack = cf_ts_grow_buffer(0, &capacity, sizeof(Frame));
    stack[0].items = array->as.collection;
    stack[0].next = 0;
    CfTsAny *out = __cf_ts_any_array();
    for (;;) {
        Frame *top = &stack[level];
        if (top->items->dense_kind) cf_ts_collection_materialize(top->items);
        if (top->next == top->items->length) {
            if (!level) break;
            level--;
            continue;
        }
        CfTsAny *value = cf_ts_slot_box((CfTsCollection *)top->items, &top->items->entries[top->next++]);
        if (value->tag == CF_TS_ARRAY && level + 1 <= depth) {
            if (++level == capacity) stack = cf_ts_grow_buffer(stack, &capacity, sizeof(Frame));
            stack[level].items = value->as.collection;
            stack[level].next = 0;
        } else __cf_ts_array_push(out, value);
    }
    free(stack);
    return out;
}

bool __cf_ts_includes(CfTsAny *array, CfTsAny *value, double start) {
    if (array->tag != CF_TS_ARRAY || value->tag != CF_TS_NUMBER || value->as.number == value->as.number)
        return __cf_ts_index_of(array, value, start) >= 0;
    size_t length = array->as.collection->length;
    if (start >= (double)length) return false;
    size_t i = start > 0 ? (size_t)start : 0;
    if (start <= -1 && start > -(double)length) i = length - (size_t)(-start);
    for (; i < length; i++) {
        CfTsAny *item = cf_ts_at(array, i);
        if (item->tag == CF_TS_NUMBER && item->as.number != item->as.number) return true;
    }
    return false;
}

CfTsAny *__cf_ts_at(CfTsAny *self, double index) {
    if (self->tag != CF_TS_ARRAY && self->tag != CF_TS_STRING && self->tag != CF_TS_BUFFER) {
        CfTsAny *method = cf_ts_instance_method(self, "at");
        if (!method) return cf_ts_type_error("expected an indexed receiver");
        CfTsAny *arg = __cf_ts_any_from_number(index);
        CfTsAny *result = cf_ts_call_instance(self, method, arg, 0);
        __cf_ts_any_release(arg);
        return result;
    }
    size_t n = cf_ts_array_like_length(self);
    if (index != index) index = 0;
    if (index >= n || index <= -(double)n - 1) return __cf_ts_any_empty(false);
    size_t i = index <= -1 ? n - (size_t)-index : index > 0 ? (size_t)index : 0;
    if (i >= n) return __cf_ts_any_empty(false);
    if (self->tag == CF_TS_ARRAY) return __cf_ts_item(self, i);
    if (self->tag == CF_TS_BUFFER) return __cf_ts_any_from_number(((unsigned char *)(self+1))[i]);
    return cf_ts_box_owned_string(cf_ts_node_slice(self->as.string, i, i+1));
}

CfTsAny *__cf_ts_reverse(CfTsAny *self) {
    if (self->tag != CF_TS_ARRAY) {
        CfTsAny *method = cf_ts_instance_method(self, "reverse");
        if (method) return cf_ts_call_instance(self, method, 0, 0);
        return cf_ts_type_error("expected array");
    }
    cf_ts_check_writable(self);
    CfTsCollection *a = self->as.collection;
    if (a->dense_kind) cf_ts_collection_materialize(a);
    for (size_t i = 0; i < a->length / 2; i++) {
        size_t j = a->length - 1 - i;
        CfTsProperty item = a->entries[i];
        a->entries[i] = a->entries[j];
        a->entries[j] = item;
    }
    return __cf_ts_any_retain(self);
}

CfTsAny *__cf_ts_array_take(CfTsAny *array, bool front) {
    if (array->tag != CF_TS_ARRAY) {
        CfTsAny *method = cf_ts_instance_method(array, front ? "shift" : "pop");
        if (method) return cf_ts_call_instance(array, method, 0, 0);
        return cf_ts_type_error("expected array");
    }
    cf_ts_check_writable(array);
    CfTsCollection *a = array->as.collection;
    if (a->dense_kind) cf_ts_collection_materialize(a);
    if (!a->length) return __cf_ts_any_empty(false);
    size_t index = front ? 0 : a->length - 1;
    /* Transfer the removed slot's reference to the caller. */
    CfTsAny *value = cf_ts_slot_box(a, &a->entries[index]);
    a->length--;
    for (size_t i = index; i < a->length; i++) a->entries[i] = a->entries[i+1];
    return value;
}

/* The caller transfers the removed references to the result first. Move
 * the untouched suffix in place, retaining only the fresh arguments. */
static void cf_ts_replace_items(CfTsCollection *a, size_t start, size_t remove,
                                CfTsCollection *items, size_t skip) {
    if (a->dense_kind) cf_ts_collection_materialize(a);
    if (items->dense_kind) cf_ts_collection_materialize(items);
    size_t add = items->length - skip;
    size_t length = a->length - remove + add;
    while (length > a->capacity)
        cf_ts_grow_entries(a);
    if (add > remove) {
        for (size_t i = a->length; i > start + remove; i--)
            a->entries[i-1+add-remove] = a->entries[i-1];
    } else if (add < remove) {
        for (size_t i = start + remove; i < a->length; i++)
            a->entries[i-remove+add] = a->entries[i];
    }
    for (size_t i = 0; i < add; i++) {
        a->entries[start+i] = items->entries[skip+i];
        if (!a->entries[start+i].numeric) __cf_ts_any_retain(a->entries[start+i].slot.box);
    }
    a->length = length;
}

CfTsAny *__cf_ts_splice(CfTsAny *array, CfTsAny *args) {
    if (array->tag != CF_TS_ARRAY) {
        CfTsAny *method = cf_ts_instance_method(array, "splice");
        if (!method) return cf_ts_type_error("expected array");
        __cf_ts_any_retain(method);
        CfTsAny *result = __cf_ts_invoke(method, array, args);
        __cf_ts_any_release(method);
        return result;
    }
    cf_ts_check_writable(array);
    CfTsCollection *a = array->as.collection;
    if (a->dense_kind) cf_ts_collection_materialize(a);
    size_t argc = args->as.collection->length;
    CfTsAny *out = __cf_ts_any_array();
    if (!argc) return out;
    size_t start = cf_ts_slice_index(__cf_ts_number(cf_ts_at(args, 0)), a->length);
    size_t remove = a->length - start;
    if (argc > 1) {
        double count = __cf_ts_number(cf_ts_at(args, 1));
        if (!(count > 0)) remove = 0;
        else if (count < remove) remove = (size_t)count;
    }
    for (size_t i = 0; i < remove; i++) {
        CfTsAny *item = cf_ts_slot_box(a, &a->entries[start+i]);
        __cf_ts_array_push(out, item);
        __cf_ts_any_release(item);
    }
    cf_ts_replace_items(a, start, remove, args->as.collection, argc < 2 ? argc : 2);
    return out;
}

CfTsAny *__cf_ts_unshift_items(CfTsAny *array, CfTsAny *items) {
    if (array->tag != CF_TS_ARRAY) {
        CfTsAny *method = cf_ts_instance_method(array, "unshift");
        if (!method) return cf_ts_type_error("expected array");
        __cf_ts_any_retain(method);
        CfTsAny *result = __cf_ts_invoke(method, array, items);
        __cf_ts_any_release(method);
        return result;
    }
    cf_ts_check_writable(array);
    CfTsCollection *a = array->as.collection;
    cf_ts_replace_items(a, 0, 0, items->as.collection, 0);
    return __cf_ts_any_from_number(a->length);
}

double __cf_ts_push_items(CfTsAny *array, CfTsAny *items) {
    if (array->tag == CF_TS_OBJECT) {
        CfTsAny *push = cf_ts_node_get(array, "push");
        if (push) {
            CfTsAny *result = __cf_ts_invoke(push, array, items);
            if (!result) return 0;
            double n = result->tag == CF_TS_NUMBER ? result->as.number : __cf_ts_any_truthy(result);
            __cf_ts_any_release(result);
            return n;
        }
    }
    cf_ts_core_expect_tag(array, CF_TS_ARRAY, "array");
    __cf_ts_array_extend(array, items);
    return array->as.collection->length;
}
