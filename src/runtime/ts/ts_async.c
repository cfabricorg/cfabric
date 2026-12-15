/* The native frontend executes blocking I/O. A promise executor may settle
 * immediately or from a queued microtask, and only its first result wins. */
static CfTsAny *cf_ts_resolve_result(CfTsAny *cell, CfTsAny *self, CfTsAny *args) {
    if (!cell->as.collection->length)
        cf_ts_push_owned(cell, __cf_ts_promise(cf_ts_argument(args, 0), false));
    return __cf_ts_any_empty(false);
}

static CfTsAny *cf_ts_reject_result(CfTsAny *cell, CfTsAny *self, CfTsAny *args) {
    if (!cell->as.collection->length)
        cf_ts_push_owned(cell, __cf_ts_promise(cf_ts_argument(args, 0), true));
    return __cf_ts_any_empty(false);
}

CfTsAny *__cf_ts_promise_new(CfTsAny *executor) {
    CfTsAny *cell = __cf_ts_any_array();
    CfTsAny *resolve = __cf_ts_closure(cf_ts_resolve_result, cell);
    CfTsAny *reject = __cf_ts_closure(cf_ts_reject_result, cell);
    __cf_ts_guard();
    CfTsAny *result = cf_ts_apply(executor, __cf_ts_any_empty(false), resolve, reject, 0, 0);
    if (__cf_ts_pending(true)) {
        CfTsAny *error = __cf_ts_catch();
        if (!cell->as.collection->length) cf_ts_push_owned(cell, __cf_ts_promise(error, true));
        __cf_ts_any_release(error);
    }
    if (result) __cf_ts_any_release(result);
    __cf_ts_any_release(resolve);
    __cf_ts_any_release(reject);
    if (!cell->as.collection->length) cf_ts_drain_jobs();
    CfTsAny *out = cell->as.collection->length ? __cf_ts_item(cell, 0) : 0;
    __cf_ts_any_release(cell);
    if (!out) return cf_ts_type_error("promise did not settle during native execution");
    return out;
}

CfTsAny *__cf_ts_promise_all(CfTsAny *iterable) {
    CfTsAny *list = __cf_ts_any_array();
    __cf_ts_array_extend(list, iterable);
    CfTsAny *out = __cf_ts_any_array();
    __cf_ts_guard();
    for (size_t i = 0; i < list->as.collection->length; i++) {
        CfTsAny *item = __cf_ts_await(cf_ts_at(list, i));
        if (!item) {
            __cf_ts_any_release(out);
            out = 0;
            break;
        }
        cf_ts_push_owned(out, item);
    }
    __cf_ts_any_release(list);
    return __cf_ts_finish_async(out);
}

CfTsAny *__cf_ts_promise_chain(CfTsAny *promise, CfTsString *op, CfTsAny *args) {
    if (promise->tag != CF_TS_PROMISE) return cf_ts_type_error("expected a promise");
    TsPromise *p = (TsPromise *)promise;
    bool caught = cf_ts_node_equal(op, "catch");
    bool cleanup = cf_ts_node_equal(op, "finally");
    CfTsAny *fn = cf_ts_argument(args, p->rejected && !caught && !cleanup ? 1 : 0);
    if ((caught && !p->rejected) || fn->tag != CF_TS_OBJECT || !((TsAggregate *)fn)->callback)
        return __cf_ts_promise(p->result, p->rejected);
    __cf_ts_guard();
    CfTsAny *out = cf_ts_apply(fn, __cf_ts_any_empty(false), cleanup ? 0 : p->result, 0, 0, 0);
    CfTsAny *result = __cf_ts_finish_async(out);
    if (!cleanup || ((TsPromise *)result)->rejected) return result;
    __cf_ts_any_release(result);
    return __cf_ts_promise(p->result, p->rejected);
}

static CfTsAny *cf_ts_async_call(CfTsAny *fn, CfTsAny *self, CfTsAny *args) {
    __cf_ts_guard();
    return __cf_ts_finish_async(__cf_ts_invoke(fn, self, args));
}

CfTsAny *__cf_ts_async_closure(CfTsAny *fn) {
    return __cf_ts_closure(cf_ts_async_call, fn);
}

/* Only modules compiled into this executable can be dynamically imported. */
static CfTsAny *cf_ts_modules;
void __cf_ts_publish_module(CfTsString *spec, CfTsAny *object) {
    if (!cf_ts_modules) cf_ts_modules = __cf_ts_any_object();
    cf_ts_object_put(cf_ts_modules, spec, object);
    if (spec->length && spec->text[0] == '/') {
        CfTsAny *url = __cf_ts_path_to_file_url(spec);
        cf_ts_object_put(cf_ts_modules, cf_ts_node_get(url, "href")->as.string, object);
        __cf_ts_any_release(url);
    }
}

CfTsAny *__cf_ts_import(CfTsAny *spec) {
    CfTsString *name = cf_ts_property_key(spec);
    CfTsProperty *field = cf_ts_modules ? cf_ts_own_field(cf_ts_modules, name) : 0;
    __cf_ts_string_release(name);
    if (field) return __cf_ts_promise(field->value, false);
    CfTsAny *error = __cf_ts_any_object();
    cf_ts_node_field(error, "code", cf_ts_box_owned_string(cf_ts_node_text("ERR_MODULE_NOT_FOUND")));
    cf_ts_node_field(error, "message", cf_ts_box_owned_string(cf_ts_node_text("module was not compiled into this executable")));
    return cf_ts_settled(error, true);
}
