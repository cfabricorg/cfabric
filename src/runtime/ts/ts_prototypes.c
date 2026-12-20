/* Explicit receiver calls share the ordinary native closure ABI. */
static size_t cf_ts_array_like_length(CfTsAny *source) {
    if (source->tag == CF_TS_ARRAY) return source->as.collection->length;
    if (source->tag == CF_TS_STRING) return source->as.string->length;
    if (source->tag == CF_TS_BUFFER) return source->as.byte_length;
    if (source->tag != CF_TS_OBJECT) return 0;
    CfTsAny *length = cf_ts_node_get(source, "length");
    if (!length || length->tag != CF_TS_NUMBER || !(length->as.number > 0)) return 0;
    if (length->as.number > 0xffffffffu) cf_ts_core_error("array-like object is too large");
    return length->as.number;
}

static CfTsAny *cf_ts_array_like(CfTsAny *source) {
    if (source->tag == CF_TS_ARRAY) return __cf_ts_any_retain(source);
    size_t n = cf_ts_array_like_length(source);
    CfTsAny *out = __cf_ts_any_array();
    for (size_t i = 0; i < n; i++) {
        CfTsAny *index = __cf_ts_any_from_number(i);
        CfTsAny *value = __cf_ts_any_get(source, index);
        __cf_ts_array_push(out, value);
        __cf_ts_any_release(index);
        __cf_ts_any_release(value);
    }
    return out;
}

/* Array.from also accepts indexed objects. Array spread still requires an
 * iterable, and copying an actual array must produce a fresh array. */
CfTsAny *__cf_ts_array_from(CfTsAny *source) {
    if (__cf_ts_nullish(source)) return cf_ts_type_error("missing Array.from source");
    CfTsAny *out = __cf_ts_any_array();
    if (source->tag == CF_TS_ARRAY || source->tag == CF_TS_STRING || source->tag == CF_TS_BUFFER) {
        __cf_ts_array_extend(out, source);
        return out;
    }
    if (source->tag == CF_TS_OBJECT && cf_ts_spread_object(out, source)) return out;
    __cf_ts_any_release(out);
    return cf_ts_array_like(source);
}

CfTsAny *__cf_ts_apply_arguments(CfTsAny *fn, CfTsAny *self, CfTsAny *source) {
    CfTsAny *args = cf_ts_array_like(source);
    CfTsAny *result = __cf_ts_invoke(fn, self, args);
    __cf_ts_any_release(args);
    return result;
}

static CfTsAny *cf_ts_array_method(CfTsAny *method, CfTsAny *self, CfTsAny *args) {
    if (__cf_ts_nullish(self)) return cf_ts_type_error("missing Array receiver");
    const CfTsString *op = method->as.string;
    CfTsAny *first = __cf_ts_item(args, 0);
    CfTsAny *second = __cf_ts_item(args, 1);
    CfTsAny *out;
    if (cf_ts_node_equal(op, "slice") || cf_ts_node_equal(op, "indexOf")) {
        CfTsAny *list = cf_ts_array_like(self);
        if (cf_ts_node_equal(op, "slice"))
            out = __cf_ts_any_slice(list, first->tag == CF_TS_UNDEFINED ? 0 : __cf_ts_number(first),
                                    second->tag == CF_TS_UNDEFINED ? list->as.collection->length : __cf_ts_number(second));
        else out = __cf_ts_any_from_number(__cf_ts_index_of(list, first, __cf_ts_number(second)));
        __cf_ts_any_release(list);
    } else if (cf_ts_node_equal(op, "sort") || cf_ts_node_equal(op, "toSorted")) {
        out = __cf_ts_sort(self, first, cf_ts_node_equal(op, "toSorted"));
    } else if (cf_ts_node_equal(op, "reduce") || cf_ts_node_equal(op, "reduceRight")) {
        int flags = (args->as.collection->length > 1) + 2 * cf_ts_node_equal(op, "reduceRight");
        out = __cf_ts_reduce(self, first, second, flags);
    } else out = __cf_ts_array_visit(self, first, second, op);
    __cf_ts_any_release(first);
    __cf_ts_any_release(second);
    return out;
}

static void cf_ts_builtin_method(CfTsAny *object, const char *name, TsCallback code) {
    CfTsAny *key = cf_ts_box_owned_string(cf_ts_node_text(name));
    CfTsAny *fn = __cf_ts_closure(code, key);
    cf_ts_node_field(object, name, fn);
    __cf_ts_any_release(key);
}

static CfTsAny *cf_ts_array_proto;

CfTsAny *__cf_ts_array_prototype(void) {
    if (!cf_ts_array_proto) {
        const char *names[] = {"map", "flatMap", "filter", "some", "every", "forEach", "find",
            "findIndex", "findLast", "findLastIndex", "reduce", "reduceRight", "sort", "toSorted", "slice", "indexOf"};
        cf_ts_array_proto = __cf_ts_any_array();
        CfTsAny *methods = __cf_ts_any_object();
        ((TsAggregate *)cf_ts_array_proto)->prototype = methods;
        for (size_t i = 0; i < sizeof(names)/sizeof(*names); i++)
            cf_ts_builtin_method(methods, names[i], cf_ts_array_method);
    }
    return __cf_ts_any_retain(cf_ts_array_proto);
}

static CfTsAny *cf_ts_object_method(CfTsAny *method, CfTsAny *self, CfTsAny *args) {
    CfTsAny *arg = __cf_ts_item(args, 0);
    if (!method) {
        if (__cf_ts_nullish(arg)) return __cf_ts_any_object();
        return arg;
    }
    if (cf_ts_node_equal(method->as.string, "freeze")) {
        __cf_ts_freeze(arg);
        return arg;
    }
    if (cf_ts_node_equal(method->as.string, "isFrozen")) {
        bool frozen = __cf_ts_is_frozen(arg);
        __cf_ts_any_release(arg);
        return __cf_ts_any_from_bool(frozen);
    }
    if (__cf_ts_nullish(self)) {
        __cf_ts_any_release(arg);
        return cf_ts_type_error("missing Object receiver");
    }
    CfTsStringPart part;
    part.kind = CF_TS_PART_ANY;
    part.value.any = arg;
    CfTsString *key = __cf_ts_join_parts(&part, 1);
    bool own = false;
    if (self->tag == CF_TS_OBJECT) {
        CfTsCollection *fields = self->as.collection;
        cf_ts_prepare_lookup(fields);
        own = fields->capacity && *cf_ts_core_find_property(fields, key);
    } else if (self->tag == CF_TS_ARRAY || self->tag == CF_TS_STRING || self->tag == CF_TS_BUFFER)
        own = cf_ts_node_equal(key, "length") || cf_ts_core_array_index(key) < cf_ts_array_like_length(self);
    __cf_ts_string_release(key);
    __cf_ts_any_release(arg);
    return __cf_ts_any_from_bool(own);
}

static CfTsAny *cf_ts_global_call(CfTsAny *name, CfTsAny *self, CfTsAny *args);
static CfTsAny *cf_ts_object_proto;
static CfTsAny *cf_ts_object_ctor;

CfTsAny *__cf_ts_object_prototype(void) {
    if (!cf_ts_object_proto) {
        cf_ts_object_proto = __cf_ts_any_object();
        cf_ts_builtin_method(cf_ts_object_proto, "hasOwnProperty", cf_ts_object_method);
        cf_ts_builtin_method(cf_ts_object_proto, "toString", cf_ts_global_call);
    }
    return __cf_ts_any_retain(cf_ts_object_proto);
}

CfTsAny *__cf_ts_object_constructor(void) {
    if (!cf_ts_object_ctor) {
        cf_ts_object_ctor = __cf_ts_closure(cf_ts_object_method, __cf_ts_any_empty(false));
        cf_ts_node_field(cf_ts_object_ctor, "prototype", __cf_ts_object_prototype());
        cf_ts_builtin_method(cf_ts_object_ctor, "freeze", cf_ts_object_method);
        cf_ts_builtin_method(cf_ts_object_ctor, "isFrozen", cf_ts_object_method);
    }
    return __cf_ts_any_retain(cf_ts_object_ctor);
}
