/* Each native callback has the same ABI: borrowed captures, this, arguments,
 * and an owned result. A null result propagates an exception. */
/* Function declarations have module lifetime and stable object identity.
 * Closures, including arrows without free variables, always carry an array. */
static CfTsAny *cf_ts_type_error(const char *message);
static CfTsAny *cf_ts_named_functions;

CfTsAny *__cf_ts_closure(TsCallback code, CfTsAny *captures) {
    if (captures->tag == CF_TS_UNDEFINED) {
        if (!cf_ts_named_functions) cf_ts_named_functions = __cf_ts_any_array();
        CfTsCollection *names = cf_ts_named_functions->as.collection;
        for (size_t i = 0; i < names->length; i++) {
            CfTsAny *fn = names->entries[i].value;
            if (((TsAggregate *)fn)->callback == code) return __cf_ts_any_retain(fn);
        }
    }
    CfTsAny *box = __cf_ts_any_object();
    TsAggregate *fn = (TsAggregate *)box;
    fn->callback = code;
    if (captures->tag != CF_TS_UNDEFINED) fn->events = __cf_ts_any_retain(captures);
    else __cf_ts_array_push(cf_ts_named_functions, box);
    return box;
}

static TsAggregate *cf_ts_callable(CfTsAny *box) {
    if (box->tag != CF_TS_OBJECT || !((TsAggregate *)box)->callback)
        cf_ts_core_error("expected a callback");
    return (TsAggregate *)box;
}

CfTsAny *__cf_ts_invoke(CfTsAny *box, CfTsAny *self, CfTsAny *args) {
    if (box->tag != CF_TS_OBJECT || !((TsAggregate *)box)->callback)
        return cf_ts_type_error("value is not callable");
    TsAggregate *fn = (TsAggregate *)box;
    TsCallback code = fn->callback;
    return code(fn->events, self, args);
}

/* A receiver read through an object property or Map can have lost its
 * static class. Look up overrides before applying a built-in operation. */
static CfTsAny *cf_ts_instance_method(CfTsAny *self, const char *name) {
    for (CfTsAny *obj = self; obj && obj->tag == CF_TS_OBJECT; obj = ((TsAggregate *)obj)->prototype) {
        CfTsAny *method = cf_ts_node_get(obj, name);
        if (method) return method;
    }
    return 0;
}

static CfTsAny *cf_ts_call_instance(CfTsAny *self, CfTsAny *method, CfTsAny *first, CfTsAny *second) {
    CfTsAny *args = __cf_ts_any_array();
    if (first && (first->tag != CF_TS_UNDEFINED || (second && second->tag != CF_TS_UNDEFINED)))
        __cf_ts_array_push(args, first);
    if (second && second->tag != CF_TS_UNDEFINED) __cf_ts_array_push(args, second);
    __cf_ts_any_retain(method);
    CfTsAny *result = __cf_ts_invoke(method, self, args);
    __cf_ts_any_release(method);
    __cf_ts_any_release(args);
    return result;
}

CfTsAny *__cf_ts_item(CfTsAny *array, double index) {
    size_t i = (size_t)index;
    if (i >= array->as.collection->length) return __cf_ts_any_empty(false);
    if (array->as.collection->dense_kind) cf_ts_collection_materialize(array->as.collection);
    return __cf_ts_any_retain(array->as.collection->entries[i].value);
}

void __cf_ts_write_cell(CfTsAny *cell, CfTsAny *value) {
    if (cell->as.collection->dense_kind) cf_ts_collection_materialize(cell->as.collection);
    CfTsProperty *field = cell->as.collection->entries;
    CfTsAny *old = field->value;
    field->value = __cf_ts_any_retain(value);
    __cf_ts_any_release(old);
}

static CfTsAny *cf_ts_apply(CfTsAny *fn, CfTsAny *self, CfTsAny *a, CfTsAny *b, CfTsAny *c, CfTsAny *d) {
    CfTsAny *args = __cf_ts_any_array();
    if (a) __cf_ts_array_push(args, a);
    if (b) __cf_ts_array_push(args, b);
    if (c) __cf_ts_array_push(args, c);
    if (d) __cf_ts_array_push(args, d);
    CfTsAny *result = __cf_ts_invoke(fn, self, args);
    __cf_ts_any_release(args);
    return result;
}

void __cf_ts_console_error(CfTsString *text) {
    size_t n;
    char *utf8 = cf_ts_encode_utf8(text, &n);
    fwrite(utf8, 1, n, stderr);
    fwrite("\n", 1, 1, stderr);
    free(utf8);
}
