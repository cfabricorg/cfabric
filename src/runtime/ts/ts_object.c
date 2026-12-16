/* Own-property updates and shallow copies for native TypeScript objects. */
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
    cf_ts_check_writable(object);
    if (object->tag == CF_TS_ARRAY) {
        CfTsCollection *array = object->as.collection;
        if (cf_ts_core_length_key(key)) {
            double length = __cf_ts_number(value);
            if (!(length >= 0 && length <= 4294967295.0) || (uint32_t)length != length)
                cf_ts_core_error("invalid array length");
            if (length > array->length) cf_ts_core_error("cannot grow a dense array by assigning length");
            while (array->length > (size_t)length)
                __cf_ts_any_release(array->entries[--array->length].value);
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
            array->entries[index].value = __cf_ts_any_retain(value);
            __cf_ts_any_release(old);
        }
        return;
    }
    cf_ts_core_expect_tag(object, CF_TS_OBJECT, "object");
    CfTsCollection *collection = object->as.collection;
    size_t *slot = collection->capacity ? cf_ts_core_find_property(collection, key) : 0;
    if (slot && *slot) {
        CfTsProperty *entry = &collection->entries[*slot - 1];
        CfTsAny *previous = entry->value;
        entry->value = __cf_ts_any_retain(value);
        __cf_ts_any_release(previous);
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
    collection->entries[collection->length].key = __cf_ts_string_retain(key);
    collection->entries[collection->length].value = __cf_ts_any_retain(value);
    collection->entries[collection->length].flags = 0;
    collection->entries[collection->length].index = cf_ts_core_array_index(key);
    *slot = ++collection->length;
}

void __cf_ts_object_set(CfTsAny *object, CfTsString *key, CfTsAny *value) {
    if (object->tag == CF_TS_OBJECT && cf_ts_property_write(object, key, value)) return;
    cf_ts_object_put(object, key, value);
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
    if (source->tag == CF_TS_OBJECT && ((const TsAggregate *)source)->table) {
        cf_ts_table_spread(target, ((const TsAggregate *)source)->table);
        return;
    }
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
    const CfTsCollection *items = source->as.collection;
    size_t length = items->length;
    for (size_t i = 0; i < length; i++) __cf_ts_array_push(target, items->entries[i].value);
}
