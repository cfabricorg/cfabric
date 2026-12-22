/* Data descriptors use the normal property slot. Accessors store their
 * getter/setter pair there and dispatch against the original receiver. */
static CfTsProperty *cf_ts_own_field(const CfTsAny *object, const CfTsString *key) {
    if (object->tag != CF_TS_OBJECT) return 0;
    CfTsCollection *fields = object->as.collection;
    cf_ts_prepare_lookup(fields);
    size_t i = fields->capacity ? *cf_ts_core_find_property(fields, key) : 0;
    return i ? fields->entries + i - 1 : 0;
}

static CfTsAny *cf_ts_property_value(const CfTsAny *receiver, const CfTsProperty *field) {
    if (!(field->flags & CF_TS_ACCESSOR)) return cf_ts_slot_own(field);
    CfTsAny *fn = cf_ts_node_get(field->slot.box, "get");
    if (!fn || fn->tag == CF_TS_UNDEFINED) return __cf_ts_any_empty(false);
    /* The caller may only borrow the receiver, and the getter can drop the last
     * reference to it. */
    CfTsAny *held = __cf_ts_any_retain((CfTsAny *)receiver);
    CfTsAny *value = cf_ts_apply(fn, held, 0, 0, 0, 0);
    __cf_ts_any_release(held);
    return value;
}

static bool cf_ts_property_write(CfTsAny *receiver, const CfTsString *key, CfTsAny *value) {
    for (CfTsAny *obj = receiver; obj; obj = ((TsAggregate *)obj)->prototype) {
        CfTsProperty *field = cf_ts_own_field(obj, key);
        if (!field) continue;
        if (field->flags & CF_TS_ACCESSOR) {
            CfTsAny *fn = cf_ts_node_get(field->slot.box, "set");
            if (!fn || fn->tag == CF_TS_UNDEFINED) cf_ts_core_error("property has no setter");
            CfTsAny *result = cf_ts_apply(fn, receiver, value, 0, 0, 0);
            if (result) __cf_ts_any_release(result);
            return true;
        }
        if (field->flags & CF_TS_READONLY) cf_ts_core_error("read-only property");
        break;
    }
    return false;
}

static bool cf_ts_desc_flag(CfTsAny *desc, const char *name) {
    CfTsAny *flag = cf_ts_node_get(desc, name);
    return flag && __cf_ts_any_truthy(flag);
}

static bool cf_ts_define_field(CfTsAny *obj, CfTsString *key, CfTsAny *desc) {
    if (obj->tag != CF_TS_OBJECT || desc->tag != CF_TS_OBJECT) return false;
    CfTsProperty *old = cf_ts_own_field(obj, key);
    if (old && (old->flags & CF_TS_FIXED)) return false;
    CfTsAny *get = cf_ts_node_get(desc, "get");
    CfTsAny *set = cf_ts_node_get(desc, "set");
    CfTsAny *value = cf_ts_node_get(desc, "value");
    int flags = 0;
    if (!cf_ts_desc_flag(desc, "enumerable")) flags |= CF_TS_HIDDEN;
    if (!cf_ts_desc_flag(desc, "configurable")) flags |= CF_TS_FIXED;
    if (get || set) {
        if (value || cf_ts_node_get(desc, "writable")) return false;
        flags |= CF_TS_ACCESSOR;
        ((TsAggregate *)obj)->collection.accessors = true;
        obj->plain = 0;
        value = __cf_ts_any_object();
        if (get) cf_ts_node_field(value, "get", __cf_ts_any_retain(get));
        if (set) cf_ts_node_field(value, "set", __cf_ts_any_retain(set));
    } else {
        if (!cf_ts_desc_flag(desc, "writable")) flags |= CF_TS_READONLY;
        if (!value) value = __cf_ts_any_empty(false);
    }
    cf_ts_object_put(obj, key, value);
    cf_ts_own_field(obj, key)->flags = flags;
    if (flags & CF_TS_ACCESSOR) __cf_ts_any_release(value);
    return true;
}

static CfTsString *cf_ts_property_key(CfTsAny *key) {
    CfTsStringPart part;
    part.kind = CF_TS_PART_ANY;
    part.value.any = key;
    return __cf_ts_join_parts(&part, 1);
}

CfTsAny *__cf_ts_define(CfTsAny *obj, CfTsAny *key, CfTsAny *desc) {
    CfTsString *name = cf_ts_property_key(key);
    bool ok = cf_ts_define_field(obj, name, desc);
    __cf_ts_string_release(name);
    if (!ok) return cf_ts_type_error("invalid property descriptor");
    return __cf_ts_any_retain(obj);
}

CfTsAny *__cf_ts_define_many(CfTsAny *obj, CfTsAny *descs) {
    if (descs->tag != CF_TS_OBJECT || obj->tag != CF_TS_OBJECT) return cf_ts_type_error("expected an object");
    CfTsCollection *props = descs->as.collection;
    for (size_t i = 0; i < props->length; i++) {
        CfTsProperty *field = &props->entries[i];
        if (!(field->flags & CF_TS_HIDDEN) && !cf_ts_define_field(obj, field->key, cf_ts_slot_box(field)))
            return cf_ts_type_error("invalid property descriptor");
    }
    return __cf_ts_any_retain(obj);
}

CfTsAny *__cf_ts_create(CfTsAny *prototype, CfTsAny *descs) {
    if (prototype->tag != CF_TS_OBJECT && prototype->tag != CF_TS_NULL)
        return cf_ts_type_error("expected an object or null prototype");
    CfTsAny *obj = __cf_ts_object_create(prototype);
    if (descs->tag == CF_TS_UNDEFINED) return obj;
    CfTsAny *result = __cf_ts_define_many(obj, descs);
    __cf_ts_any_release(obj);
    return result;
}

CfTsAny *__cf_ts_descriptor(CfTsAny *obj, CfTsAny *key) {
    CfTsString *name = cf_ts_property_key(key);
    CfTsProperty *field = cf_ts_own_field(obj, name);
    __cf_ts_string_release(name);
    if (!field) return __cf_ts_any_empty(false);
    CfTsAny *out = __cf_ts_any_object();
    if (field->flags & CF_TS_ACCESSOR) __cf_ts_object_copy(out, field->slot.box);
    else {
        cf_ts_node_field(out, "value", cf_ts_slot_own(field));
        cf_ts_node_field(out, "writable", __cf_ts_any_from_bool(!(field->flags & CF_TS_READONLY)));
    }
    cf_ts_node_field(out, "enumerable", __cf_ts_any_from_bool(!(field->flags & CF_TS_HIDDEN)));
    cf_ts_node_field(out, "configurable", __cf_ts_any_from_bool(!(field->flags & CF_TS_FIXED)));
    return out;
}

CfTsAny *__cf_ts_prototype_of(CfTsAny *obj) {
    if (__cf_ts_nullish(obj)) return cf_ts_type_error("expected an object");
    if (obj->tag != CF_TS_OBJECT && obj->tag != CF_TS_ARRAY) return __cf_ts_any_empty(true);
    CfTsAny *proto = ((TsAggregate *)obj)->prototype;
    return proto ? __cf_ts_any_retain(proto) : __cf_ts_any_empty(true);
}

static void cf_ts_hidden_field(CfTsAny *obj, const char *text, CfTsAny *value) {
    CfTsString *key = cf_ts_node_text(text);
    cf_ts_object_put(obj, key, value);
    cf_ts_own_field(obj, key)->flags = CF_TS_HIDDEN;
    __cf_ts_string_release(key);
    __cf_ts_any_release(value);
}

void __cf_ts_error_init(CfTsAny *out, CfTsString *name, CfTsAny *args) {
    ((TsAggregate *)out)->collection.error = true;
    cf_ts_hidden_field(out, "name", __cf_ts_any_from_string(name));
    CfTsAny *message = __cf_ts_item(args, 0);
    if (message->tag != CF_TS_UNDEFINED)
        cf_ts_hidden_field(out, "message", cf_ts_box_owned_string(cf_ts_property_key(message)));
    __cf_ts_any_release(message);
}

static CfTsAny *cf_ts_error_ctor(CfTsAny *kind, CfTsAny *self, CfTsAny *args) {
    CfTsAny *out = __cf_ts_error_object(kind->as.string);
    __cf_ts_error_init(out, kind->as.string, args);
    return out;
}

static CfTsAny *cf_ts_errors;
CfTsAny *__cf_ts_error_constructor(CfTsString *name) {
    if (!cf_ts_errors) cf_ts_errors = __cf_ts_any_object();
    CfTsProperty *field = cf_ts_own_field(cf_ts_errors, name);
    if (field) return cf_ts_slot_own(field);
    CfTsAny *kind = __cf_ts_any_from_string(name);
    CfTsAny *ctor = __cf_ts_closure(cf_ts_error_ctor, kind);
    CfTsAny *proto = __cf_ts_any_object();
    if (!cf_ts_node_equal(name, "Error")) {
        CfTsString *base = cf_ts_node_text("Error");
        CfTsAny *parent = __cf_ts_error_constructor(base);
        ((TsAggregate *)proto)->prototype = __cf_ts_any_retain(cf_ts_node_get(parent, "prototype"));
        __cf_ts_any_release(parent);
        __cf_ts_string_release(base);
    }
    cf_ts_hidden_field(proto, "name", kind);
    cf_ts_hidden_field(proto, "message", cf_ts_box_owned_string(cf_ts_node_text("")));
    cf_ts_hidden_field(ctor, "prototype", proto);
    cf_ts_object_put(cf_ts_errors, name, ctor);
    return ctor;
}

CfTsAny *__cf_ts_named_function(CfTsAny *fn, CfTsString *name) {
    if (!cf_ts_node_get(fn, "name")) {
        cf_ts_hidden_field(fn, "name", __cf_ts_any_from_string(name));
        cf_ts_hidden_field(fn, "prototype", __cf_ts_any_object());
    }
    return __cf_ts_any_retain(fn);
}

CfTsAny *__cf_ts_construct(CfTsAny *fn, CfTsAny *args) {
    if (fn->tag != CF_TS_OBJECT || !((TsAggregate *)fn)->callback)
        return cf_ts_type_error("expected a constructor");
    CfTsAny *proto = cf_ts_node_get(fn, "prototype");
    CfTsAny *self = proto && proto->tag == CF_TS_OBJECT ? __cf_ts_object_create(proto) : __cf_ts_any_object();
    CfTsAny *result = __cf_ts_invoke(fn, self, args);
    if (!result || cf_ts_weak_key(result)) {
        __cf_ts_any_release(self);
        return result;
    }
    __cf_ts_any_release(result);
    return self;
}

bool __cf_ts_instanceof(CfTsAny *object, CfTsAny *fn) {
    if (fn->tag != CF_TS_OBJECT || !((TsAggregate *)fn)->callback) {
        cf_ts_type_error("expected a constructor");
        return false;
    }
    if (((TsAggregate *)fn)->callback == cf_ts_global_call) {
        CfTsAny *name = ((TsAggregate *)fn)->events;
        if (cf_ts_node_equal(name->as.string, "Uint8Array")) return object->tag == CF_TS_BUFFER;
        if (cf_ts_node_equal(name->as.string, "Array")) return object->tag == CF_TS_ARRAY;
        if (cf_ts_node_equal(name->as.string, "Function"))
            return object->tag == CF_TS_OBJECT && ((TsAggregate *)object)->callback != 0;
    }
    CfTsAny *proto = cf_ts_node_get(fn, "prototype");
    while (object && (object->tag == CF_TS_OBJECT || object->tag == CF_TS_ARRAY)) {
        object = ((TsAggregate *)object)->prototype;
        if (object && object == proto) return true;
    }
    return false;
}

bool __cf_ts_in(CfTsAny *key, CfTsAny *obj) {
    if (!cf_ts_weak_key(obj)) {
        cf_ts_type_error("right operand of in must be an object");
        return false;
    }
    CfTsString *name = cf_ts_property_key(key);
    bool found = false;
    if (obj->tag == CF_TS_ARRAY || obj->tag == CF_TS_BUFFER)
        found = cf_ts_node_equal(name, "length") || cf_ts_core_array_index(name) < cf_ts_array_like_length(obj);
    while (obj && obj->tag == CF_TS_OBJECT) {
        if (cf_ts_own_field(obj, name)) { found = true; break; }
        obj = ((TsAggregate *)obj)->prototype;
    }
    __cf_ts_string_release(name);
    return found;
}

bool __cf_ts_delete(CfTsAny *obj, CfTsAny *key) {
    if (__cf_ts_nullish(obj)) {
        cf_ts_type_error("cannot delete property of null or undefined");
        return false;
    }
    if (obj->tag != CF_TS_ARRAY && obj->tag != CF_TS_OBJECT) return true;
    CfTsString *name = cf_ts_property_key(key);
    CfTsCollection *fields = obj->as.collection;
    CfTsProperty *field = cf_ts_own_field(obj, name);
    uint32_t index = cf_ts_core_array_index(name);
    __cf_ts_string_release(name);
    if (obj->tag == CF_TS_ARRAY && index < fields->length) {
        if (((TsAggregate *)obj)->collection.frozen) return false;
        cf_ts_slot_set(&fields->entries[index], __cf_ts_any_empty(false));
    }
    if (!field) return true;
    if ((field->flags & CF_TS_FIXED) || ((TsAggregate *)obj)->collection.frozen) return false;
    __cf_ts_string_release(field->key);
    CfTsProperty old = *field;
    fields->length--;
    cf_ts_count_plain(obj);
    for (; field < fields->entries + fields->length; field++) *field = field[1];
    for (size_t i = 0; i < fields->capacity * 2; i++) fields->lookup[i] = 0;
    for (size_t i = 0; i < fields->length; i++)
        *cf_ts_core_find_property(fields, fields->entries[i].key) = i + 1;
    cf_ts_slot_drop(&old);
    return true;
}

bool __cf_ts_loose_equal(CfTsAny *a, CfTsAny *b) {
    if (a->tag == b->tag) return __cf_ts_any_equal(a, b);
    if (__cf_ts_nullish(a) || __cf_ts_nullish(b)) return __cf_ts_nullish(a) && __cf_ts_nullish(b);
    if (cf_ts_weak_key(a) || cf_ts_weak_key(b)) return false;
    if ((a->tag == CF_TS_BIGINT && b->tag == CF_TS_NUMBER) ||
        (b->tag == CF_TS_BIGINT && a->tag == CF_TS_NUMBER))
        return __cf_ts_numeric_compare(a, b) == 0;
    return __cf_ts_number(a) == __cf_ts_number(b);
}

/* Low two bits are the member kind. Object literal members are enumerable. */
void __cf_ts_install_member(CfTsAny *target, CfTsString *key, CfTsAny *fn, long long mode) {
    int flags = mode & 4 ? 0 : CF_TS_HIDDEN;
    if ((mode & 3) == 0) cf_ts_object_put(target, key, fn);
    else {
        CfTsProperty *field = cf_ts_own_field(target, key);
        if (!field || !(field->flags & CF_TS_ACCESSOR)) {
            CfTsAny *pair = __cf_ts_any_object();
            cf_ts_object_put(target, key, pair);
            __cf_ts_any_release(pair);
            field = cf_ts_own_field(target, key);
        }
        cf_ts_node_field(field->slot.box, (mode & 3) == 1 ? "get" : "set", __cf_ts_any_retain(fn));
        flags |= CF_TS_ACCESSOR;
        ((TsAggregate *)target)->collection.accessors = true;
        target->plain = 0;
    }
    cf_ts_own_field(target, key)->flags = flags;
}
