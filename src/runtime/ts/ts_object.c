/* Own-property updates and shallow copies for native TypeScript objects. */
CfTsAny *__cf_ts_any_from_bool(bool boolean);
double __cf_ts_array_push(CfTsAny *array, CfTsAny *value);
void __cf_ts_set_index(CfTsAny *object, double index, CfTsAny *value);
static bool cf_ts_core_length_key(const CfTsString *key) {
    return key->length == 6 && key->text[0] == 'l' && key->text[1] == 'e' &&
           key->text[2] == 'n' && key->text[3] == 'g' && key->text[4] == 't' &&
           key->text[5] == 'h';
}

static void cf_ts_object_put(CfTsAny *object, CfTsString *key, CfTsAny *value) {
    if (object->tag == CF_TS_BUFFER) {
        uint32_t i = cf_ts_core_array_index(key);
        if (i < object->as.byte_length) ((unsigned char *)(object+1))[i] = cf_ts_buffer_byte(__cf_ts_number(value));
        return;
    }
    if ((object->tag == CF_TS_ARRAY || object->tag == CF_TS_OBJECT) &&
        ((const TsAggregate *)object)->frozen)
        cf_ts_core_error("cannot modify frozen value");
    if (object->tag == CF_TS_ARRAY) {
        CfTsCollection *array = object->as.collection;
        if (array->dense_kind) cf_ts_collection_materialize(array);
        if (cf_ts_core_length_key(key)) {
            double length = __cf_ts_number(value);
            if (!(length >= 0 && length <= 4294967295.0) || (uint32_t)length != length)
                cf_ts_core_error("invalid array length");
            if (length > array->length) cf_ts_core_error("cannot grow a dense array by assigning length");
            while (array->length > (size_t)length) {
                CfTsAny *old = array->entries[--array->length].value;
                if (old && old->lifetime.refs) __cf_ts_any_release(old);
            }
            return;
        }
        uint32_t index = cf_ts_core_array_index(key);
        if (index == 0xffffffffu || index > array->length) {
            fprintf(stderr, "cfabric: TypeScript: expected a dense array index\n");
            exit(1);
        }
        if (index == array->length) __cf_ts_array_push(object, value);
        else {
            CfTsAny *old = array->entries[index].value;
            if (value->lifetime.refs) value->lifetime.refs++;
            array->entries[index].value = value;
            if (old && old->lifetime.refs) __cf_ts_any_release(old);
        }
        return;
    }
    cf_ts_core_expect_tag(object, CF_TS_OBJECT, "object");
    CfTsCollection *collection = object->as.collection;
    cf_ts_prepare_lookup(collection);
    size_t *slot = collection->capacity ? cf_ts_core_find_property(collection, key) : 0;
    if (slot && *slot) {
        CfTsProperty *entry = &collection->entries[*slot - 1];
        CfTsAny *previous = entry->value;
        if (value->lifetime.refs) value->lifetime.refs++;
        entry->value = value;
        if (previous && previous->lifetime.refs) __cf_ts_any_release(previous);
        return;
    }
    if (collection->length == collection->capacity) {
        size_t i;
        collection->entries = cf_ts_grow_buffer(collection->entries,
            &collection->capacity, sizeof(CfTsProperty));
        free(collection->lookup);
        collection->lookup = calloc(collection->capacity * 2, sizeof(size_t));
        if (!collection->lookup) abort();
        for (i = 0; i < collection->length; i++)
            *cf_ts_core_find_property(collection, collection->entries[i].key) = i + 1;
        slot = cf_ts_core_find_property(collection, key);
    }
    collection->entries[collection->length].key = key;
    if (key->refs) key->refs++;
    collection->entries[collection->length].value = value;
    if (value->lifetime.refs) value->lifetime.refs++;
    collection->entries[collection->length].flags = 0;
    collection->entries[collection->length].index = cf_ts_core_array_index(key);
    *slot = ++collection->length;
}

static void cf_ts_set_bool_slow(CfTsAny *object, double index, bool boolean) {
    CfTsAny *value = __cf_ts_any_from_bool(boolean);
    __cf_ts_set_index(object, index, value);
}

/* Append a fresh literal-keyed property without probing or hashing. The
 * value reference is transferred to the object; the key is an immortal
 * literal string. The lookup table stays unbuilt until a read or mutation. */
void __cf_ts_object_add_literal(CfTsAny *object, CfTsString *key, CfTsAny *value) {
    CfTsCollection *collection = object->as.collection;
    size_t length = collection->length;
    if (collection->lookup) collection->stale = true;
    if (length == collection->capacity)
        collection->entries = cf_ts_grow_buffer(collection->entries,
            &collection->capacity, sizeof(CfTsProperty));
    CfTsProperty *entry = &collection->entries[length];
    entry->key = key;
    entry->value = value;
    entry->flags = 0;
    entry->index = cf_ts_core_array_index(key);
    collection->length = length + 1;
}

void __cf_ts_set_bool_index(CfTsAny *object, double index, bool boolean) {
    if (object->tag == CF_TS_ARRAY && index >= 0 && index < 4294967295.0) {
        uint32_t i = (uint32_t)index;
        if ((double)i == index) {
            CfTsCollection *array = object->as.collection;
            if (i <= array->length) {
                if (((const TsAggregate *)object)->frozen) cf_ts_core_error("cannot modify frozen value");
                if (array->dense_kind == CF_TS_DENSE_BOOL ||
                    (!array->dense_kind && !array->length && !array->entries)) {
                    array->dense_kind = CF_TS_DENSE_BOOL;
                    if (i == array->length) {
                        cf_ts_collection_ensure_dense(array, i + 1, sizeof(unsigned char));
                        array->length = i + 1;
                    }
                    ((unsigned char *)array->dense_data)[i] = boolean ? 1 : 0;
                    return;
                }
                if (array->dense_kind) cf_ts_collection_materialize(array);
                CfTsAny *value = &cf_ts_core_boolean_boxes[boolean ? 1 : 0];
                value->lifetime.refs = 0;
                value->tag = CF_TS_BOOLEAN;
                value->as.boolean = boolean;
                if (i == array->length) {
                    __cf_ts_array_push(object, value);
                } else {
                    CfTsAny *old = array->entries[i].value;
                    array->entries[i].value = value;
                    if (old && old->lifetime.refs) __cf_ts_any_release(old);
                }
                return;
            }
            fprintf(stderr, "cfabric: TypeScript: expected a dense array index\n");
            exit(1);
        }
    }
    cf_ts_set_bool_slow(object, index, boolean);
}

static void cf_ts_set_number_slow(CfTsAny *object, double index, double number) {
    CfTsAny *value = __cf_ts_any_from_number(number);
    __cf_ts_set_index(object, index, value);
    if (value->lifetime.refs) __cf_ts_any_release(value);
}

void __cf_ts_set_number(CfTsAny *object, double index, double number) {
    if (object->tag == CF_TS_ARRAY && index >= 0 && index < 4294967295.0) {
        uint32_t i = (uint32_t)index;
        if ((double)i == index) {
            CfTsCollection *array = object->as.collection;
            if (i <= array->length) {
                if (((const TsAggregate *)object)->frozen) cf_ts_core_error("cannot modify frozen value");
                if (array->dense_kind == CF_TS_DENSE_NUMBER ||
                    (!array->dense_kind && !array->length && !array->entries)) {
                    array->dense_kind = CF_TS_DENSE_NUMBER;
                    if (i == array->length) {
                        cf_ts_collection_ensure_dense(array, i + 1, sizeof(double));
                        array->length = i + 1;
                    }
                    ((double *)array->dense_data)[i] = number;
                    return;
                }
                if (array->dense_kind) cf_ts_collection_materialize(array);
                if (i == array->length) {
                    CfTsAny *value = __cf_ts_any_from_number(number);
                    __cf_ts_array_push(object, value);
                    if (value->lifetime.refs) __cf_ts_any_release(value);
                } else {
                    CfTsAny *old = array->entries[i].value;
                    if (old->tag == CF_TS_NUMBER && old->lifetime.refs == 1) {
                        old->as.number = number;
                    } else {
                        CfTsAny *value = __cf_ts_any_from_number(number);
                        array->entries[i].value = value;
                        if (old->lifetime.refs) __cf_ts_any_release(old);
                    }
                }
                return;
            }
            fprintf(stderr, "cfabric: TypeScript: expected a dense array index\n");
            exit(1);
        }
    }
    cf_ts_set_number_slow(object, index, number);
}

/* JSON parser insertion consumes the fresh key and value references. The
 * new object stays without a lookup table until a property read arrives. */
void __cf_ts_json_object_put(CfTsAny *object, CfTsString *key, CfTsAny *value) {
    CfTsCollection *collection = object->as.collection;
    size_t length = collection->length;
    for (size_t i = 0; i < length; i++) {
        if (__cf_ts_string_equal(collection->entries[i].key, key)) {
            CfTsAny *old = collection->entries[i].value;
            collection->entries[i].value = value;
            if (old && old->lifetime.refs) __cf_ts_any_release(old);
            if (key->refs) __cf_ts_string_release(key);
            return;
        }
    }
    if (collection->lookup) collection->stale = true;
    if (length == collection->capacity)
        collection->entries = cf_ts_grow_buffer(collection->entries,
            &collection->capacity, sizeof(CfTsProperty));
    CfTsProperty *entry = &collection->entries[length];
    entry->key = key;
    entry->value = value;
    entry->flags = 0;
    entry->index = cf_ts_core_array_index(key);
    collection->length = length + 1;
}

void __cf_ts_json_array_push(CfTsAny *array, CfTsAny *value) {
    CfTsCollection *collection = array->as.collection;
    size_t length = collection->length;
    if (length == collection->capacity)
        collection->entries = cf_ts_grow_buffer(collection->entries,
            &collection->capacity, sizeof(CfTsProperty));
    CfTsProperty *entry = &collection->entries[length];
    entry->key = 0;
    entry->value = value;
    entry->flags = 0;
    entry->index = 0;
    collection->length = length + 1;
}

void __cf_ts_object_set(CfTsAny *object, CfTsString *key, CfTsAny *value) {
    if (object->tag == CF_TS_OBJECT && cf_ts_property_write(object, key, value)) return;
    cf_ts_object_put(object, key, value);
}

/* Numeric index writes keep the dense-array path free of a temporary string
 * key; non-array receivers and unusual indices fall back to property storage. */
void __cf_ts_set_index(CfTsAny *object, double index, CfTsAny *value) {
    if (object->tag == CF_TS_ARRAY && index >= 0 && index < 4294967295.0) {
        uint32_t i = (uint32_t)index;
        if ((double)i == index) {
            CfTsCollection *array = object->as.collection;
            if (i <= array->length) {
                cf_ts_check_writable(object);
                if (array->dense_kind) cf_ts_collection_materialize(array);
                if (i == array->length) __cf_ts_array_push(object, value);
                else {
                    CfTsAny *old = array->entries[i].value;
                    if (value->lifetime.refs) value->lifetime.refs++;
                    array->entries[i].value = value;
                    if (old && old->lifetime.refs) __cf_ts_any_release(old);
                }
                return;
            }
            fprintf(stderr, "cfabric: TypeScript: expected a dense array index\n");
            exit(1);
        }
    }
    char text[CF_TS_NUMBER_TEXT];
    size_t length = cf_ts_format_number(index, text);
    CfTsString *key = cf_ts_new_string(length);
    for (size_t i = 0; i < length; i++) key->text[i] = (unsigned char)text[i];
    __cf_ts_object_set(object, key, value);
    __cf_ts_string_release(key);
}

void __cf_ts_object_copy(CfTsAny *target, const CfTsAny *source) {
    cf_ts_core_expect_tag(target, CF_TS_OBJECT, "object");
    if (source->tag == CF_TS_ARRAY || source->tag == CF_TS_STRING || source->tag == CF_TS_BUFFER)
        cf_ts_core_error("expected a plain object for property spread");
    if (source->tag != CF_TS_OBJECT || source == target) return;
    const CfTsCollection *props = source->as.collection;
    for (size_t i = 0; i < props->length; i++) {
        const CfTsProperty *field = &props->entries[i];
        if (field->flags & CF_TS_HIDDEN) continue;
        CfTsAny *value = cf_ts_property_value(source, field);
        if (!value) return;
        __cf_ts_object_set(target, field->key, value);
        __cf_ts_any_release(value);
    }
}

void __cf_ts_array_extend(CfTsAny *target, const CfTsAny *source) {
    if (source->tag == CF_TS_OBJECT && cf_ts_spread_object(target, source)) return;
    if (source->tag == CF_TS_BUFFER) {
        const unsigned char *data = (const unsigned char *)(source + 1);
        for (size_t i = 0; i < source->as.byte_length; i++) {
            CfTsAny *byte = __cf_ts_any_from_number(data[i]);
            __cf_ts_array_push(target, byte);
            __cf_ts_any_release(byte);
        }
        return;
    }
    if (source->tag == CF_TS_STRING) {
        const CfTsString *s = source->as.string;
        for (size_t i = 0; i < s->length; i++) {
            bool pair = s->text[i] >= 0xd800 && s->text[i] <= 0xdbff && i+1 < s->length &&
                        s->text[i+1] >= 0xdc00 && s->text[i+1] <= 0xdfff;
            CfTsString *unit = cf_ts_new_string(pair ? 2 : 1);
            unit->text[0] = s->text[i];
            if (pair) unit->text[1] = s->text[++i];
            CfTsAny *value = cf_ts_box_owned_string(unit);
            __cf_ts_array_push(target, value);
            __cf_ts_any_release(value);
        }
        return;
    }
    cf_ts_core_expect_tag(source, CF_TS_ARRAY, "array");
    CfTsCollection *items = source->as.collection;
    size_t length = items->length;
    if (items->dense_kind) {
        CfTsCollection *dst = target->as.collection;
        if (!dst->dense_kind && !dst->length && !dst->entries && !((const TsAggregate *)target)->frozen) {
            size_t es = items->dense_kind == CF_TS_DENSE_NUMBER ? sizeof(double) : sizeof(unsigned char);
            dst->dense_kind = items->dense_kind;
            cf_ts_collection_ensure_dense(dst, length, es);
            if (length) memcpy(dst->dense_data, items->dense_data, length * es);
            dst->length = length;
            return;
        }
        cf_ts_collection_materialize(items);
    }
    for (size_t i = 0; i < length; i++) __cf_ts_array_push(target, items->entries[i].value);
}
