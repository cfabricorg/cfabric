#!/usr/bin/env python3
"""Generate the TypeScript runtime CORE prelude: src/ir/ts_core_prelude.inc.

A CORE unit is compiled without headers, so every type it shares with the
linked runtime has to be text in the unit. Hand-copying that text drifts
silently: one field added to `CfTsAny` shifts every offset the unit uses, and
nothing fails to compile. So the layouts are derived from the headers
themselves, and the result is committed:

  - the build needs no generated step beyond what it already has, so every
    build system (Makefile, meson, build_x64) sees the same bytes;
  - `tests/rt/test_rt_caps.py` regenerates this file and fails with instructions
    when the headers have moved on without it.

The glue below the layouts is not from a header -- it is the part of the runtime
the unit needs and the archive hides in `.c`: the allocator prototype, the
typed-boundary helper, and the aggregate allocation that keeps a boxed
collection and its header together. (The two immortal singletons live in the
capability sources that use them, so reduced CORE units do not carry unused
BSS.)

Usage: python3 tools/gen_ts_core_prelude.py > src/ir/ts_core_prelude.inc
"""
import pathlib
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
HEADERS = [
    ROOT / "src/frontend/ts/ts_runtime.h",
    ROOT / "src/frontend/ts/ts_value.h",
]

# The number formatter is a frontend function too (constant folding), so it lives
# in a header and the unit embeds the same text.
NUMBER_HEADER = ROOT / "src/frontend/ts/ts_number.h"

TYPEDEFS = """\
typedef unsigned long size_t;
typedef _Bool bool;
typedef unsigned int uint32_t;
typedef unsigned short uint16_t;
typedef unsigned long long uint64_t;
"""

GLUE = """\
void *malloc(unsigned long bytes);
void free(void *pointer);
void *realloc(void *pointer, unsigned long bytes);
void *calloc(unsigned long count, unsigned long size);
int fprintf(void *stream, const char *format, ...);
int snprintf(char *text, unsigned long size, const char *format, ...);
double strtod(const char *text, char **end);
void exit(int status);
void abort(void);
extern void *stderr;


/* The helpers call each other, and any one of them may still be provided by the
 * linked runtime instead of the unit, so the unit declares them all up front. */
CfTsAny *__cf_ts_any_retain(CfTsAny *value);
void __cf_ts_any_release(CfTsAny *value);
CfTsString *cf_ts_new_string(size_t length);
void cf_ts_free_string(CfTsString *string);
void __cf_ts_log_parts(CfTsStringPart *parts, size_t count);
CfTsAny *cf_ts_box_owned_string(CfTsString *string);
CfTsAny *__cf_ts_any_empty(bool is_null);
CfTsAny *__cf_ts_any_from_bool(bool boolean);
CfTsAny *__cf_ts_any_from_number(double number);
CfTsString *__cf_ts_bigint_text(const CfTsAny *value, double radix);
CfTsAny *__cf_ts_arithmetic(const CfTsAny *left, const CfTsAny *right, long long op);
CfTsString *__cf_ts_string_retain(CfTsString *string);
void __cf_ts_string_release(CfTsString *string);
bool __cf_ts_string_equal(const CfTsString *left, const CfTsString *right);
void *cf_ts_box_alloc(void);
void cf_ts_box_free(void *box);
void *cf_ts_aggregate_alloc(void);
void cf_ts_aggregate_free(void *aggregate);

static void cf_ts_core_expect_tag(const CfTsAny *value, int tag, const char *name) {
    if (value->tag == tag) return;
    fprintf(stderr, "cfabric: TypeScript: expected %s at typed value boundary\\n", name);
    exit(1);
}

static size_t cf_ts_string_bytes(size_t length) {
    return sizeof(CfTsString) + 2 * sizeof(uint64_t) +
           (length & ~(size_t)3) * sizeof(uint16_t);
}

/* Zero the last words of a new string, before its text is written: they hold
 * the padding CfTsString promises, and up to three units of text. */
static void cf_ts_pad_string(CfTsString *string, size_t length) {
    uint64_t *tail = (uint64_t *)(string->text + (length & ~(size_t)3));
    tail[0] = 0;
    tail[1] = 0;
}

/* End a string early, once its text is written. */
static void cf_ts_shrink_string(CfTsString *string, size_t length) {
    size_t i;
    if (length >= string->length) return;
    string->length = length;
    for (i = length; i < (length & ~(size_t)3) + 8; i++) string->text[i] = 0;
}

/* Compare the padded text of two strings of the same length. */
static bool cf_ts_same_words(const uint16_t *left, const uint16_t *right, size_t length) {
    size_t i = 0;
    do {
        if (*(const uint64_t *)(left + i) != *(const uint64_t *)(right + i)) return false;
        i += 4;
    } while (i < length);
    return true;
}

static uint64_t cf_ts_mix_word(uint64_t hash, uint64_t word) {
    hash = (hash ^ word) * 0x9E3779B97F4A7C15ULL;
    return hash ^ (hash >> 32);
}

static uint64_t cf_ts_text_hash(const CfTsString *key) {
    uint64_t hash = 0;
    size_t i = 0;
    do {
        hash = cf_ts_mix_word(hash, *(const uint64_t *)(key->text + i));
        i += 4;
    } while (i < key->length);
    return hash;
}

static CfTsAny *cf_ts_byte_field(const CfTsAny *bytes, const CfTsString *key);
static unsigned char cf_ts_buffer_byte(double n);
static CfTsAny *cf_ts_property_value(const CfTsAny *receiver, const CfTsProperty *field);
static bool cf_ts_property_write(CfTsAny *receiver, const CfTsString *key, CfTsAny *value);
static CfTsAny *cf_ts_node_get(const CfTsAny *object, const char *name);

static TsTable *cf_ts_weak_tables;
static CfTsAny cf_ts_core_boolean_boxes[2];
enum { CF_TS_DENSE_POOL_LIMIT = 64 };
static void *cf_ts_dense_pool;
static int cf_ts_dense_pool_count;
enum { CF_TS_DENSE_AGG_POOL_LIMIT = 64 };
static TsAggregate *cf_ts_dense_agg_pool;
static int cf_ts_dense_agg_pool_count;

static void cf_ts_grow_entries(CfTsCollection *c) {
    if (!c->entries) {
        c->entries = c->first;
        c->capacity = CF_TS_INLINE_ENTRIES;
    } else if (c->entries == c->first) {
        CfTsProperty *entries = malloc(2 * sizeof(c->first));
        if (!entries) abort();
        memcpy(entries, c->first, sizeof(c->first));
        c->entries = entries;
        c->capacity = 2 * CF_TS_INLINE_ENTRIES;
    } else c->entries = cf_ts_grow_buffer(c->entries, &c->capacity, sizeof(CfTsProperty));
}

/* Arrays and objects hold numbers themselves. Borrowing one gives it a box
 * that the entry then owns; reading one makes a new box. */
static void cf_ts_forget_shape(CfTsCollection *c) {
    ((CfTsAny *)c - 1)->shape = 0; /* the box is right before it */
}

static CfTsAny *cf_ts_slot_box(CfTsCollection *c, CfTsProperty *entry) {
    if (entry->numeric) {
        entry->slot.box = __cf_ts_any_from_number(entry->slot.number);
        entry->numeric = 0;
        cf_ts_forget_shape(c);
    }
    return entry->slot.box;
}

static CfTsAny *cf_ts_slot_own(const CfTsProperty *entry) {
    if (entry->numeric) return __cf_ts_any_from_number(entry->slot.number);
    CfTsAny *box = entry->slot.box;
    if (box->lifetime.refs) box->lifetime.refs++;
    return box;
}

static void cf_ts_slot_drop(const CfTsProperty *entry) {
    if (!entry->numeric && entry->slot.box && entry->slot.box->lifetime.refs)
        __cf_ts_any_release(entry->slot.box);
}

/* Set the slot from a borrowed value; whatever it held is not released. */
static void cf_ts_slot_fill(CfTsProperty *entry, CfTsAny *value) {
    if (value->tag == CF_TS_NUMBER) {
        entry->slot.number = value->as.number;
        entry->numeric = 1;
    } else {
        if (value->lifetime.refs) value->lifetime.refs++;
        entry->slot.box = value;
        entry->numeric = 0;
    }
}

/* The same, taking over the reference. */
static void cf_ts_slot_give(CfTsProperty *entry, CfTsAny *value) {
    if (value->tag == CF_TS_NUMBER) {
        entry->slot.number = value->as.number;
        entry->numeric = 1;
        if (value->lifetime.refs) __cf_ts_any_release(value);
    } else {
        entry->slot.box = value;
        entry->numeric = 0;
    }
}

/* Replace the value; releasing the old one can run finalizers last. */
static void cf_ts_slot_set(CfTsCollection *c, CfTsProperty *entry, CfTsAny *value) {
    CfTsAny *old = entry->numeric ? 0 : entry->slot.box;
    if (!old || value->tag == CF_TS_NUMBER) cf_ts_forget_shape(c);
    cf_ts_slot_fill(entry, value);
    if (old && old->lifetime.refs) __cf_ts_any_release(old);
}

static void cf_ts_collection_materialize(CfTsCollection *c) {
    unsigned char kind = c->dense_kind;
    if (!kind) return;
    size_t len = c->length;
    /* Pooled arrays can become objects whose lookup masks require a power of two. */
    size_t cap = 1;
    while (cap < len) cap *= 2;
    CfTsProperty *entries = 0;
    if (len) {
        if (cap <= CF_TS_INLINE_ENTRIES) {
            entries = c->first;
            cap = CF_TS_INLINE_ENTRIES;
        } else entries = malloc(cap * sizeof(CfTsProperty));
        if (!entries) abort();
        if (kind == CF_TS_DENSE_NUMBER) {
            const double *src = (const double *)c->dense_data;
            for (size_t i = 0; i < len; i++) {
                entries[i].key = 0;
                entries[i].slot.number = src[i];
                entries[i].index = 0;
                entries[i].flags = 0;
                entries[i].numeric = 1;
            }
        } else {
            const unsigned char *src = (const unsigned char *)c->dense_data;
            for (size_t i = 0; i < len; i++) {
                CfTsAny *box = &cf_ts_core_boolean_boxes[src[i] ? 1 : 0];
                box->lifetime.refs = 0;
                box->tag = CF_TS_BOOLEAN;
                box->as.boolean = src[i] != 0;
                entries[i].key = 0;
                entries[i].slot.box = box;
                entries[i].index = 0;
                entries[i].flags = 0;
                entries[i].numeric = 0;
            }
        }
    }
    free(c->dense_data);
    c->dense_data = 0;
    c->dense_kind = CF_TS_DENSE_NONE;
    c->entries = entries;
    c->capacity = len ? cap : 0;
}

static void cf_ts_collection_free_dense(CfTsCollection *c) {
    if (!c->dense_kind) return;
    if (c->dense_data) {
        if (c->dense_kind == CF_TS_DENSE_NUMBER && c->capacity == 16 &&
            cf_ts_dense_pool_count < CF_TS_DENSE_POOL_LIMIT) {
            *(void **)c->dense_data = cf_ts_dense_pool;
            cf_ts_dense_pool = c->dense_data;
            cf_ts_dense_pool_count++;
        } else {
            free(c->dense_data);
        }
        c->dense_data = 0;
    }
    c->dense_kind = CF_TS_DENSE_NONE;
    c->capacity = 0;
}

static void cf_ts_collection_ensure_dense(CfTsCollection *c, size_t need, size_t elem_size) {
    if (c->dense_data && need <= c->capacity) return;
    if (!c->dense_data && need <= 16 && elem_size == sizeof(double) && cf_ts_dense_pool) {
        void *buf = cf_ts_dense_pool;
        cf_ts_dense_pool = *(void **)buf;
        cf_ts_dense_pool_count--;
        c->dense_data = buf;
        c->capacity = 16;
        return;
    }
    size_t cap = c->dense_data && c->capacity ? c->capacity : 16;
    while (cap < need) cap *= 2;
    void *next = realloc(c->dense_data, cap * elem_size);
    if (!next) abort();
    c->dense_data = next;
    c->capacity = cap;
}
enum { CF_TS_BIGINT_POOL_LIMIT = 256 };
static CfTsBigInt *cf_ts_bigint_pool;
static int cf_ts_bigint_pool_count;
enum { CF_TS_SMALL_NUMBER_MAX = 65536 };
static CfTsAny cf_ts_core_small_numbers[CF_TS_SMALL_NUMBER_MAX + 2];
static unsigned char cf_ts_core_small_ready[CF_TS_SMALL_NUMBER_MAX + 2];
enum { CF_TS_BOX_POOL_LIMIT = 256 };
static CfTsAny *cf_ts_box_pool;
static int cf_ts_box_pool_count;
enum { CF_TS_AGGREGATE_POOL_LIMIT = 128 };
static TsAggregate *cf_ts_aggregate_pool;
static int cf_ts_aggregate_pool_count;
static void cf_ts_table_release(CfTsAny **pending, CfTsAny *box);
static CfTsAny *cf_ts_table_size(TsTable *t);
static bool cf_ts_spread_object(CfTsAny *out, const CfTsAny *source);
static CfTsAny *cf_ts_table_each(CfTsAny *self, CfTsAny *fn, CfTsAny *receiver);

/* The property lookup both object_set and any_get use: open addressing over a
 * table twice the capacity. */
static size_t *cf_ts_core_find_property(const CfTsCollection *collection, const CfTsString *key) {
    uint64_t hash = cf_ts_text_hash(key);
    size_t mask, slot, entry;
    mask = collection->capacity * 2 - 1;
    slot = (size_t)hash & mask;
    while (collection->lookup[slot]) {
        entry = collection->lookup[slot] - 1;
        if (__cf_ts_string_equal(collection->entries[entry].key, key)) break;
        slot = (slot + 1) & mask;
    }
    return &collection->lookup[slot];
}

/* Object literals can append entries before any lookup is needed. Build the
 * open-addressing table lazily when a lookup or mutation arrives. */
static void cf_ts_prepare_lookup(CfTsCollection *collection) {
    size_t i, slots;
    if (!collection || !collection->capacity) return;
    slots = collection->capacity * 2;
    if (!collection->lookup) {
        collection->lookup = calloc(slots, sizeof(size_t));
        if (!collection->lookup) abort();
    } else if (collection->stale) {
        /* Entries may have grown while the pooled lookup was unused. */
        collection->lookup = realloc(collection->lookup, slots * sizeof(size_t));
        if (!collection->lookup) abort();
        for (i = 0; i < slots; i++) collection->lookup[i] = 0;
    } else {
        return;
    }
    collection->stale = false;
    for (i = 0; i < collection->length; i++)
        *cf_ts_core_find_property(collection, collection->entries[i].key) = i + 1;
}

/* The entry of an object's own property. A few entries are compared one by one
 * and need no table. */
static CfTsProperty *cf_ts_find_field(CfTsCollection *c, const CfTsString *key) {
    if ((!c->lookup || c->stale) && c->length <= 8) {
        CfTsProperty *field = c->entries, *end = field + c->length;
        for (; field < end; field++)
            if (field->key == key || (field->key->length == key->length &&
                                      cf_ts_same_words(field->key->text, key->text, key->length))) return field;
        return 0;
    }
    cf_ts_prepare_lookup(c);
    size_t i = c->capacity ? *cf_ts_core_find_property(c, key) : 0;
    return i ? &c->entries[i - 1] : 0;
}

/* Shapes live forever, so only keys that do can be part of one, and there is a
 * limit for programs that use objects as dictionaries. */
typedef struct { size_t length; uint32_t id; const char *key[]; } CfTsShape;
enum { CF_TS_SHAPE_SLOTS = 2048, CF_TS_SHAPE_LENGTH = 64 };
static CfTsShape *cf_ts_shapes[CF_TS_SHAPE_SLOTS];
static uint32_t cf_ts_shape_count;

static uint32_t cf_ts_shape(CfTsAny *object) {
    if (object->shape) return object->shape;
    CfTsCollection *c = object->as.collection;
    if (!c->length || c->length > CF_TS_SHAPE_LENGTH || ((TsAggregate *)object)->table) return 0;
    const char *key[CF_TS_SHAPE_LENGTH];
    size_t length = 2 * c->length + (c->entries == c->first);
    uint64_t hash = length;
    for (size_t i = 0; i < c->length; i++) {
        const CfTsProperty *entry = &c->entries[i];
        if (entry->key->refs || entry->flags) return 0;
        key[i] = (const char *)entry->key + entry->numeric;
        hash = (hash ^ (uint64_t)key[i]) * 0x9E3779B97F4A7C15ULL;
        hash ^= hash >> 29;
    }
    size_t slot = (size_t)(hash >> 32) & (CF_TS_SHAPE_SLOTS - 1);
    for (CfTsShape *shape; (shape = cf_ts_shapes[slot]); slot = (slot + 1) & (CF_TS_SHAPE_SLOTS - 1)) {
        size_t i = 0;
        if (shape->length != length) continue;
        while (i < c->length && shape->key[i] == key[i]) i++;
        if (i == c->length) return object->shape = shape->id;
    }
    if (cf_ts_shape_count == CF_TS_SHAPE_SLOTS / 2) return 0;
    CfTsShape *shape = malloc(sizeof(CfTsShape) + c->length * sizeof(shape->key[0]));
    if (!shape) abort();
    shape->length = length;
    shape->id = ++cf_ts_shape_count;
    for (size_t i = 0; i < c->length; i++) shape->key[i] = key[i];
    cf_ts_shapes[slot] = shape;
    return object->shape = shape->id;
}

/* The shapes of the objects a property access in the program saw last, and
 * where they have the property: compiled code looks there first. The place
 * counts from the object, or with the top bit from its entries. The low bits
 * tell of a box and of a number that must not change. */
static CfTsProperty *cf_ts_site_field(CfTsAny *object, const CfTsString *key, CfTsSite *site) {
    CfTsCollection *c = object->as.collection;
    uint64_t head = (uint64_t)object->shape << 32 | object->tag;
    CfTsSeen *seen;
    for (int way = 0; object->shape && way <= CF_TS_SITE_FIXED; way++) {
        seen = way < CF_TS_SITE_FIXED ? &site->fixed[way]
                                      : &site->bucket[object->shape & (CF_TS_SITE_BUCKETS - 1)];
        if (seen->object == head) {
            uint64_t place = seen->place;
            char *base = place >> 63 ? (char *)c->entries : (char *)object;
            char *first = (char *)&c->entries->slot;
            return &c->entries[(size_t)(base + (place & 0x7ffffffffffffffcULL) - first) / sizeof(CfTsProperty)];
        }
    }
    CfTsProperty *field = cf_ts_find_field(c, key);
    uint32_t shape = field ? cf_ts_shape(object) : 0;
    if (shape) {
        bool inside = c->entries == c->first;
        uint64_t place = (uint64_t)((char *)&field->slot - (inside ? (char *)object : (char *)c->entries));
        if (!inside) place |= 1ULL << 63;
        seen = &site->bucket[shape & (CF_TS_SITE_BUCKETS - 1)];
        for (int way = 0; way < CF_TS_SITE_FIXED; way++)
            if (site->fixed[way].object == (uint64_t)-1) {
                seen = &site->fixed[way];
                break;
            }
        seen->object = (uint64_t)shape << 32 | object->tag;
        seen->place = place | (field->numeric ? field->numeric & 2 : 1);
    }
    return field;
}

/* What the objects of a literal in the program look like. */
void __cf_ts_literal_shape(CfTsAny *object, uint32_t *shape) { *shape = cf_ts_shape(object); }

/* An array index is a canonical decimal string: no leading zero, at most ten
 * digits, and it must fit a uint32. */
static uint32_t cf_ts_core_array_index(const CfTsString *key) {
    uint64_t n = 0;
    size_t i;
    if (!key->length || key->length > 10) return 0xffffffffu;
    if (key->length > 1 && key->text[0] == '0') return 0xffffffffu;
    for (i = 0; i < key->length; i++) {
        uint16_t c = key->text[i];
        if (c < '0' || c > '9') return 0xffffffffu;
        n = 10 * n + (c - '0');
    }
    return n < 0xffffffffu ? (uint32_t)n : 0xffffffffu;
}

/* Console output. A CORE unit cannot name `stdout`: on Mach-O the symbol is
 * __stdoutp, reached through a macro in <stdio.h> that a unit compiling without
 * headers does not have. So output goes to fd 1, and fflush(0) first keeps
 * anything a native import printed in order. */
#if defined(_WIN32)
int _write(int fd, const void *buf, unsigned int size);
#define cf_ts_core_write _write
#else
long write(int fd, const void *buf, unsigned long count);
#define cf_ts_core_write write
#endif
int fflush(void *stream);
void qsort(void *base, size_t count, size_t size,
           int (*compare)(const void *, const void *));
double strtod(const char *text, char **end);
void *memcpy(void *dest, const void *source, size_t count);
void *memset(void *dest, int value, size_t count);
int memcmp(const void *left, const void *right, size_t count);

static void cf_ts_core_error(const char *message) {
    fprintf(stderr, "cfabric: TypeScript: %s\\n", message);
    exit(1);
}

static size_t cf_ts_core_utf8(char *out, uint32_t c) {
    if (c < 0x80) {
        out[0] = (char)c;
        return 1;
    }
    if (c < 0x800) {
        out[0] = (char)(0xc0 | (c >> 6));
        out[1] = (char)(0x80 | (c & 63));
        return 2;
    }
    if (c < 0x10000) {
        out[0] = (char)(0xe0 | (c >> 12));
        out[1] = (char)(0x80 | ((c >> 6) & 63));
        out[2] = (char)(0x80 | (c & 63));
        return 3;
    }
    out[0] = (char)(0xf0 | (c >> 18));
    out[1] = (char)(0x80 | ((c >> 12) & 63));
    out[2] = (char)(0x80 | ((c >> 6) & 63));
    out[3] = (char)(0x80 | (c & 63));
    return 4;
}

typedef struct {
    char buffer[256];
    size_t used;
    uint32_t high;
} TsOutput;

static void cf_ts_core_flush(TsOutput *out) {
    if (out->used) {
        cf_ts_core_write(1, out->buffer, (unsigned)out->used);
        out->used = 0;
    }
}

static void cf_ts_core_put(TsOutput *out, uint32_t c) {
    out->used += cf_ts_core_utf8(out->buffer + out->used, c);
    if (out->used > sizeof(out->buffer) - 4) cf_ts_core_flush(out);
}

/* A UTF-16 code unit at a time, pairing surrogates and replacing a lone one. */
static void cf_ts_core_put_unit(TsOutput *out, uint32_t c) {
    if (out->high) {
        uint32_t high = out->high;
        out->high = 0;
        if (c >= 0xdc00 && c <= 0xdfff) {
            cf_ts_core_put(out, 0x10000 + ((high - 0xd800) << 10) + (c - 0xdc00));
            return;
        }
        cf_ts_core_put(out, 0xfffd);
    }
    if (c >= 0xd800 && c < 0xdc00) out->high = c;
    else cf_ts_core_put(out, (c >= 0xdc00 && c <= 0xdfff) ? 0xfffd : c);
}

/* Part formatting, shared by the joiner and the logger. */
static void cf_ts_core_part_ascii(CfTsStringPart *part, const char *text, size_t length) {
    size_t i;
    for (i = 0; i < length; i++) part->ascii[i] = text[i];
    part->length = length;
}

static void cf_ts_core_part_boolean(CfTsStringPart *part, bool value) {
    if (value) cf_ts_core_part_ascii(part, "true", 4);
    else cf_ts_core_part_ascii(part, "false", 5);
}

static CfTsString *cf_ts_error_text(const CfTsAny *error);
CfTsString *__cf_ts_array_join(const CfTsAny *array, const CfTsString *separator);
static void cf_ts_core_part_any(CfTsStringPart *part, const CfTsAny *value) {
    if (value->tag == CF_TS_BIGINT) {
        part->kind = CF_TS_PART_OWNED_STRING;
        part->value.string = __cf_ts_bigint_text(value, 10);
        part->length = part->value.string->length;
        return;
    }
    if (value->tag == CF_TS_UNDEFINED) { cf_ts_core_part_ascii(part, "undefined", 9); return; }
    if (value->tag == CF_TS_NULL) { cf_ts_core_part_ascii(part, "null", 4); return; }
    if (value->tag == CF_TS_BOOLEAN) { cf_ts_core_part_boolean(part, value->as.boolean); return; }
    if (value->tag == CF_TS_NUMBER) {
        part->length = cf_ts_format_number(value->as.number, part->ascii);
        return;
    }
    if (value->tag == CF_TS_STRING) {
        part->kind = CF_TS_PART_STRING;
        part->value.string = value->as.string;
        part->length = value->as.string->length;
        return;
    }
    if (value->tag == CF_TS_OBJECT && ((const TsAggregate *)value)->collection.error) {
        part->kind = CF_TS_PART_OWNED_STRING;
        part->value.string = cf_ts_error_text(value);
        part->length = part->value.string->length;
        return;
    }
    if (value->tag == CF_TS_OBJECT && ((const TsAggregate *)value)->collection.file_url) {
        const CfTsAny *href = cf_ts_node_get(value, "href");
        if (href && href->tag == CF_TS_STRING) {
            part->kind = CF_TS_PART_STRING;
            part->value.string = href->as.string;
            part->length = href->as.string->length;
            return;
        }
    }
    if (value->tag == CF_TS_OBJECT) { cf_ts_core_part_ascii(part, "[object Object]", 15); return; }
    if (value->tag == CF_TS_PROMISE) { cf_ts_core_part_ascii(part, "[object Promise]", 16); return; }
    if (value->tag == CF_TS_BUFFER) cf_ts_core_error("use Buffer.toString() to convert bytes to text");
    if (value->tag == CF_TS_ARRAY) {
        CfTsString *comma = cf_ts_new_string(1);
        comma->text[0] = ',';
        part->kind = CF_TS_PART_OWNED_STRING;
        part->value.string = __cf_ts_array_join(value, comma);
        part->length = part->value.string->length;
        __cf_ts_string_release(comma);
        return;
    }
    cf_ts_core_error("unsupported value in string conversion");
}

static void cf_ts_core_part_to_string(CfTsStringPart *part) {
    if (part->kind == CF_TS_PART_STRING) { part->length = part->value.string->length; return; }
    if (part->kind == CF_TS_PART_NUMBER) {
        part->length = cf_ts_format_number(part->value.number, part->ascii);
        return;
    }
    if (part->kind == CF_TS_PART_BOOLEAN) { cf_ts_core_part_boolean(part, part->value.boolean != 0); return; }
    if (part->kind == CF_TS_PART_ANY) { cf_ts_core_part_any(part, part->value.any); return; }
    abort();
}

#define UINT32_MAX 0xffffffffu

/* ts_json.c is generated from its own source, so it keeps calling these names. */
static void cf_ts_runtime_error(const char *message) { cf_ts_core_error(message); }
static int cf_ts_core_isfinite(double value) {
    return value - value == 0;
}
#define isfinite(value) cf_ts_core_isfinite(value)

static void *cf_ts_grow_buffer(void *data, size_t *capacity, size_t unit_size) {
    size_t next = *capacity ? *capacity * 2 : 8;
    if (next < *capacity || next > (size_t)-1 / unit_size) abort();
    void *result = realloc(data, next * unit_size);
    if (!result) abort();
    *capacity = next;
    return result;
}
"""


def layout_text():
    """The header bodies, minus preprocessor lines and function prototypes."""
    out = []
    for header in HEADERS:
        for line in header.read_text().splitlines():
            if line.startswith("#"):
                continue
            stripped = line.strip()
            # A prototype is the one kind of declaration the unit does not need:
            # the unit provides the bodies, or the runtime does.
            if "(" in stripped and stripped.endswith(";") and not stripped.startswith("typedef"):
                continue
            out.append(line.rstrip())

    # Collapse the blank lines the dropped declarations leave behind.
    collapsed, blank = [], False
    for line in out:
        if not line:
            if blank:
                continue
            blank = True
        else:
            blank = False
        collapsed.append(line)
    return "\n".join(collapsed).strip("\n")


def c_string(text):
    return "".join('"%s\\n"\n' % line.replace("\\", "\\\\").replace('"', '\\"')
                   for line in text.splitlines())


def number_text():
    text = NUMBER_HEADER.read_text()
    return "\n".join(line for line in text.splitlines()
                     if not line.startswith("#") and line.strip())


def main():
    body = TYPEDEFS + "\n" + layout_text() + "\n\n" + GLUE + "\n" + number_text() + "\n"
    sys.stdout.write(
        "/* Generated by tools/gen_ts_core_prelude.py from ts_runtime.h and\n"
        " * ts_value.h -- do not edit. Regenerate with that script; make test-rt\n"
        " * fails while this file is stale. */\n")
    sys.stdout.write(c_string(body))


if __name__ == "__main__":
    main()
