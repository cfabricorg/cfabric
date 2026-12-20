/* Compiled into the catalog, not linked: tools/gen_ts_json_unit.py turns this
 * file into src/ir/ts_json_unit.inc (dropping the includes and the locale
 * machinery), and the compiler compiles that text on demand. Edit this file and
 * regenerate; the generator asserts the text it rewrites. */
#include "ts_value.h"

#include <locale.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __APPLE__
#include <xlocale.h>
#endif

enum { JSON_LOCAL_UNITS = 128, JSON_MAX_DEPTH = 256 };

typedef struct {
    uint16_t *units;
    uint16_t local[JSON_LOCAL_UNITS];
    size_t length, capacity;
} JsonText;

enum { JSON_STRING_CACHE = 512 };
static CfTsString *json_string_cache[JSON_STRING_CACHE];

static CfTsString *json_intern_text(const uint16_t *units, size_t length) {
    unsigned slot;
    if (length) {
        slot = (unsigned)(length * 131u + units[0] * 7u +
                          units[length >> 1] * 17u + units[length - 1] * 29u);
    } else slot = 0;
    slot &= JSON_STRING_CACHE - 1;
    CfTsString *entry = json_string_cache[slot];
    if (entry && entry->length == length) {
        size_t i = 0;
        while (i < length && entry->text[i] == units[i]) i++;
        if (i == length) {
            if (entry->refs) entry->refs++;
            return entry;
        }
    }
    CfTsString *text = cf_ts_new_string(length);
    if (length) memcpy(text->text, units, length * sizeof(uint16_t));
    if (!entry && length <= 16) {
        text->refs = 0; /* immortal cached JSON key/short string (bounded by 512 slots) */
        json_string_cache[slot] = text;
        return text;
    }
    if (entry && entry->refs) {
        __cf_ts_string_release(entry);
        json_string_cache[slot] = text;
        if (text->refs) text->refs++;
    }
    return text;
}

static void json_reserve(JsonText *out, size_t extra) {
    if (!out->units) {
        out->units = out->local;
        out->capacity = JSON_LOCAL_UNITS;
    }
    if (extra > (size_t)-1 - out->length) abort();
    size_t need = out->length + extra;
    if (need <= out->capacity) return;
    size_t capacity = out->capacity;
    while (capacity < need) {
        if (capacity > (size_t)-1 / 2) abort();
        capacity *= 2;
    }
    if (out->units == out->local) {
        uint16_t *units = malloc(capacity * sizeof(*units));
        if (!units) abort();
        memcpy(units, out->local, out->length * sizeof(*units));
        out->units = units;
        out->capacity = capacity;
    } else {
        uint16_t *units = realloc(out->units, capacity * sizeof(*units));
        if (!units) abort();
        out->units = units;
        out->capacity = capacity;
    }
}

static void append_unit(JsonText *out, uint16_t unit) {
    json_reserve(out, 1);
    out->units[out->length++] = unit;
}

static void free_json_text(JsonText *text) {
    if (text->units && text->units != text->local) free(text->units);
}

static void append_ascii(JsonText *out, const char *text, size_t length) {
    json_reserve(out, length);
    uint16_t *dst = out->units + out->length;
    for (size_t i = 0; i < length; i++) dst[i] = (unsigned char)text[i];
    out->length += length;
}

static CfTsString *copy_text(const JsonText *text) {
    CfTsString *string = cf_ts_new_string(text->length);
    if (text->length) memcpy(string->text, text->units, text->length * sizeof(*text->units));
    return string;
}

typedef struct {
    const CfTsString *source;
    size_t at;
    JsonText scratch;
} JsonParser;

static void invalid_json(const JsonParser *p) __attribute__((noreturn));
static void invalid_json(const JsonParser *p) {
    char message[96];
    snprintf(message, sizeof(message), "JSON.parse: invalid JSON at UTF-16 offset %zu", p->at);
    cf_ts_runtime_error(message);
}

static int peek(const JsonParser *p) {
    return p->at < p->source->length ? p->source->text[p->at] : -1;
}

static bool take(JsonParser *p, uint16_t unit) {
    if (peek(p) != unit) return false;
    p->at++;
    return true;
}

static void expect(JsonParser *p, uint16_t unit) {
    if (!take(p, unit)) invalid_json(p);
}

static void skip_space(JsonParser *p) {
    for (int c; (c = peek(p)) == ' ' || c == '\t' || c == '\n' || c == '\r';)
        p->at++;
}

static bool digit(int c) {
    return c >= '0' && c <= '9';
}

static int hex_value(int c) {
    if (digit(c)) return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static uint16_t parse_escape(JsonParser *p) {
    int c = peek(p);
    switch (c) {
    case '"': case '\\': case '/': break;
    case 'b': c = '\b'; break;
    case 'f': c = '\f'; break;
    case 'n': c = '\n'; break;
    case 'r': c = '\r'; break;
    case 't': c = '\t'; break;
    case 'u': {
        p->at++;
        uint16_t code = 0;
        for (unsigned i = 0; i < 4; i++) {
            int nibble = hex_value(peek(p));
            if (nibble < 0) invalid_json(p);
            code = (uint16_t)((code << 4) | nibble);
            p->at++;
        }
        return code;
    }
    default: invalid_json(p);
    }
    p->at++;
    return (uint16_t)c;
}

static CfTsString *parse_string(JsonParser *p) {
    const uint16_t *units = p->source->text;
    size_t length = p->source->length;
    size_t at = p->at;
    if (at >= length || units[at] != '"') invalid_json(p);
    at++;
    size_t start = at;
    while (at < length) {
        uint16_t c = units[at];
        if (c == '"') {
            CfTsString *text = json_intern_text(units + start, at - start);
            p->at = at + 1;
            return text;
        }
        if (c == '\\' || c < 0x20) break;
        at++;
    }
    /* Escaped or control-character string: collect through scratch space. */
    p->at = start;
    p->scratch.length = 0;
    while (p->at < length && units[p->at] != '"') {
        int c = units[p->at++];
        if (c < 0x20) { p->at--; invalid_json(p); }
        if (c == '\\') {
            if (p->at >= length) invalid_json(p);
            append_unit(&p->scratch, parse_escape(p));
        } else {
            append_unit(&p->scratch, (uint16_t)c);
        }
    }
    if (p->at >= length) invalid_json(p);
    p->at++;
    return json_intern_text(p->scratch.units, p->scratch.length);
}

static void parse_digits(JsonParser *p) {
    const uint16_t *units = p->source->text;
    size_t length = p->source->length, at = p->at;
    if (at >= length || units[at] < '0' || units[at] > '9') invalid_json(p);
    do { at++; } while (at < length && units[at] >= '0' && units[at] <= '9');
    p->at = at;
}

static CfTsAny *parse_number(JsonParser *p) {
    const uint16_t *units = p->source->text;
    size_t length = p->source->length, start = p->at, at = start;
    bool negative = false;
    if (at < length && units[at] == '-') { negative = true; at++; }
    size_t digits = at;
    uint64_t integer = 0;
    if (at < length && units[at] == '0') {
        at++;
    } else {
        if (at >= length || units[at] < '0' || units[at] > '9') {
            p->at = at;
            invalid_json(p);
        }
        do { integer = integer * 10 + (units[at++] - '0'); }
        while (at < length && units[at] >= '0' && units[at] <= '9');
    }
    int next = at < length ? units[at] : -1;
    if (at - digits <= 15 && next != '.' && next != 'e' && next != 'E') {
        p->at = at;
        double n = (double)integer;
        return __cf_ts_any_from_number(negative ? -n : n);
    }
    bool has_fraction = false;
    size_t fraction_digits = 0;
    uint64_t fraction = 0;
    if (next == '.') {
        has_fraction = true;
        at++;
        size_t fraction_start = at;
        if (at >= length || units[at] < '0' || units[at] > '9') {
            p->at = at;
            invalid_json(p);
        }
        do { fraction = fraction * 10 + (units[at++] - '0'); }
        while (at < length && units[at] >= '0' && units[at] <= '9');
        fraction_digits = at - fraction_start;
        next = at < length ? units[at] : -1;
    }
    if (next == 'e' || next == 'E') {
        at++;
        if (at < length && (units[at] == '+' || units[at] == '-')) at++;
        if (at >= length || units[at] < '0' || units[at] > '9') {
            p->at = at;
            invalid_json(p);
        }
        do { at++; } while (at < length && units[at] >= '0' && units[at] <= '9');
    } else if (has_fraction) {
        /* Binary-exact decimals (3.5, 0.25, ...) avoid strtod. */
        size_t integer_digits = at - fraction_digits - 1 - digits;
        if (fraction_digits <= 15 && integer_digits + fraction_digits <= 15) {
            uint64_t p5 = 1, p10 = 1;
            for (size_t i = 0; i < fraction_digits; i++) { p5 *= 5; p10 *= 10; }
            if (fraction % p5 == 0) {
                double value = (double)(integer * p10 + fraction) / (double)p10;
                p->at = at;
                return __cf_ts_any_from_number(negative ? -value : value);
            }
        }
    }
    p->at = at;
    char stack[64];
    size_t span = at - start;
    char *text = span < sizeof(stack) ? stack : malloc(span + 1);
    if (!text) abort();
    for (size_t i = 0; i < span; i++) text[i] = (char)units[start + i];
    text[span] = '\0';
    double number = strtod(text, 0);
    if (text != stack) free(text);
    return __cf_ts_any_from_number(number);
}

static void expect_word(JsonParser *p, const char *word) {
    const uint16_t *units = p->source->text;
    size_t length = p->source->length, at = p->at;
    for (; *word; word++, at++) {
        if (at >= length || units[at] != (unsigned char)*word) {
            p->at = at;
            invalid_json(p);
        }
    }
    p->at = at;
}

static CfTsAny *parse_value(JsonParser *p, unsigned depth);

static CfTsAny *parse_object(JsonParser *p, unsigned depth);
static CfTsAny *parse_array(JsonParser *p, unsigned depth);

static CfTsAny *parse_object(JsonParser *p, unsigned depth) {
    if (depth == JSON_MAX_DEPTH) cf_ts_runtime_error("JSON.parse: nesting limit exceeded");
    TsAggregate *aggregate = cf_ts_aggregate_pool;
    if (aggregate) {
        cf_ts_aggregate_pool = *(TsAggregate **)aggregate;
        cf_ts_aggregate_pool_count--;
    } else {
        aggregate = calloc(1, sizeof(TsAggregate));
        if (!aggregate) abort();
    }
    aggregate->value.lifetime.refs = 1;
    aggregate->value.tag = CF_TS_OBJECT;
    aggregate->value.as.collection = &aggregate->collection;
    aggregate->collection.length = 0;
    aggregate->events = 0;
    aggregate->prototype = 0;
    aggregate->callback = 0;
    aggregate->table = 0;
    aggregate->file_url = false;
    aggregate->error = false;
    aggregate->file_type = 0;
    aggregate->regexp = 0;
    aggregate->frozen = false;
    CfTsAny *value = &aggregate->value;
    CfTsCollection *items = &aggregate->collection;
    const uint16_t *units = p->source->text;
    size_t length = p->source->length;
    size_t at = p->at + 1;
    if (at < length && units[at] <= ' ') {
        while (at < length && (units[at] == ' ' || units[at] == '\t' ||
                               units[at] == '\n' || units[at] == '\r')) at++;
    }
    if (at < length && units[at] == '}') {
        p->at = at + 1;
        return value;
    }
    for (;;) {
        if (at < length && units[at] <= ' ') {
            while (at < length && (units[at] == ' ' || units[at] == '\t' ||
                                   units[at] == '\n' || units[at] == '\r')) at++;
        }
        if (at >= length || units[at] != '"') { p->at = at; invalid_json(p); }
        at++;
        size_t key_start = at;
        while (at < length) {
            uint16_t key_c = units[at];
            if (key_c == '"' || key_c == '\\' || key_c < 0x20) break;
            at++;
        }
        CfTsString *key;
        if (at < length && units[at] == '"') {
            key = json_intern_text(units + key_start, at - key_start);
            at++;
        } else {
            p->at = key_start - 1;
            key = parse_string(p);
            at = p->at;
        }
        if (at < length && units[at] <= ' ') {
            while (at < length && (units[at] == ' ' || units[at] == '\t' ||
                                   units[at] == '\n' || units[at] == '\r')) at++;
        }
        if (at >= length || units[at] != ':') { p->at = at; invalid_json(p); }
        at++;
        if (at < length && units[at] <= ' ') {
            while (at < length && (units[at] == ' ' || units[at] == '\t' ||
                                   units[at] == '\n' || units[at] == '\r')) at++;
        }
        if (at >= length) { p->at = at; invalid_json(p); }
        uint16_t token = units[at];
        CfTsAny *entry;
        if (token >= '0' && token <= '9') {
            size_t start = at;
            uint64_t integer = 0;
            bool fallback = false;
            if (token == '0') {
                at++;
                if (at < length && units[at] >= '0' && units[at] <= '9') fallback = true;
            } else {
                do {
                    integer = integer * 10 + (units[at] - '0');
                    at++;
                } while (at < length && units[at] >= '0' && units[at] <= '9');
                if (at - start > 15) fallback = true;
            }
            if (!fallback && at < length && units[at] == '.') {
                size_t dot = at;
                at++;
                size_t frac_start = at;
                uint64_t frac = 0;
                while (at < length && units[at] >= '0' && units[at] <= '9') {
                    frac = frac * 10 + (units[at] - '0');
                    at++;
                }
                size_t fdigits = at - frac_start;
                int after = at < length ? units[at] : -1;
                if (fdigits >= 1 && fdigits <= 3 && (dot - start) + fdigits <= 15 &&
                    after != 'e' && after != 'E') {
                    uint64_t p5 = fdigits == 1 ? 5 : fdigits == 2 ? 25 : 125;
                    uint64_t p10 = fdigits == 1 ? 10 : fdigits == 2 ? 100 : 1000;
                    if (frac % p5 == 0) {
                        double val = (double)(integer * p10 + frac) / (double)p10;
                        CfTsAny *box;
                        if (cf_ts_box_pool) {
                            box = cf_ts_box_pool;
                            cf_ts_box_pool = *(CfTsAny **)box;
                            cf_ts_box_pool_count--;
                        } else box = cf_ts_box_alloc();
                        box->lifetime.refs = 1;
                        box->tag = CF_TS_NUMBER;
                        box->as.number = val;
                        entry = box;
                        goto object_have_entry;
                    }
                }
                fallback = true;
            } else if (!fallback && at < length && (units[at] == 'e' || units[at] == 'E')) {
                fallback = true;
            }
            if (fallback) {
                p->at = start;
                entry = parse_number(p);
                at = p->at;
            } else if (integer <= CF_TS_SMALL_NUMBER_MAX) {
                unsigned slot = (unsigned)integer + 1;
                if (!cf_ts_core_small_ready[slot]) {
                    cf_ts_core_small_numbers[slot].lifetime.refs = 0;
                    cf_ts_core_small_numbers[slot].tag = CF_TS_NUMBER;
                    cf_ts_core_small_numbers[slot].as.number = (double)integer;
                    cf_ts_core_small_ready[slot] = 1;
                }
                entry = &cf_ts_core_small_numbers[slot];
            } else entry = __cf_ts_any_from_number((double)integer);
        } else if (token == '"') {
            at++;
            size_t text_start = at;
            while (at < length) {
                uint16_t c = units[at];
                if (c == '"' || c == '\\' || c < 0x20) break;
                at++;
            }
            CfTsString *text;
            if (at < length && units[at] == '"') {
                text = json_intern_text(units + text_start, at - text_start);
                at++;
            } else {
                p->at = text_start - 1;
                text = parse_string(p);
                at = p->at;
            }
            CfTsAny *box;
            if (cf_ts_box_pool) {
                box = cf_ts_box_pool;
                cf_ts_box_pool = *(CfTsAny **)box;
                cf_ts_box_pool_count--;
            } else box = cf_ts_box_alloc();
            box->lifetime.refs = 1;
            box->tag = CF_TS_STRING;
            box->as.string = text;
            entry = box;
        } else if (token == '{' || token == '[') {
            p->at = at;
            entry = token == '{' ? parse_object(p, depth + 1) : parse_array(p, depth + 1);
            at = p->at;
        } else if (token == 't') {
            if (at + 4 > length || units[at + 1] != 'r' || units[at + 2] != 'u' || units[at + 3] != 'e') {
                p->at = at; invalid_json(p);
            }
            at += 4;
            CfTsAny *bv = &cf_ts_core_boolean_boxes[1];
            bv->lifetime.refs = 0;
            bv->tag = CF_TS_BOOLEAN;
            bv->as.boolean = true;
            entry = bv;
        } else if (token == 'f') {
            if (at + 5 > length || units[at + 1] != 'a' || units[at + 2] != 'l' ||
                units[at + 3] != 's' || units[at + 4] != 'e') {
                p->at = at; invalid_json(p);
            }
            at += 5;
            CfTsAny *bv = &cf_ts_core_boolean_boxes[0];
            bv->lifetime.refs = 0;
            bv->tag = CF_TS_BOOLEAN;
            bv->as.boolean = false;
            entry = bv;
        } else if (token == 'n') {
            if (at + 4 > length || units[at + 1] != 'u' || units[at + 2] != 'l' || units[at + 3] != 'l') {
                p->at = at; invalid_json(p);
            }
            at += 4;
            entry = __cf_ts_any_empty(true);
        } else {
            p->at = at;
            entry = parse_number(p);
            at = p->at;
        }
        object_have_entry:;
        size_t count = items->length;
        bool replaced = false;
        for (size_t i = 0; i < count; i++) {
            CfTsString *other = items->entries[i].key;
            bool same = other == key;
            if (!same && other->length == key->length) {
                size_t j = 0;
                while (j < key->length && other->text[j] == key->text[j]) j++;
                same = j == key->length;
            }
            if (same) {
                CfTsAny *old = items->entries[i].value;
                items->entries[i].value = entry;
                if (old && old->lifetime.refs) __cf_ts_any_release(old);
                if (key->refs) __cf_ts_string_release(key);
                replaced = true;
                break;
            }
        }
        if (!replaced) {
            if (items->lookup) items->stale = true;
            if (count == items->capacity)
                items->entries = cf_ts_grow_buffer(items->entries,
                    &items->capacity, sizeof(CfTsProperty));
            CfTsProperty *prop = &items->entries[count];
            prop->key = key;
            prop->value = entry;
            prop->flags = 0;
            prop->index = (key->length && key->text[0] >= '0' && key->text[0] <= '9') ?
                cf_ts_core_array_index(key) : 0xffffffffu;
            items->length = count + 1;
        }
        if (at < length && units[at] <= ' ') {
            while (at < length && (units[at] == ' ' || units[at] == '\t' ||
                                   units[at] == '\n' || units[at] == '\r')) at++;
        }
        if (at >= length) { p->at = at; invalid_json(p); }
        if (units[at] == ',') { at++; continue; }
        if (units[at] == '}') { p->at = at + 1; return value; }
        p->at = at;
        invalid_json(p);
    }
}

static CfTsAny *parse_array(JsonParser *p, unsigned depth) {
    if (depth == JSON_MAX_DEPTH) cf_ts_runtime_error("JSON.parse: nesting limit exceeded");
    TsAggregate *aggregate = cf_ts_dense_agg_pool;
    if (aggregate) {
        cf_ts_dense_agg_pool = *(TsAggregate **)aggregate;
        cf_ts_dense_agg_pool_count--;
    } else if (cf_ts_aggregate_pool) {
        aggregate = cf_ts_aggregate_pool;
        cf_ts_aggregate_pool = *(TsAggregate **)aggregate;
        cf_ts_aggregate_pool_count--;
    } else {
        aggregate = calloc(1, sizeof(TsAggregate));
        if (!aggregate) abort();
    }
    aggregate->value.lifetime.refs = 1;
    aggregate->value.tag = CF_TS_ARRAY;
    aggregate->value.as.collection = &aggregate->collection;
    aggregate->collection.length = 0;
    aggregate->events = 0;
    aggregate->prototype = 0;
    aggregate->callback = 0;
    aggregate->table = 0;
    aggregate->file_url = false;
    aggregate->error = false;
    aggregate->file_type = 0;
    aggregate->regexp = 0;
    aggregate->frozen = false;
    CfTsAny *value = &aggregate->value;
    CfTsCollection *items = &aggregate->collection;
    const uint16_t *units = p->source->text;
    size_t length = p->source->length;
    size_t at = p->at + 1;
    if (at < length && units[at] <= ' ') {
        while (at < length && (units[at] == ' ' || units[at] == '\t' ||
                               units[at] == '\n' || units[at] == '\r')) at++;
    }
    if (at < length && units[at] == ']') {
        if (items->dense_kind) cf_ts_collection_free_dense(items);
        p->at = at + 1;
        return value;
    }
    for (;;) {
        if (at < length && units[at] <= ' ') {
            while (at < length && (units[at] == ' ' || units[at] == '\t' ||
                                   units[at] == '\n' || units[at] == '\r')) at++;
        }
        if (at >= length) { p->at = at; invalid_json(p); }
        uint16_t token = units[at];
        CfTsAny *entry;
        if (token >= '0' && token <= '9') {
            size_t start = at;
            uint64_t integer = 0;
            bool fallback = false;
            if (token == '0') {
                at++;
                if (at < length && units[at] >= '0' && units[at] <= '9') fallback = true;
            } else {
                do {
                    integer = integer * 10 + (units[at] - '0');
                    at++;
                } while (at < length && units[at] >= '0' && units[at] <= '9');
                if (at - start > 15) fallback = true;
            }
            if (!fallback && at < length &&
                (units[at] == '.' || units[at] == 'e' || units[at] == 'E'))
                fallback = true;
            if (!fallback && !items->entries &&
                (items->dense_kind == CF_TS_DENSE_NUMBER || !items->length)) {
                size_t count = items->length;
                items->dense_kind = CF_TS_DENSE_NUMBER;
                if (!items->dense_data || count >= items->capacity)
                    cf_ts_collection_ensure_dense(items, count + 1, sizeof(double));
                ((double *)items->dense_data)[count] = (double)integer;
                items->length = count + 1;
                if (at < length && units[at] <= ' ') {
                    while (at < length && (units[at] == ' ' || units[at] == '\t' ||
                                           units[at] == '\n' || units[at] == '\r')) at++;
                }
                if (at >= length) { p->at = at; invalid_json(p); }
                if (units[at] == ',') { at++; continue; }
                if (units[at] == ']') { p->at = at + 1; return value; }
                p->at = at;
                invalid_json(p);
            }
            if (fallback) {
                p->at = start;
                entry = parse_number(p);
                at = p->at;
            } else if (integer <= CF_TS_SMALL_NUMBER_MAX) {
                unsigned slot = (unsigned)integer + 1;
                if (!cf_ts_core_small_ready[slot]) {
                    cf_ts_core_small_numbers[slot].lifetime.refs = 0;
                    cf_ts_core_small_numbers[slot].tag = CF_TS_NUMBER;
                    cf_ts_core_small_numbers[slot].as.number = (double)integer;
                    cf_ts_core_small_ready[slot] = 1;
                }
                entry = &cf_ts_core_small_numbers[slot];
            } else entry = __cf_ts_any_from_number((double)integer);
        } else if (token == '"') {
            at++;
            size_t text_start = at;
            while (at < length) {
                uint16_t c = units[at];
                if (c == '"' || c == '\\' || c < 0x20) break;
                at++;
            }
            CfTsString *text;
            if (at < length && units[at] == '"') {
                text = json_intern_text(units + text_start, at - text_start);
                at++;
            } else {
                p->at = text_start - 1;
                text = parse_string(p);
                at = p->at;
            }
            CfTsAny *box;
            if (cf_ts_box_pool) {
                box = cf_ts_box_pool;
                cf_ts_box_pool = *(CfTsAny **)box;
                cf_ts_box_pool_count--;
            } else box = cf_ts_box_alloc();
            box->lifetime.refs = 1;
            box->tag = CF_TS_STRING;
            box->as.string = text;
            entry = box;
        } else if (token == '{' || token == '[') {
            p->at = at;
            entry = token == '{' ? parse_object(p, depth + 1) : parse_array(p, depth + 1);
            at = p->at;
        } else if (token == 't') {
            if (at + 4 > length || units[at + 1] != 'r' || units[at + 2] != 'u' || units[at + 3] != 'e') {
                p->at = at; invalid_json(p);
            }
            at += 4;
            entry = __cf_ts_any_from_bool(true);
        } else if (token == 'f') {
            if (at + 5 > length || units[at + 1] != 'a' || units[at + 2] != 'l' ||
                units[at + 3] != 's' || units[at + 4] != 'e') {
                p->at = at; invalid_json(p);
            }
            at += 5;
            entry = __cf_ts_any_from_bool(false);
        } else if (token == 'n') {
            if (at + 4 > length || units[at + 1] != 'u' || units[at + 2] != 'l' || units[at + 3] != 'l') {
                p->at = at; invalid_json(p);
            }
            at += 4;
            entry = __cf_ts_any_empty(true);
        } else {
            p->at = at;
            entry = parse_number(p);
            at = p->at;
        }
        if (items->dense_kind) cf_ts_collection_materialize(items);
        size_t count = items->length;
        if (count == items->capacity)
            items->entries = cf_ts_grow_buffer(items->entries,
                &items->capacity, sizeof(CfTsProperty));
        CfTsProperty *prop = &items->entries[count];
        prop->key = 0;
        prop->value = entry;
        prop->flags = 0;
        prop->index = 0;
        items->length = count + 1;
        if (at < length && units[at] <= ' ') {
            while (at < length && (units[at] == ' ' || units[at] == '\t' ||
                                   units[at] == '\n' || units[at] == '\r')) at++;
        }
        if (at >= length) { p->at = at; invalid_json(p); }
        if (units[at] == ',') { at++; continue; }
        if (units[at] == ']') { p->at = at + 1; return value; }
        p->at = at;
        invalid_json(p);
    }
}

static CfTsAny *parse_value(JsonParser *p, unsigned depth) {
    const uint16_t *units = p->source->text;
    size_t length = p->source->length, at = p->at;
    if (at < length && units[at] <= ' ') {
        while (at < length && (units[at] == ' ' || units[at] == '\t' ||
                               units[at] == '\n' || units[at] == '\r')) at++;
    }
    p->at = at;
    int c = at < length ? units[at] : -1;
    switch (c) {
    case '{': return parse_object(p, depth);
    case '[': return parse_array(p, depth);
    case '"': return cf_ts_box_owned_string(parse_string(p));
    case 't': expect_word(p, "true"); return __cf_ts_any_from_bool(true);
    case 'f': expect_word(p, "false"); return __cf_ts_any_from_bool(false);
    case 'n': expect_word(p, "null"); return __cf_ts_any_empty(true);
    default: return parse_number(p);
    }
}

CfTsAny *__cf_ts_json_parse(const CfTsString *text) {
    JsonParser p = {.source = text};
    CfTsAny *value = parse_value(&p, 0);
    skip_space(&p);
    if (peek(&p) != -1) invalid_json(&p);
    free_json_text(&p.scratch);
    return value;
}

static void append_quoted(JsonText *out, const CfTsString *string) {
    size_t length = string->length;
    const uint16_t *src = string->text;
    bool plain = true;
    for (size_t i = 0; i < length; i++) {
        uint16_t c = src[i];
        if (c == '"' || c == '\\' || c < 0x20 || (c >= 0xd800 && c <= 0xdfff)) {
            plain = false;
            break;
        }
    }
    if (plain) {
        json_reserve(out, length + 2);
        uint16_t *dst = out->units + out->length;
        dst[0] = '"';
        for (size_t i = 0; i < length; i++) dst[i + 1] = src[i];
        dst[length + 1] = '"';
        out->length += length + 2;
        return;
    }
    if (length > ((size_t)-1 - 2) / 6) abort();
    json_reserve(out, length * 6 + 2);
    uint16_t *dst = out->units + out->length;
    static const char hex[] = "0123456789abcdef";
    size_t k = 0;
    dst[k++] = '"';
    for (size_t i = 0; i < length; i++) {
        uint16_t c = src[i];
        if (c == '"' || c == '\\') {
            dst[k++] = '\\';
            dst[k++] = c;
        } else if (c == '\b') { dst[k++] = '\\'; dst[k++] = 'b'; }
        else if (c == '\f') { dst[k++] = '\\'; dst[k++] = 'f'; }
        else if (c == '\n') { dst[k++] = '\\'; dst[k++] = 'n'; }
        else if (c == '\r') { dst[k++] = '\\'; dst[k++] = 'r'; }
        else if (c == '\t') { dst[k++] = '\\'; dst[k++] = 't'; }
        else if (c >= 0xd800 && c < 0xdc00 && i + 1 < length &&
                 src[i + 1] >= 0xdc00 && src[i + 1] <= 0xdfff) {
            dst[k++] = c;
            dst[k++] = src[++i];
        } else if (c < 0x20 || (c >= 0xd800 && c <= 0xdfff)) {
            dst[k++] = '\\'; dst[k++] = 'u';
            dst[k++] = hex[(c >> 12) & 15];
            dst[k++] = hex[(c >> 8) & 15];
            dst[k++] = hex[(c >> 4) & 15];
            dst[k++] = hex[c & 15];
        } else dst[k++] = c;
    }
    dst[k++] = '"';
    out->length += k;
}

static void stringify_value(JsonText *out, const CfTsAny *value, unsigned depth);

static void stringify_object(JsonText *out, const CfTsAny *object, unsigned depth) {
    const CfTsCollection *fields = object->as.collection;
    size_t count = fields->length;
    bool simple = ((const TsAggregate *)object)->table == NULL;
    for (size_t i = 0; simple && i < count; i++) {
        const CfTsProperty *field = &fields->entries[i];
        if (field->flags || field->index != 0xffffffffu || field->value->tag > CF_TS_STRING)
            simple = false;
    }
    if (simple) {
        if (out->length >= out->capacity) json_reserve(out, 1);
        out->units[out->length++] = '{';
        bool first = true;
        for (size_t i = 0; i < count; i++) {
            const CfTsProperty *field = &fields->entries[i];
            CfTsAny *value = field->value;
            if (value->tag == CF_TS_UNDEFINED) continue;
            if (!first) {
                if (out->length >= out->capacity) json_reserve(out, 1);
                out->units[out->length++] = ',';
            }
            first = false;
            const CfTsString *key = field->key;
            size_t key_length = key->length;
            if (out->length + key_length + 3 > out->capacity)
                json_reserve(out, key_length + 3);
            uint16_t *kdst = out->units + out->length;
            kdst[0] = '"';
            bool key_plain = true;
            for (size_t j = 0; j < key_length; j++) {
                uint16_t c = key->text[j];
                if (c == '"' || c == '\\' || c < 0x20 || (c >= 0xd800 && c <= 0xdfff)) {
                    key_plain = false;
                    break;
                }
                kdst[j + 1] = c;
            }
            if (key_plain) {
                kdst[key_length + 1] = '"';
                kdst[key_length + 2] = ':';
                out->length += key_length + 3;
            } else {
                append_quoted(out, key);
                if (out->length >= out->capacity) json_reserve(out, 1);
                out->units[out->length++] = ':';
            }
            if (value->tag == CF_TS_NULL) {
                if (out->length + 4 > out->capacity) json_reserve(out, 4);
                uint16_t *dst = out->units + out->length;
                dst[0] = 'n'; dst[1] = 'u'; dst[2] = 'l'; dst[3] = 'l';
                out->length += 4;
            } else if (value->tag == CF_TS_BOOLEAN) {
                if (value->as.boolean) {
                    if (out->length + 4 > out->capacity) json_reserve(out, 4);
                    uint16_t *dst = out->units + out->length;
                    dst[0] = 't'; dst[1] = 'r'; dst[2] = 'u'; dst[3] = 'e';
                    out->length += 4;
                } else {
                    if (out->length + 5 > out->capacity) json_reserve(out, 5);
                    uint16_t *dst = out->units + out->length;
                    dst[0] = 'f'; dst[1] = 'a'; dst[2] = 'l'; dst[3] = 's'; dst[4] = 'e';
                    out->length += 5;
                }
            } else if (value->tag == CF_TS_NUMBER) {
                if (!isfinite(value->as.number)) {
                    if (out->length + 4 > out->capacity) json_reserve(out, 4);
                    uint16_t *dst = out->units + out->length;
                    dst[0] = 'n'; dst[1] = 'u'; dst[2] = 'l'; dst[3] = 'l';
                    out->length += 4;
                } else {
                    double number_value = value->as.number;
                    if (number_value >= -2147483647.0 && number_value <= 2147483647.0 &&
                        (double)(long long)number_value == number_value) {
                        long long integer = (long long)number_value;
                        bool negative = integer < 0;
                        unsigned long long magnitude = negative ? (unsigned long long)(-integer) :
                                                                  (unsigned long long)integer;
                        char digits[16];
                        int count = 0;
                        if (!magnitude) digits[count++] = '0';
                        else while (magnitude) {
                            digits[count++] = (char)('0' + magnitude % 10);
                            magnitude /= 10;
                        }
                        size_t length = (size_t)count + (negative ? 1 : 0);
                        if (out->length + length > out->capacity) json_reserve(out, length);
                        uint16_t *dst = out->units + out->length;
                        size_t at = 0;
                        if (negative) dst[at++] = '-';
                        while (count) dst[at++] = (unsigned char)digits[--count];
                        out->length += length;
                    } else {
                        char number[CF_TS_NUMBER_TEXT];
                        size_t length = cf_ts_format_number(number_value, number);
                        if (out->length + length > out->capacity) json_reserve(out, length);
                        uint16_t *dst = out->units + out->length;
                        for (size_t j = 0; j < length; j++) dst[j] = (unsigned char)number[j];
                        out->length += length;
                    }
                }
            } else if (value->tag == CF_TS_STRING) {
                const CfTsString *text = value->as.string;
                size_t text_length = text->length;
                if (out->length + text_length + 2 > out->capacity)
                    json_reserve(out, text_length + 2);
                uint16_t *sdst = out->units + out->length;
                sdst[0] = '"';
                bool text_plain = true;
                for (size_t j = 0; j < text_length; j++) {
                    uint16_t c = text->text[j];
                    if (c == '"' || c == '\\' || c < 0x20 || (c >= 0xd800 && c <= 0xdfff)) {
                        text_plain = false;
                        break;
                    }
                    sdst[j + 1] = c;
                }
                if (text_plain) {
                    sdst[text_length + 1] = '"';
                    out->length += text_length + 2;
                } else append_quoted(out, text);
            }
        }
        if (out->length >= out->capacity) json_reserve(out, 1);
        out->units[out->length++] = '}';
        return;
    }
    /* Scalar data properties cannot run getters that mutate the object.
     * Nested objects still need a snapshot, as do sorted integer keys. */
    CfTsAny *keys = NULL;
    for (size_t i = 0; i < count; i++) {
        const CfTsProperty *field = &fields->entries[i];
        if (field->flags || field->index != 0xffffffffu ||
            field->value->tag >= CF_TS_ARRAY || ((const TsAggregate *)object)->table) {
            keys = __cf_ts_object_items((CfTsAny *)object, 1);
            count = keys->as.collection->length;
            break;
        }
    }
    bool first = true;
    append_unit(out, '{');
    for (size_t i = 0; i < count; i++) {
        CfTsAny *key = keys ? keys->as.collection->entries[i].value : NULL;
        CfTsAny *value = keys ? __cf_ts_any_get(object, key) : fields->entries[i].value;
        if (!value) break;
        if (value->tag != CF_TS_UNDEFINED &&
            !(value->tag == CF_TS_OBJECT && ((TsAggregate *)value)->callback)) {
            if (!first) append_unit(out, ',');
            first = false;
            append_quoted(out, keys ? key->as.string : fields->entries[i].key);
            append_unit(out, ':');
            stringify_value(out, value, depth);
        }
        if (keys) __cf_ts_any_release(value);
    }
    if (keys) __cf_ts_any_release(keys);
    append_unit(out, '}');
}

static void stringify_value(JsonText *out, const CfTsAny *value, unsigned depth) {
    switch (value->tag) {
    case CF_TS_NULL: case CF_TS_UNDEFINED:
        append_ascii(out, "null", 4);
        break;
    case CF_TS_BOOLEAN:
        if (value->as.boolean) append_ascii(out, "true", 4);
        else append_ascii(out, "false", 5);
        break;
    case CF_TS_NUMBER:
        if (!isfinite(value->as.number)) {
            append_ascii(out, "null", 4);
        } else {
            char number[CF_TS_NUMBER_TEXT];
            size_t length = cf_ts_format_number(value->as.number, number);
            append_ascii(out, number, length);
        }
        break;
    case CF_TS_STRING:
        append_quoted(out, value->as.string);
        break;
    case CF_TS_PROMISE:
        append_ascii(out, "{}", 2);
        break;
    case CF_TS_BIGINT:
        cf_ts_runtime_error("JSON.stringify cannot serialize a BigInt");
        return;
    case CF_TS_BUFFER: {
        const unsigned char *bytes = (const unsigned char *)(value + 1);
        append_ascii(out, "{\"type\":\"Buffer\",\"data\":[", 25);
        for (size_t i = 0; i < value->as.byte_length; i++) {
            char number[CF_TS_NUMBER_TEXT];
            size_t length = cf_ts_format_number(bytes[i], number);
            if (i) append_unit(out, ',');
            append_ascii(out, number, length);
        }
        append_ascii(out, "]}", 2);
        break;
    }
    case CF_TS_ARRAY: case CF_TS_OBJECT: {
        if (depth == JSON_MAX_DEPTH) cf_ts_runtime_error("JSON.stringify: nesting limit exceeded");
        const CfTsCollection *collection = value->as.collection;
        if (value->tag == CF_TS_OBJECT) {
            stringify_object(out, value, depth + 1);
            break;
        }
        append_unit(out, '[');
        if (collection->dense_kind == CF_TS_DENSE_NUMBER) {
            const double *nums = (const double *)collection->dense_data;
            for (size_t i = 0; i < collection->length; i++) {
                if (i) append_unit(out, ',');
                double n = nums[i];
                if (!isfinite(n)) append_ascii(out, "null", 4);
                else {
                    char buf[CF_TS_NUMBER_TEXT];
                    size_t len = cf_ts_format_number(n, buf);
                    append_ascii(out, buf, len);
                }
            }
        } else if (collection->dense_kind == CF_TS_DENSE_BOOL) {
            const unsigned char *bools = (const unsigned char *)collection->dense_data;
            for (size_t i = 0; i < collection->length; i++) {
                if (i) append_unit(out, ',');
                if (bools[i]) append_ascii(out, "true", 4);
                else append_ascii(out, "false", 5);
            }
        } else {
            for (size_t i = 0; i < collection->length; i++) {
                if (i) append_unit(out, ',');
                stringify_value(out, collection->entries[i].value, depth + 1);
            }
        }
        append_unit(out, ']');
        break;
    }
    }
}

CfTsString *__cf_ts_json_stringify_text(const CfTsAny *value) {
    JsonText out;
    out.units = out.local;
    out.length = 0;
    out.capacity = JSON_LOCAL_UNITS;
    if (value->tag == CF_TS_OBJECT) stringify_object(&out, value, 0);
    else stringify_value(&out, value, 0);
    CfTsString *text = cf_ts_new_string(out.length);
    if (out.length) memcpy(text->text, out.units, out.length * sizeof(uint16_t));
    if (out.units != out.local) free(out.units);
    return text;
}

CfTsAny *__cf_ts_json_stringify(const CfTsAny *value) {
    if (value->tag == CF_TS_UNDEFINED) return __cf_ts_any_empty(false);
    CfTsString *text = __cf_ts_json_stringify_text(value);
    CfTsAny *box;
    if (cf_ts_box_pool) {
        box = cf_ts_box_pool;
        cf_ts_box_pool = *(CfTsAny **)box;
        cf_ts_box_pool_count--;
    } else box = cf_ts_box_alloc();
    box->lifetime.refs = 1;
    box->tag = CF_TS_STRING;
    box->as.string = text;
    return box;
}
