/* Each emitter owns an ordered array of registration records. A dispatch
 * snapshots the records so nested emits can safely edit the live list. */
static CfTsAny *cf_ts_at(CfTsAny *list, size_t i) {
    return list->as.collection->entries[i].value;
}

void __cf_ts_events_init(CfTsAny *self) {
    TsAggregate *emitter = (TsAggregate *)self;
    if (!emitter->events) emitter->events = __cf_ts_any_array();
}

static CfTsAny *cf_ts_events(CfTsAny *self) {
    cf_ts_core_expect_tag(self, CF_TS_OBJECT, "EventEmitter");
    TsAggregate *emitter = (TsAggregate *)self;
    if (!emitter->events || emitter->callback) cf_ts_core_error("expected EventEmitter");
    return emitter->events;
}

static void cf_ts_event_remove(CfTsAny *list, size_t index) {
    CfTsCollection *items = list->as.collection;
    CfTsAny *old = items->entries[index].value;
    items->length--;
    for (size_t i = index; i < items->length; i++) items->entries[i] = items->entries[i+1];
    __cf_ts_any_release(old);
}

static bool cf_ts_same_listener(CfTsAny *a, CfTsAny *b) {
    if (a == b) return true;
    TsAggregate *left = cf_ts_callable(a), *right = cf_ts_callable(b);
    return !left->events && !right->events && left->callback == right->callback;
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
        if (fn->tag != CF_TS_UNDEFINED && !cf_ts_same_listener(cf_ts_at(record, 1), fn)) continue;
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
                   (fn->tag == CF_TS_UNDEFINED || cf_ts_same_listener(cf_ts_at(record, 1), fn)))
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
            record->as.collection->entries[2].value = __cf_ts_any_from_bool(true);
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
