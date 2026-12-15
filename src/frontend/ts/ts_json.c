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

enum { JSON_MAX_DEPTH = 256 };

typedef struct {
    uint16_t *units;
    size_t length, capacity;
} JsonText;

static void append_unit(JsonText *out, uint16_t unit) {
    if (out->length == out->capacity)
        out->units = cf_ts_grow_buffer(out->units, &out->capacity, sizeof(*out->units));
    out->units[out->length++] = unit;
}

static void append_ascii(JsonText *out, const char *text, size_t length) {
    for (size_t i = 0; i < length; i++) append_unit(out, (unsigned char)text[i]);
}

static CfTsString *copy_text(const JsonText *text) {
    CfTsString *string = cf_ts_new_string(text->length);
    if (text->length) memcpy(string->text, text->units, text->length * sizeof(*text->units));
    return string;
}

typedef struct {
    const CfTsString *source;
    size_t at;
    locale_t locale;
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
    expect(p, '"');
    /* Most object keys and values need no unescaping. Copy a plain span
     * once, without growing or filling the escape scratch buffer. */
    const uint16_t *units = p->source->text;
    size_t start = p->at;
    size_t end = start;
    while (end < p->source->length) {
        uint16_t c = units[end];
        if (c == '"') {
            CfTsString *text = cf_ts_new_string(end - start);
            if (end != start) memcpy(text->text, units + start, (end - start) * sizeof(*units));
            p->at = end + 1;
            return text;
        }
        if (c == '\\' || c < 0x20) break;
        end++;
    }
    p->scratch.length = 0;
    while (!take(p, '"')) {
        int c = peek(p);
        if (c < 0x20) invalid_json(p);
        p->at++;
        append_unit(&p->scratch, c == '\\' ? parse_escape(p) : (uint16_t)c);
    }
    return copy_text(&p->scratch);
}

static void parse_digits(JsonParser *p) {
    if (!digit(peek(p))) invalid_json(p);
    do { p->at++; } while (digit(peek(p)));
}

static CfTsAny *parse_number(JsonParser *p) {
    size_t start = p->at;
    bool negative = take(p, '-');
    size_t digits = p->at;
    /* Up to 15 digits always fit exactly in a double. Keep strtod for
     * fractions, exponents and long integers, including rounding ties. */
    uint64_t integer = 0;
    if (!take(p, '0')) {
        if (!digit(peek(p))) invalid_json(p);
        do {
            integer = integer * 10 + (p->source->text[p->at++] - '0');
        } while (digit(peek(p)));
    }
    int next = peek(p);
    if (p->at - digits <= 15 && next != '.' && next != 'e' && next != 'E') {
        double n = (double)integer;
        return __cf_ts_any_from_number(negative ? -n : n);
    }
    if (take(p, '.')) parse_digits(p);
    if (take(p, 'e') || take(p, 'E')) {
        if (!take(p, '+')) take(p, '-');
        parse_digits(p);
    }

    char stack[64];
    size_t length = p->at - start;
    char *text = length < sizeof(stack) ? stack : malloc(length + 1);
    if (!text) abort();
    for (size_t i = 0; i < length; i++) text[i] = (char)p->source->text[start + i];
    text[length] = '\0';
    if (!p->locale) {
        p->locale = newlocale(LC_NUMERIC_MASK, "C", NULL);
        if (!p->locale) cf_ts_runtime_error("JSON.parse: cannot create C numeric locale");
    }
    double number = strtod_l(text, NULL, p->locale);
    if (text != stack) free(text);
    return __cf_ts_any_from_number(number);
}

static void expect_word(JsonParser *p, const char *word) {
    for (; *word; word++) expect(p, (unsigned char)*word);
}

static CfTsAny *parse_value(JsonParser *p, unsigned depth);

static CfTsAny *parse_collection(JsonParser *p, bool object, unsigned depth) {
    if (depth == JSON_MAX_DEPTH) cf_ts_runtime_error("JSON.parse: nesting limit exceeded");
    CfTsAny *value = object ? __cf_ts_any_object() : __cf_ts_any_array();
    uint16_t end = object ? '}' : ']';
    p->at++;
    skip_space(p);
    if (take(p, end)) return value;
    do {
        skip_space(p);
        CfTsString *key = NULL;
        if (object) {
            key = parse_string(p);
            skip_space(p);
            expect(p, ':');
        }
        CfTsAny *entry = parse_value(p, depth + 1);
        if (object) {
            __cf_ts_object_set(value, key, entry);
            __cf_ts_string_release(key);
        } else {
            __cf_ts_array_push(value, entry);
        }
        __cf_ts_any_release(entry);
        skip_space(p);
    } while (take(p, ','));
    expect(p, end);
    return value;
}

static CfTsAny *parse_value(JsonParser *p, unsigned depth) {
    skip_space(p);
    switch (peek(p)) {
    case '{': return parse_collection(p, true, depth);
    case '[': return parse_collection(p, false, depth);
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
    if (p.locale) freelocale(p.locale);
    free(p.scratch.units);
    return value;
}

static void append_quoted(JsonText *out, const CfTsString *string) {
    static const char hex[] = "0123456789abcdef";
    append_unit(out, '"');
    for (size_t i = 0; i < string->length; i++) {
        uint16_t c = string->text[i];
        const char *escape = NULL;
        switch (c) {
        case '"': escape = "\\\""; break;
        case '\\': escape = "\\\\"; break;
        case '\b': escape = "\\b"; break;
        case '\f': escape = "\\f"; break;
        case '\n': escape = "\\n"; break;
        case '\r': escape = "\\r"; break;
        case '\t': escape = "\\t"; break;
        }
        if (escape) {
            append_ascii(out, escape, 2);
        } else if (c >= 0xd800 && c < 0xdc00 && i + 1 < string->length &&
                   string->text[i + 1] >= 0xdc00 && string->text[i + 1] <= 0xdfff) {
            append_unit(out, c);
            append_unit(out, string->text[++i]);
        } else if (c < 0x20 || (c >= 0xd800 && c <= 0xdfff)) {
            const char escaped[] = {'\\', 'u', hex[c >> 12], hex[(c >> 8) & 15],
                                     hex[(c >> 4) & 15], hex[c & 15]};
            append_ascii(out, escaped, sizeof(escaped));
        } else {
            append_unit(out, c);
        }
    }
    append_unit(out, '"');
}

static void stringify_value(JsonText *out, const CfTsAny *value, unsigned depth);

static void stringify_object(JsonText *out, const CfTsAny *object, unsigned depth) {
    /* Scalar data properties cannot run getters that mutate the object.
     * Nested objects still need a snapshot, as do sorted integer keys. */
    const CfTsCollection *fields = object->as.collection;
    size_t count = fields->length;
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
        for (size_t i = 0; i < collection->length; i++) {
            if (i) append_unit(out, ',');
            stringify_value(out, collection->entries[i].value, depth + 1);
        }
        append_unit(out, ']');
        break;
    }
    }
}

CfTsAny *__cf_ts_json_stringify(const CfTsAny *value) {
    if (value->tag == CF_TS_UNDEFINED) return __cf_ts_any_empty(false);
    JsonText out = {0};
    stringify_value(&out, value, 0);
    CfTsAny *result = cf_ts_box_owned_string(copy_text(&out));
    free(out.units);
    return result;
}
