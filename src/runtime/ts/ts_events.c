/* Each emitter owns an ordered array of registration records. A dispatch
 * snapshots the records so nested emits can safely edit the live list. */
static CfTsAny *cf_ts_at(CfTsAny *list, size_t i) {
    if (list->as.collection->dense_kind) cf_ts_collection_materialize(list->as.collection);
    return cf_ts_slot_box(list->as.collection, &list->as.collection->entries[i]);
}

void __cf_ts_events_init(CfTsAny *self) {
    TsAggregate *emitter = (TsAggregate *)self;
    if (!emitter->events) emitter->events = __cf_ts_any_array();
}

static CfTsAny *cf_ts_events(CfTsAny *self) {
    cf_ts_core_expect_tag(self, CF_TS_OBJECT, "EventEmitter");
    TsAggregate *emitter = (TsAggregate *)self;
    if (!emitter->events || emitter->callback || emitter->collection.regexp) cf_ts_core_error("expected EventEmitter");
    return emitter->events;
}

static void cf_ts_event_remove(CfTsAny *list, size_t index) {
    CfTsCollection *items = list->as.collection;
    CfTsProperty old = items->entries[index];
    items->length--;
    for (size_t i = index; i < items->length; i++) items->entries[i] = items->entries[i+1];
    cf_ts_slot_drop(&old);
}

CfTsAny *__cf_ts_listen(CfTsAny *self, CfTsAny *name, CfTsAny *fn, long long mode) {
    CfTsAny *list = cf_ts_events(self);
    cf_ts_callable(fn);
    cf_ts_core_expect_tag(name, CF_TS_STRING, "event name");
    if (list->tag == CF_TS_OBJECT) {
        /* Buffered child processes already have their output at registration. */
        CfTsAny *data = __cf_ts_child_event(self, name);
        if (data->tag != CF_TS_UNDEFINED) {
            CfTsAny *result = cf_ts_apply(fn, self, data, 0, 0, 0);
            __cf_ts_any_release(data);
            if (!result) return 0;
            __cf_ts_any_release(result);
        }
        return __cf_ts_any_retain(self);
    }
    CfTsAny *record = __cf_ts_any_array();
    __cf_ts_array_push(record, name);
    __cf_ts_array_push(record, fn);
    if (mode & 1) __cf_ts_array_push(record, __cf_ts_any_from_bool(false));
    __cf_ts_array_push(list, record);
    if (mode & 2) {
        CfTsCollection *items = list->as.collection;
        CfTsProperty last = items->entries[items->length-1];
        for (size_t i = items->length-1; i; i--) items->entries[i] = items->entries[i-1];
        items->entries[0] = last;
    }
    __cf_ts_any_release(record);
    return __cf_ts_any_retain(self);
}

CfTsAny *__cf_ts_unlisten(CfTsAny *self, CfTsAny *name, CfTsAny *fn) {
    CfTsAny *list = cf_ts_events(self);
    cf_ts_core_expect_tag(list, CF_TS_ARRAY, "EventEmitter");
    for (size_t i = list->as.collection->length; i; i--) {
        CfTsAny *record = cf_ts_at(list, i-1);
        if (name->tag != CF_TS_UNDEFINED && !__cf_ts_any_equal(cf_ts_at(record, 0), name)) continue;
        if (fn->tag != CF_TS_UNDEFINED && cf_ts_at(record, 1) != fn) continue;
        cf_ts_event_remove(list, i-1);
        if (fn->tag != CF_TS_UNDEFINED) break;
    }
    return __cf_ts_any_retain(self);
}

CfTsAny *__cf_ts_listeners(CfTsAny *self, CfTsAny *name, CfTsAny *fn, long long mode) {
    CfTsAny *list = cf_ts_events(self);
    cf_ts_core_expect_tag(list, CF_TS_ARRAY, "EventEmitter");
    CfTsAny *out = __cf_ts_any_array();
    for (size_t i = 0; i < list->as.collection->length; i++) {
        CfTsAny *record = cf_ts_at(list, i);
        CfTsAny *event = cf_ts_at(record, 0);
        if (mode == 2) {
            size_t j = 0;
            while (j < out->as.collection->length && !__cf_ts_any_equal(cf_ts_at(out, j), event)) j++;
            if (j == out->as.collection->length) __cf_ts_array_push(out, event);
        } else if (__cf_ts_any_equal(name, event) &&
                   (fn->tag == CF_TS_UNDEFINED || cf_ts_at(record, 1) == fn))
            __cf_ts_array_push(out, mode == 0 ? record : cf_ts_at(record, 1));
    }
    return out;
}

bool __cf_ts_emit(CfTsAny *self, CfTsAny *name, CfTsAny *args) {
    cf_ts_core_expect_tag(name, CF_TS_STRING, "event name");
    CfTsAny *snapshot = __cf_ts_listeners(self, name, __cf_ts_any_empty(false), 0);
    size_t count = snapshot->as.collection->length;
    if (!count && cf_ts_node_equal(name->as.string, "error")) {
        __cf_ts_any_release(snapshot);
        CfTsAny *error = args->as.collection->length ? __cf_ts_any_retain(cf_ts_at(args, 0)) :
            cf_ts_box_owned_string(cf_ts_node_text("Unhandled error event"));
        __cf_ts_raise(error, false);
        return false;
    }
    for (size_t i = 0; i < count; i++) {
        CfTsAny *record = cf_ts_at(snapshot, i);
        if (record->as.collection->length == 3) {
            if (cf_ts_at(record, 2)->as.boolean) continue;
            cf_ts_slot_set(record->as.collection, &record->as.collection->entries[2], __cf_ts_any_from_bool(true));
            CfTsAny *live = cf_ts_events(self);
            for (size_t j = 0; j < live->as.collection->length; j++) {
                if (cf_ts_at(live, j) == record) { cf_ts_event_remove(live, j); break; }
            }
        }
        CfTsAny *result = __cf_ts_invoke(cf_ts_at(record, 1), self, args);
        if (!result) break;
        __cf_ts_any_release(result);
    }
    __cf_ts_any_release(snapshot);
    return count != 0;
}

/* The two listeners share a promise, without a back-reference to the
 * emitter. Whichever fires first removes the other registration. */
static void cf_ts_drain_jobs(void);
static CfTsAny *cf_ts_argument(CfTsAny *args, size_t i);

static CfTsAny *cf_ts_complete_event(CfTsAny *promise, CfTsAny *self, CfTsAny *value, bool rejected) {
    TsPromise *p = (TsPromise *)promise;
    if (!p->pump) return __cf_ts_any_empty(false);
    p->pump = 0;
    p->rejected = rejected;
    __cf_ts_any_release(p->result);
    p->result = __cf_ts_any_retain(value);
    CfTsAny *list = cf_ts_events(self);
    for (size_t i = list->as.collection->length; i; i--) {
        CfTsAny *fn = cf_ts_at(cf_ts_at(list, i-1), 1);
        if (((TsAggregate *)fn)->events == promise) cf_ts_event_remove(list, i-1);
    }
    return __cf_ts_any_empty(false);
}

static CfTsAny *cf_ts_event_success(CfTsAny *promise, CfTsAny *self, CfTsAny *args) {
    return cf_ts_complete_event(promise, self, args, false);
}

static CfTsAny *cf_ts_event_failure(CfTsAny *promise, CfTsAny *self, CfTsAny *args) {
    return cf_ts_complete_event(promise, self, cf_ts_argument(args, 0), true);
}

static CfTsAny *cf_ts_event_once(CfTsAny *method, CfTsAny *self, CfTsAny *args) {
    CfTsAny *emitter = cf_ts_argument(args, 0), *name = cf_ts_argument(args, 1);
    if (emitter->tag != CF_TS_OBJECT || !((TsAggregate *)emitter)->events ||
        ((TsAggregate *)emitter)->events->tag != CF_TS_ARRAY || ((TsAggregate *)emitter)->callback ||
        name->tag != CF_TS_STRING) return cf_ts_type_error("expected EventEmitter and event name");
    /* An event can arrive before await or from a queued job. No background
     * event loop exists, so report an unsettled wait if jobs run out. */
    CfTsAny *error = cf_ts_native_error("Error", "event did not fire during native execution");
    CfTsAny *promise = __cf_ts_promise(error, true);
    __cf_ts_any_release(error);
    ((TsPromise *)promise)->pump = cf_ts_drain_jobs;
    CfTsAny *fn = __cf_ts_closure(cf_ts_event_success, promise);
    __cf_ts_any_release(__cf_ts_listen(emitter, name, fn, 1));
    __cf_ts_any_release(fn);
    if (!cf_ts_node_equal(name->as.string, "error")) {
        CfTsAny *key = cf_ts_box_owned_string(cf_ts_node_text("error"));
        fn = __cf_ts_closure(cf_ts_event_failure, promise);
        __cf_ts_any_release(__cf_ts_listen(emitter, key, fn, 1));
        __cf_ts_any_release(fn);
        __cf_ts_any_release(key);
    }
    return promise;
}
