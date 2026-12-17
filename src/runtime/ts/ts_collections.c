/* Entries stay in insertion order. Bucket chains use one-based indices, so
 * growing the entry vector cannot invalidate a chain or an iterator. */
typedef struct {
    CfTsAny *key, *value;
    size_t next;
} TsEntry;

struct TsTable {
    TsEntry *entries;
    size_t *buckets;
    size_t capacity, used, size, readers;
    bool weak, set;
    TsTable *next_weak;
    CfTsAny *owner; /* only iterators hold an owner */
    size_t cursor;
    int mode;
    TsCallback resume;
    bool running;
};

static TsTable *cf_ts_weak_tables;

static bool cf_ts_weak_key(const CfTsAny *key) {
    return key->tag == CF_TS_OBJECT || key->tag == CF_TS_ARRAY ||
           key->tag == CF_TS_BUFFER || key->tag == CF_TS_PROMISE;
}

static size_t cf_ts_key_hash(const CfTsAny *key) {
    uint64_t hash = key->tag;
    if (key->tag == CF_TS_STRING) {
        const CfTsString *s = key->as.string;
        for (size_t i = 0; i < s->length; i++) hash = (hash ^ s->text[i]) * 1099511628211ULL;
    } else if (key->tag == CF_TS_BIGINT) {
        const CfTsBigInt *b = (const CfTsBigInt *)key;
        for (size_t i = 0; i < b->length; i++) hash = (hash ^ b->words[i]) * 1099511628211ULL;
    } else if (key->tag == CF_TS_NUMBER) {
        union { double x; uint64_t bits; } n;
        n.x = key->as.number;
        if (n.x == n.x && n.x != 0) hash ^= n.bits;
    } else if (cf_ts_weak_key(key)) hash = (size_t)key;
    hash ^= hash >> 33;
    hash *= 0xff51afd7ed558ccdULL;
    return hash ^ (hash >> 33);
}

static bool cf_ts_same_key(CfTsAny *a, CfTsAny *b) {
    if (a == b) return true;
    if (a->tag == CF_TS_NUMBER && b->tag == CF_TS_NUMBER &&
        a->as.number != a->as.number && b->as.number != b->as.number) return true;
    return __cf_ts_any_equal(a, b);
}

bool __cf_ts_same_value(CfTsAny *a, CfTsAny *b) {
    if (a->tag == CF_TS_NUMBER && b->tag == CF_TS_NUMBER && a->as.number == 0 && b->as.number == 0)
        return 1.0 / a->as.number == 1.0 / b->as.number;
    return cf_ts_same_key(a, b);
}

static size_t *cf_ts_table_slot(TsTable *t, CfTsAny *key) {
    size_t *slot = &t->buckets[cf_ts_key_hash(key) & (t->capacity-1)];
    while (*slot) {
        TsEntry *entry = &t->entries[*slot-1];
        if (cf_ts_same_key(entry->key, key)) break;
        slot = &entry->next;
    }
    return slot;
}

/* Compact deleted entries only when no live iterator can see their positions. */
static void cf_ts_table_room(TsTable *t) {
    if (t->used < t->capacity) return;
    if (!t->readers && t->size < t->capacity / 2) {
        size_t used = 0;
        for (size_t i = 0; i < t->used; i++)
            if (t->entries[i].key) t->entries[used++] = t->entries[i];
        t->used = used;
    } else t->entries = cf_ts_grow_buffer(t->entries, &t->capacity, sizeof(TsEntry));
    free(t->buckets);
    t->buckets = calloc(t->capacity, sizeof(size_t));
    if (!t->buckets) abort();
    for (size_t i = 0; i < t->used; i++) {
        TsEntry *item = &t->entries[i];
        if (!item->key) continue;
        size_t bucket = cf_ts_key_hash(item->key) & (t->capacity-1);
        item->next = t->buckets[bucket];
        t->buckets[bucket] = i+1;
    }
}

static void cf_ts_entry_drop(TsTable *t, TsEntry *item, CfTsAny **pending) {
    CfTsAny *key = item->key, *value = item->value;
    item->key = 0;
    item->value = 0;
    t->size--;
    if (!t->weak) cf_ts_core_queue_release(pending, key);
    if (value && !(t->weak && value == key)) cf_ts_core_queue_release(pending, value);
}

/* No weak key takes a reference. Remove it before the allocator can reuse
 * its address, queuing the associated value on the iterative release list. */
static void cf_ts_table_release(CfTsAny **pending, CfTsAny *box) {
    if (cf_ts_weak_tables && cf_ts_weak_key(box)) {
        for (TsTable *w = cf_ts_weak_tables; w; w = w->next_weak) {
            if (!w->size) continue;
            size_t *slot = cf_ts_table_slot(w, box);
            if (*slot) {
                TsEntry *item = &w->entries[*slot-1];
                *slot = item->next;
                cf_ts_entry_drop(w, item, pending);
            }
        }
    }
    if (box->tag != CF_TS_OBJECT) return;
    TsTable *t = ((TsAggregate *)box)->table;
    if (!t) return;
    if (t->weak) {
        TsTable **link = &cf_ts_weak_tables;
        while (*link != t) link = &(*link)->next_weak;
        *link = t->next_weak;
    }
    if (t->owner) {
        if (t->owner->tag == CF_TS_OBJECT) ((TsAggregate *)t->owner)->table->readers--;
        cf_ts_core_queue_release(pending, t->owner);
    }
    for (size_t i = 0; i < t->used; i++)
        if (t->entries[i].key) cf_ts_entry_drop(t, &t->entries[i], pending);
    free(t->entries);
    free(t->buckets);
    free(t);
}

static void cf_ts_table_init(CfTsAny *box) {
    TsTable *t = calloc(1, sizeof(TsTable));
    if (!t) abort();
    ((TsAggregate *)box)->table = t;
}

static CfTsAny *cf_ts_table_box(void) {
    CfTsAny *box = __cf_ts_any_object();
    cf_ts_table_init(box);
    return box;
}

static TsTable *cf_ts_table(CfTsAny *box) {
    cf_ts_core_expect_tag(box, CF_TS_OBJECT, "Map or Set");
    TsTable *t = ((TsAggregate *)box)->table;
    if (!t || t->mode) cf_ts_core_error("expected a Map or Set");
    return t;
}

static CfTsAny *cf_ts_table_size(TsTable *t) {
    if (t->weak || t->mode) return __cf_ts_any_empty(false);
    return __cf_ts_any_from_number(t->size);
}

static bool cf_ts_table_put(TsTable *t, CfTsAny *key, CfTsAny *value) {
    if (t->weak && !cf_ts_weak_key(key)) return false;
    cf_ts_table_room(t);
    size_t *slot = cf_ts_table_slot(t, key);
    if (!*slot) {
        TsEntry *item = &t->entries[t->used];
        item->key = t->weak ? key : __cf_ts_any_retain(key);
        if (!t->weak && key->tag == CF_TS_NUMBER && key->as.number == 0) {
            __cf_ts_any_release(item->key);
            item->key = __cf_ts_any_from_number(0);
        }
        item->next = 0;
        item->value = 0;
        *slot = ++t->used;
        t->size++;
    }
    if (!t->set) {
        TsEntry *item = &t->entries[*slot-1];
        CfTsAny *old = item->value;
        item->value = t->weak && key == value ? value : __cf_ts_any_retain(value);
        if (old && !(t->weak && key == old)) __cf_ts_any_release(old);
    }
    return true;
}

static CfTsAny *cf_ts_entry_value(TsEntry *item, int mode) {
    CfTsAny *value = item->value ? item->value : item->key;
    if (mode == 1) return __cf_ts_any_retain(item->key);
    if (mode == 2) return __cf_ts_any_retain(value);
    CfTsAny *pair = __cf_ts_any_array();
    __cf_ts_array_push(pair, item->key);
    __cf_ts_array_push(pair, value);
    return pair;
}

/* A generator owns its suspended frame just as an array iterator owns
 * its array. An empty output frame means the callback returned or threw. */
CfTsAny *__cf_ts_generator(TsCallback resume, CfTsAny *frame) {
    CfTsAny *box = cf_ts_table_box();
    TsTable *it = ((TsAggregate *)box)->table;
    it->mode = 4;
    it->resume = resume;
    it->owner = __cf_ts_any_retain(frame);
    return box;
}

static CfTsAny *cf_ts_resume(TsTable *it, CfTsAny *input) {
    if (it->running) return cf_ts_type_error("generator is already running");
    CfTsAny *frame = __cf_ts_any_array();
    TsCallback resume = it->resume;
    it->running = true;
    CfTsAny *result = resume(it->owner, frame, input);
    it->running = false;
    __cf_ts_any_release(it->owner);
    if (result && frame->as.collection->length) it->owner = frame;
    else {
        __cf_ts_any_release(frame);
        it->owner = 0;
    }
    return result;
}

static CfTsAny *cf_ts_table_step(TsTable *it) {
    if (!it->owner) return 0;
    if (it->resume) {
        CfTsAny *input = __cf_ts_any_empty(false);
        CfTsAny *value = cf_ts_resume(it, input);
        __cf_ts_any_release(input);
        if (it->owner) return value;
        if (value) __cf_ts_any_release(value);
        return 0;
    }
    if (it->owner->tag == CF_TS_ARRAY) {
        if (it->cursor < it->owner->as.collection->length) {
            CfTsAny *value = cf_ts_at(it->owner, it->cursor);
            if (it->mode == 2) {
                it->cursor++;
                return __cf_ts_any_retain(value);
            }
            CfTsAny *index = __cf_ts_any_from_number(it->cursor++);
            if (it->mode == 1) return index;
            TsEntry pair = {index, value, 0};
            CfTsAny *out = cf_ts_entry_value(&pair, 3);
            __cf_ts_any_release(index);
            return out;
        }
        __cf_ts_any_release(it->owner);
        it->owner = 0;
        return 0;
    }
    TsTable *table = cf_ts_table(it->owner);
    while (it->cursor < table->used) {
        TsEntry *entry = &table->entries[it->cursor++];
        if (entry->key) return cf_ts_entry_value(entry, it->mode);
    }
    table->readers--;
    __cf_ts_any_release(it->owner);
    it->owner = 0;
    return 0;
}

static CfTsAny *cf_ts_iterator_method(const CfTsAny *source);

static CfTsAny *cf_ts_open_iterator(CfTsAny *source, CfTsAny *method) {
    CfTsAny *result = cf_ts_call_instance(source, method, 0, 0);
    __cf_ts_any_release(method);
    if (!result) return 0;
    TsTable *it = result->tag == CF_TS_OBJECT ? ((TsAggregate *)result)->table : 0;
    if (it && it->mode) return result;
    __cf_ts_any_release(result);
    return cf_ts_type_error("Symbol.iterator must return a native iterator");
}

static bool cf_ts_spread_object(CfTsAny *out, const CfTsAny *source) {
    TsTable *t = ((const TsAggregate *)source)->table;
    CfTsAny *iterator = 0;
    if (!t) {
        CfTsAny *method = cf_ts_iterator_method(source);
        if (!method) return false;
        iterator = cf_ts_open_iterator((CfTsAny *)source, method);
        if (!iterator) return true;
        t = ((TsAggregate *)iterator)->table;
    }
    if (t->weak) cf_ts_core_error("weak collections are not iterable");
    if (t->mode) {
        CfTsAny *next;
        while ((next = cf_ts_table_step(t))) {
            __cf_ts_array_push(out, next);
            __cf_ts_any_release(next);
        }
    } else {
        for (size_t i = 0; i < t->used; i++) {
            TsEntry *entry = &t->entries[i];
            if (!entry->key) continue;
            CfTsAny *value = cf_ts_entry_value(entry, t->set ? 2 : 3);
            __cf_ts_array_push(out, value);
            __cf_ts_any_release(value);
        }
    }
    if (iterator) __cf_ts_any_release(iterator);
    return true;
}

static CfTsAny *cf_ts_collection_protos[4];

static CfTsAny *cf_ts_collection_proto(int kind) {
    if (!cf_ts_collection_protos[kind]) cf_ts_collection_protos[kind] = __cf_ts_any_object();
    return __cf_ts_any_retain(cf_ts_collection_protos[kind]);
}

/* Keep the derived prototype and use its insertion method for iterable
 * arguments, as required by Map and Set construction. */
static CfTsAny *cf_ts_collection_build(CfTsAny *box, long long kind, CfTsAny *source) {
    cf_ts_table_init(box);
    TsTable *table = ((TsAggregate *)box)->table;
    table->set = (kind & 1) != 0;
    table->weak = (kind & 2) != 0;
    if (table->weak) {
        table->next_weak = cf_ts_weak_tables;
        cf_ts_weak_tables = table;
    }
    if (source->tag == CF_TS_NULL || source->tag == CF_TS_UNDEFINED) return box;
    if (source->tag != CF_TS_ARRAY && source->tag != CF_TS_STRING && source->tag != CF_TS_BUFFER &&
        (source->tag != CF_TS_OBJECT || !((TsAggregate *)source)->table || ((TsAggregate *)source)->table->weak)) {
        __cf_ts_any_release(box);
        return cf_ts_type_error("value is not iterable");
    }
    CfTsAny *list = __cf_ts_any_array();
    __cf_ts_array_extend(list, source);
    CfTsAny *insert = cf_ts_instance_method(box, table->set ? "add" : "set");
    if (insert) __cf_ts_any_retain(insert);
    for (size_t i = 0; i < list->as.collection->length; i++) {
        CfTsAny *item = cf_ts_at(list, i);
        bool valid;
        if (insert && (table->set || item->tag == CF_TS_ARRAY)) {
            CfTsAny *key = table->set ? __cf_ts_any_retain(item) : __cf_ts_item(item, 0);
            CfTsAny *value = table->set ? 0 : __cf_ts_item(item, 1);
            CfTsAny *result = cf_ts_apply(insert, box, key, value, 0, 0);
            __cf_ts_any_release(key);
            if (value) __cf_ts_any_release(value);
            if (!result) {
                __cf_ts_any_release(insert);
                __cf_ts_any_release(list);
                __cf_ts_any_release(box);
                return 0;
            }
            __cf_ts_any_release(result);
            continue;
        }
        if (table->set) valid = cf_ts_table_put(table, item, 0);
        else if (item->tag == CF_TS_ARRAY) {
            CfTsAny *key = __cf_ts_item(item, 0);
            CfTsAny *value = __cf_ts_item(item, 1);
            valid = cf_ts_table_put(table, key, value);
            __cf_ts_any_release(key);
            __cf_ts_any_release(value);
        } else valid = false;
        if (!valid) {
            if (insert) __cf_ts_any_release(insert);
            __cf_ts_any_release(list);
            __cf_ts_any_release(box);
            return cf_ts_type_error("invalid collection entry or weak key");
        }
    }
    if (insert) __cf_ts_any_release(insert);
    __cf_ts_any_release(list);
    return box;
}

CfTsAny *__cf_ts_collection(long long kind, CfTsAny *source) {
    CfTsAny *box = __cf_ts_any_object();
    ((TsAggregate *)box)->prototype = cf_ts_collection_proto(kind);
    return cf_ts_collection_build(box, kind, source);
}

void __cf_ts_collection_init(CfTsAny *self, long long kind, CfTsAny *args) {
    CfTsAny *source = __cf_ts_item(args, 0);
    CfTsAny *result = cf_ts_collection_build(__cf_ts_any_retain(self), kind, source);
    __cf_ts_any_release(source);
    if (result) __cf_ts_any_release(result);
}

static CfTsAny *cf_ts_iterator(CfTsAny *source, int mode) {
    TsTable *t = source->tag == CF_TS_OBJECT ? ((TsAggregate *)source)->table : 0;
    if (source->tag == CF_TS_STRING || source->tag == CF_TS_BUFFER) {
        CfTsAny *array = __cf_ts_any_array();
        __cf_ts_array_extend(array, source);
        CfTsAny *result = cf_ts_iterator(array, mode);
        __cf_ts_any_release(array);
        return result;
    }
    if (t && t->mode && !mode) return __cf_ts_any_retain(source);
    if (!mode && !t && source->tag == CF_TS_OBJECT) {
        CfTsAny *method = cf_ts_iterator_method(source);
        if (method) return cf_ts_open_iterator(source, method);
    }
    if (source->tag != CF_TS_ARRAY && (!t || t->weak || t->mode))
        return cf_ts_type_error("value is not iterable");
    CfTsAny *iterator = cf_ts_table_box();
    TsTable *it = ((TsAggregate *)iterator)->table;
    it->owner = __cf_ts_any_retain(source);
    it->mode = mode ? mode : (t && !t->set ? 3 : 2);
    if (t) t->readers++;
    return iterator;
}

CfTsAny *__cf_ts_iterator(CfTsAny *source) {
    return cf_ts_iterator(source, 0);
}

/* Null terminates the native loop. JavaScript undefined is a nonnull box. */
CfTsAny *__cf_ts_advance(CfTsAny *iterator) {
    return cf_ts_table_step(((TsAggregate *)iterator)->table);
}

/* Both next() and yield* observe the return value on the final step.
 * The owner is cleared on completion, including an exceptional return. */
CfTsAny *__cf_ts_iterator_next(CfTsAny *iterator, CfTsAny *input) {
    TsTable *it = ((TsAggregate *)iterator)->table;
    if (it->owner && it->resume) return cf_ts_resume(it, input);
    CfTsAny *next = cf_ts_table_step(it);
    return next ? next : __cf_ts_any_empty(false);
}

bool __cf_ts_iterator_done(CfTsAny *iterator) {
    return !((TsAggregate *)iterator)->table->owner;
}

CfTsAny *__cf_ts_collection_base(CfTsAny *self, const CfTsString *op, CfTsAny *key, CfTsAny *value) {
    if (self->tag == CF_TS_BUFFER && cf_ts_node_equal(op, "set")) {
        double offset = value->tag == CF_TS_UNDEFINED ? 0 : __cf_ts_number(value);
        if (!(offset >= 0 && offset <= self->as.byte_length)) return cf_ts_type_error("invalid byte offset");
        CfTsAny *bytes = __cf_ts_buffer_from(key);
        bool fits = bytes->as.byte_length <= self->as.byte_length-(size_t)offset;
        if (fits) memcpy((unsigned char *)(self+1) + (size_t)offset, bytes+1, bytes->as.byte_length);
        __cf_ts_any_release(bytes);
        if (!fits) return cf_ts_type_error("byte array does not fit");
        return __cf_ts_any_empty(false);
    }
    if (cf_ts_node_equal(op, "next")) {
        cf_ts_core_expect_tag(self, CF_TS_OBJECT, "iterator");
        TsTable *it = ((TsAggregate *)self)->table;
        if (!it || !it->mode) {
            CfTsAny *method = cf_ts_instance_method(self, "next");
            if (method) return cf_ts_call_instance(self, method, key, value);
            return cf_ts_type_error("expected an iterator");
        }
        CfTsAny *next = __cf_ts_iterator_next(self, key);
        if (!next) return 0;
        CfTsAny *out = __cf_ts_any_object();
        cf_ts_node_field(out, "value", next);
        cf_ts_node_field(out, "done", __cf_ts_any_from_bool(__cf_ts_iterator_done(self)));
        return out;
    }
    if (cf_ts_node_equal(op, "keys")) return cf_ts_iterator(self, 1);
    if (cf_ts_node_equal(op, "values")) return cf_ts_iterator(self, 2);
    if (cf_ts_node_equal(op, "entries")) return cf_ts_iterator(self, 3);
    TsTable *t = cf_ts_table(self);
    if (cf_ts_node_equal(op, "add") || cf_ts_node_equal(op, "set")) {
        if (cf_ts_node_equal(op, "add") != t->set) return cf_ts_type_error("invalid collection method");
        if (!cf_ts_table_put(t, key, value)) return cf_ts_type_error("weak keys must be objects");
        return __cf_ts_any_retain(self);
    }
    size_t *slot = t->size ? cf_ts_table_slot(t, key) : 0;
    TsEntry *item = slot && *slot ? &t->entries[*slot-1] : 0;
    if (cf_ts_node_equal(op, "has")) return __cf_ts_any_from_bool(item != 0);
    if (cf_ts_node_equal(op, "get")) {
        if (t->set) return cf_ts_type_error("expected a Map");
        return item ? __cf_ts_any_retain(item->value) : __cf_ts_any_empty(false);
    }
    if (cf_ts_node_equal(op, "delete")) {
        if (!item) return __cf_ts_any_from_bool(false);
        *slot = item->next;
        CfTsAny *old = item->value, *stored = item->key;
        item->key = 0;
        item->value = 0;
        t->size--;
        if (!t->weak) __cf_ts_any_release(stored);
        if (old && !(t->weak && key == old)) __cf_ts_any_release(old);
        return __cf_ts_any_from_bool(true);
    }
    if (t->weak) return cf_ts_type_error("weak collections are not iterable");
    if (cf_ts_node_equal(op, "clear")) {
        for (size_t i = 0; i < t->capacity; i++) t->buckets[i] = 0;
        for (size_t i = 0; i < t->used; i++) {
            TsEntry *entry = &t->entries[i];
            if (!entry->key) continue;
            __cf_ts_any_release(entry->key);
            if (entry->value) __cf_ts_any_release(entry->value);
            entry->key = 0;
        }
        t->size = 0;
        if (!t->readers) t->used = 0;
        return __cf_ts_any_empty(false);
    }
    return cf_ts_type_error("invalid collection method");
}

static CfTsProperty *cf_ts_own_field(const CfTsAny *object, const CfTsString *key);

CfTsAny *__cf_ts_collection_op(CfTsAny *self, const CfTsString *op, CfTsAny *key, CfTsAny *value) {
    if (self->tag == CF_TS_OBJECT) {
        TsAggregate *obj = (TsAggregate *)self;
        TsTable *t = obj->table;
        if (!t || obj->prototype != cf_ts_collection_protos[t->set + 2*t->weak]) {
            for (CfTsAny *p = self; p && p->tag == CF_TS_OBJECT; p = ((TsAggregate *)p)->prototype) {
                CfTsProperty *method = cf_ts_own_field(p, op);
                if (method) return cf_ts_call_instance(self, method->value, key, value);
            }
        }
    }
    return __cf_ts_collection_base(self, op, key, value);
}

static CfTsAny *cf_ts_table_each(CfTsAny *self, CfTsAny *fn, CfTsAny *receiver) {
    TsTable *t = cf_ts_table(self);
    if (t->weak) return cf_ts_type_error("weak collections are not iterable");
    t->readers++;
    for (size_t i = 0; i < t->used; i++) {
        TsEntry *item = &t->entries[i];
        if (!item->key) continue;
        CfTsAny *result = cf_ts_apply(fn, receiver, item->value ? item->value : item->key, item->key, self, 0);
        if (!result) { t->readers--; return 0; }
        __cf_ts_any_release(result);
    }
    t->readers--;
    return __cf_ts_any_empty(false);
}

/* Integer property names precede other strings, which keep insertion order. */
static int cf_ts_key_order(const void *left, const void *right) {
    const CfTsProperty *a = *(const CfTsProperty *const *)left;
    const CfTsProperty *b = *(const CfTsProperty *const *)right;
    if (a->index == b->index) return (a > b) - (a < b);
    return (a->index > b->index) - (a->index < b->index);
}

CfTsAny *__cf_ts_object_items(CfTsAny *source, long long mode) {
    if (source->tag == CF_TS_NULL || source->tag == CF_TS_UNDEFINED)
        return cf_ts_type_error("cannot enumerate null or undefined");
    CfTsAny *out = __cf_ts_any_array();
    bool hidden = mode == 4;
    if (hidden) mode = 1;
    const CfTsProperty **ordered = 0;
    CfTsAny *keys = 0;
    size_t count = 0;
    if (source->tag == CF_TS_OBJECT) {
        const CfTsCollection *props = source->as.collection;
        count = props->length;
        if (!count) return out;
        ordered = malloc(count * sizeof(*ordered));
        if (!ordered) abort();
        bool indexed = false;
        count = 0;
        for (size_t i = 0; i < props->length; i++) {
            if (!hidden && (props->entries[i].flags & CF_TS_HIDDEN)) continue;
            if (props->entries[i].index != 0xffffffffu) indexed = true;
            ordered[count++] = &props->entries[i];
        }
        if (indexed) qsort(ordered, count, sizeof(*ordered), cf_ts_key_order);
        /* Snapshot the keys before invoking a getter that may resize the object. */
        keys = mode == 1 ? out : __cf_ts_any_array();
        for (size_t i = 0; i < count; i++) {
            CfTsAny *key = __cf_ts_any_from_string(ordered[i]->key);
            __cf_ts_array_push(keys, key);
            __cf_ts_any_release(key);
        }
        free(ordered);
        if (mode == 1) return keys;
    } else if (source->tag == CF_TS_ARRAY) count = source->as.collection->length;
    else if (source->tag == CF_TS_STRING) count = source->as.string->length;
    else if (source->tag == CF_TS_BUFFER) count = source->as.byte_length;

    for (size_t i = 0; i < count; i++) {
        TsEntry item;
        if (keys) item.key = __cf_ts_item(keys, i);
        else {
            CfTsStringPart part;
            part.kind = CF_TS_PART_NUMBER;
            part.value.number = i;
            item.key = cf_ts_box_owned_string(__cf_ts_join_parts(&part, 1));
        }
        item.value = __cf_ts_any_get(source, item.key);
        if (!item.value) {
            __cf_ts_any_release(item.key);
            __cf_ts_any_release(out);
            if (keys) __cf_ts_any_release(keys);
            return 0;
        }
        CfTsAny *value = cf_ts_entry_value(&item, mode);
        __cf_ts_array_push(out, value);
        __cf_ts_any_release(value);
        __cf_ts_any_release(item.key);
        __cf_ts_any_release(item.value);
    }
    if (keys) __cf_ts_any_release(keys);
    return out;
}

CfTsAny *__cf_ts_from_entries(CfTsAny *source) {
    CfTsAny *it = __cf_ts_iterator(source);
    if (!it) return 0;
    CfTsAny *result = __cf_ts_any_object();
    CfTsAny *item;
    while ((item = __cf_ts_advance(it))) {
        if (item->tag != CF_TS_ARRAY && item->tag != CF_TS_OBJECT) {
            __cf_ts_any_release(item);
            __cf_ts_any_release(it);
            __cf_ts_any_release(result);
            return cf_ts_type_error("expected a key-value entry");
        }
        CfTsAny *zero = __cf_ts_any_from_number(0);
        CfTsAny *one = __cf_ts_any_from_number(1);
        CfTsAny *key = __cf_ts_any_get(item, zero);
        CfTsAny *value = __cf_ts_any_get(item, one);
        CfTsStringPart part;
        part.kind = CF_TS_PART_ANY;
        part.value.any = key;
        CfTsString *name = __cf_ts_join_parts(&part, 1);
        __cf_ts_object_set(result, name, value);
        __cf_ts_string_release(name);
        __cf_ts_any_release(key);
        __cf_ts_any_release(value);
        __cf_ts_any_release(zero);
        __cf_ts_any_release(one);
        __cf_ts_any_release(item);
    }
    __cf_ts_any_release(it);
    return result;
}

/* Gather enumerable keys from each prototype once, suppressing shadowed keys. */
CfTsAny *__cf_ts_for_keys(CfTsAny *source) {
    if (__cf_ts_nullish(source)) return __cf_ts_any_array();
    CfTsAny *keys = __cf_ts_object_items(source, 1);
    if (source->tag != CF_TS_OBJECT || !((TsAggregate *)source)->prototype) return keys;
    CfTsAny *seen = __cf_ts_collection(1, keys);
    TsTable *set = cf_ts_table(seen);
    while ((source = ((TsAggregate *)source)->prototype)) {
        CfTsAny *inherited = __cf_ts_object_items(source, 1);
        for (size_t i = 0; i < inherited->as.collection->length; i++) {
            CfTsAny *key = cf_ts_at(inherited, i);
            size_t before = set->size;
            cf_ts_table_put(set, key, 0);
            if (before != set->size) __cf_ts_array_push(keys, key);
        }
        __cf_ts_any_release(inherited);
    }
    __cf_ts_any_release(seen);
    return keys;
}
