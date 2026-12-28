#include "toml.h"
#include "util.h"

#include <inttypes.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ------------------------------------------------------------------ */
/* Small byte-buffer helpers                                           */
/* ------------------------------------------------------------------ */

typedef struct {
    char *data;
    size_t length;
    size_t capacity;
} StrBuf;

static void sb_init(StrBuf *sb) {
    sb->data = NULL;
    sb->length = 0;
    sb->capacity = 0;
}

static void sb_free(StrBuf *sb) {
    free(sb->data);
    sb->data = NULL;
    sb->length = 0;
    sb->capacity = 0;
}

static int sb_reserve(StrBuf *sb, size_t extra) {
    size_t need = sb->length + extra + 1;
    if (need < sb->length || need < extra) return 0;
    if (need <= sb->capacity) return 1;
    size_t cap = sb->capacity ? sb->capacity : 32;
    while (cap < need) {
        if (cap > (size_t)-1 / 2) {
            cap = need;
            break;
        }
        cap *= 2;
    }
    char *data = (char *)realloc(sb->data, cap);
    if (!data) return 0;
    sb->data = data;
    sb->capacity = cap;
    return 1;
}

static int sb_putn(StrBuf *sb, const char *data, size_t length) {
    if (!sb_reserve(sb, length)) return 0;
    if (length) memcpy(sb->data + sb->length, data, length);
    sb->length += length;
    sb->data[sb->length] = '\0';
    return 1;
}

static int sb_putc(StrBuf *sb, char c) {
    return sb_putn(sb, &c, 1);
}

static char *sb_take(StrBuf *sb, size_t *length) {
    if (!sb->data) {
        if (!sb_reserve(sb, 0)) return NULL;
        sb->data[0] = '\0';
    }
    char *data = sb->data;
    if (length) *length = sb->length;
    sb->data = NULL;
    sb->length = 0;
    sb->capacity = 0;
    return data;
}

static char *dup_bytes(const char *data, size_t length) {
    char *copy = (char *)malloc(length + 1);
    if (!copy) return NULL;
    if (length) memcpy(copy, data, length);
    copy[length] = '\0';
    return copy;
}

static CfPkgTomlValue *value_new(CfPkgTomlKind kind, int line, int column) {
    CfPkgTomlValue *value = (CfPkgTomlValue *)calloc(1, sizeof(*value));
    if (!value) return NULL;
    value->kind = kind;
    value->line = line;
    value->column = column;
    return value;
}

static int key_is_bare(const char *key, size_t length) {
    if (!length) return 0;
    for (size_t i = 0; i < length; i++) {
        unsigned char c = (unsigned char)key[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '-'))
            return 0;
    }
    return 1;
}

/* ------------------------------------------------------------------ */
/* Parsed-value free and table operations                              */
/* ------------------------------------------------------------------ */

void cfpkg_toml_free(CfPkgTomlValue *value) {
    if (!value) return;
    if (value->kind == CFPKG_TOML_TABLE) {
        for (size_t i = 0; i < value->as.table.count; i++) {
            free(value->as.table.entries[i].key);
            cfpkg_toml_free(value->as.table.entries[i].value);
        }
        free(value->as.table.entries);
    } else if (value->kind == CFPKG_TOML_ARRAY) {
        for (size_t i = 0; i < value->as.array.count; i++)
            cfpkg_toml_free(value->as.array.items[i]);
        free(value->as.array.items);
    } else if (value->kind == CFPKG_TOML_STRING) {
        free(value->as.string.data);
    }
    free(value);
}

static CfPkgTomlEntry *table_find(const CfPkgTomlValue *table, const char *key,
                                  size_t key_len) {
    if (!table || table->kind != CFPKG_TOML_TABLE) return NULL;
    for (size_t i = 0; i < table->as.table.count; i++) {
        CfPkgTomlEntry *entry = &table->as.table.entries[i];
        if (entry->key_len == key_len && !memcmp(entry->key, key, key_len))
            return entry;
    }
    return NULL;
}

/* ------------------------------------------------------------------ */
/* Parser                                                              */
/* ------------------------------------------------------------------ */

typedef struct {
    const char *src;
    size_t length;
    size_t pos;
    int line;
    int column;
    CfPkgTomlValue *root;
    CfPkgTomlError *error;
    int failed;
    int decimals;
    int forbid_newlines;
    int depth;
} Parser;

static void parser_error(Parser *p, int line, int column, const char *fmt, ...) {
    if (p->failed) return;
    p->failed = 1;
    if (!p->error) return;
    p->error->line = line;
    p->error->column = column;
    va_list args;
    va_start(args, fmt);
    vsnprintf(p->error->message, sizeof(p->error->message), fmt, args);
    va_end(args);
}

static void parser_oom(Parser *p) {
    parser_error(p, p->line, p->column, "out of memory");
}

static int parser_eof(const Parser *p) {
    return p->pos >= p->length;
}

static int parser_peek(const Parser *p) {
    if (p->pos >= p->length) return -1;
    return (unsigned char)p->src[p->pos];
}

static int parser_peek_at(const Parser *p, size_t offset) {
    if (offset >= p->length - p->pos) return -1;
    return (unsigned char)p->src[p->pos + offset];
}

static void parser_advance(Parser *p) {
    if (p->pos >= p->length) return;
    int c = (unsigned char)p->src[p->pos++];
    if (c == '\n') {
        p->line++;
        p->column = 1;
    } else {
        p->column++;
    }
}

static int is_ws(int c) {
    return c == ' ' || c == '\t';
}

static void skip_ws(Parser *p) {
    while (is_ws(parser_peek(p))) parser_advance(p);
}

static int at_newline(Parser *p) {
    int c = parser_peek(p);
    if (c == '\n') return 1;
    return c == '\r' && parser_peek_at(p, 1) == '\n';
}

static void consume_newline(Parser *p) {
    if (parser_peek(p) == '\r' && parser_peek_at(p, 1) == '\n')
        parser_advance(p);
    if (parser_peek(p) == '\n') parser_advance(p);
}

static void skip_comment(Parser *p) {
    if (parser_peek(p) != '#') return;
    while (!parser_eof(p) && parser_peek(p) != '\n') parser_advance(p);
}

static int skip_ws_newlines_comments(Parser *p) {
    for (;;) {
        skip_ws(p);
        if (at_newline(p)) {
            if (p->forbid_newlines) {
                parser_error(p, p->line, p->column,
                             "newlines are not allowed inside inline tables");
                return 0;
            }
            consume_newline(p);
            continue;
        }
        if (parser_peek(p) == '#') {
            skip_comment(p);
            continue;
        }
        return 1;
    }
}

static int table_insert_owned(Parser *p, CfPkgTomlValue *table, char *key,
                              size_t key_len, CfPkgTomlValue *value,
                              int key_line, int key_column) {
    CfPkgTomlEntry *existing = table_find(table, key, key_len);
    if (existing) {
        parser_error(p, key_line, key_column,
                     "duplicate key '%.*s' (previously defined at line %d, column %d)",
                     (int)key_len, key, existing->line, existing->column);
        free(key);
        cfpkg_toml_free(value);
        return 0;
    }
    if (table->as.table.count == table->as.table.capacity) {
        size_t cap = table->as.table.capacity ? table->as.table.capacity * 2 : 4;
        if (cap < table->as.table.capacity) {
            parser_oom(p);
            free(key);
            cfpkg_toml_free(value);
            return 0;
        }
        CfPkgTomlEntry *entries = (CfPkgTomlEntry *)realloc(
            table->as.table.entries, cap * sizeof(*entries));
        if (!entries) {
            parser_oom(p);
            free(key);
            cfpkg_toml_free(value);
            return 0;
        }
        table->as.table.entries = entries;
        table->as.table.capacity = cap;
    }
    CfPkgTomlEntry *entry = &table->as.table.entries[table->as.table.count++];
    entry->key = key;
    entry->key_len = key_len;
    entry->value = value;
    entry->line = key_line;
    entry->column = key_column;
    return 1;
}

static int array_append_owned(Parser *p, CfPkgTomlValue *array,
                              CfPkgTomlValue *value) {
    if (array->as.array.count == array->as.array.capacity) {
        size_t cap = array->as.array.capacity ? array->as.array.capacity * 2 : 4;
        if (cap < array->as.array.capacity) {
            parser_oom(p);
            cfpkg_toml_free(value);
            return 0;
        }
        CfPkgTomlValue **items = (CfPkgTomlValue **)realloc(
            array->as.array.items, cap * sizeof(*items));
        if (!items) {
            parser_oom(p);
            cfpkg_toml_free(value);
            return 0;
        }
        array->as.array.items = items;
        array->as.array.capacity = cap;
    }
    array->as.array.items[array->as.array.count++] = value;
    return 1;
}

typedef struct {
    char **parts;
    size_t *lengths;
    int *lines;
    int *columns;
    size_t count;
    size_t capacity;
} KeyPath;

static void keypath_free(KeyPath *path) {
    for (size_t i = 0; i < path->count; i++) free(path->parts[i]);
    free(path->parts);
    free(path->lengths);
    free(path->lines);
    free(path->columns);
    memset(path, 0, sizeof(*path));
}

static int keypath_push(Parser *p, KeyPath *path, char *part, size_t length,
                        int line, int column) {
    if (path->count == path->capacity) {
        size_t cap = path->capacity ? path->capacity * 2 : 4;
        char **parts = (char **)realloc(path->parts, cap * sizeof(*parts));
        if (!parts) {
            parser_oom(p);
            free(part);
            return 0;
        }
        path->parts = parts;
        size_t *lengths = (size_t *)realloc(path->lengths, cap * sizeof(*lengths));
        if (!lengths) {
            parser_oom(p);
            free(part);
            return 0;
        }
        path->lengths = lengths;
        int *lines = (int *)realloc(path->lines, cap * sizeof(*lines));
        if (!lines) {
            parser_oom(p);
            free(part);
            return 0;
        }
        path->lines = lines;
        int *columns = (int *)realloc(path->columns, cap * sizeof(*columns));
        if (!columns) {
            parser_oom(p);
            free(part);
            return 0;
        }
        path->columns = columns;
        path->capacity = cap;
    }
    size_t index = path->count++;
    path->parts[index] = part;
    path->lengths[index] = length;
    path->lines[index] = line;
    path->columns[index] = column;
    return 1;
}

static int hex_value(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static int append_utf8(StrBuf *sb, uint32_t code) {
    char bytes[4];
    size_t count;
    if (code <= 0x7F) {
        bytes[0] = (char)code;
        count = 1;
    } else if (code <= 0x7FF) {
        bytes[0] = (char)(0xC0 | (code >> 6));
        bytes[1] = (char)(0x80 | (code & 0x3F));
        count = 2;
    } else if (code <= 0xFFFF) {
        bytes[0] = (char)(0xE0 | (code >> 12));
        bytes[1] = (char)(0x80 | ((code >> 6) & 0x3F));
        bytes[2] = (char)(0x80 | (code & 0x3F));
        count = 3;
    } else {
        bytes[0] = (char)(0xF0 | (code >> 18));
        bytes[1] = (char)(0x80 | ((code >> 12) & 0x3F));
        bytes[2] = (char)(0x80 | ((code >> 6) & 0x3F));
        bytes[3] = (char)(0x80 | (code & 0x3F));
        count = 4;
    }
    return sb_putn(sb, bytes, count);
}

static int parse_escape(Parser *p, StrBuf *sb) {
    if (parser_eof(p)) {
        parser_error(p, p->line, p->column, "unterminated escape sequence");
        return 0;
    }
    int c = parser_peek(p);
    char out;
    switch (c) {
    case 'b': out = '\b'; break;
    case 't': out = '\t'; break;
    case 'n': out = '\n'; break;
    case 'f': out = '\f'; break;
    case 'r': out = '\r'; break;
    case '"': out = '"'; break;
    case '\\': out = '\\'; break;
    case 'u':
    case 'U': {
        int digits = c == 'u' ? 4 : 8;
        parser_advance(p);
        uint32_t code = 0;
        for (int i = 0; i < digits; i++) {
            int h = hex_value(parser_peek(p));
            if (h < 0) {
                parser_error(p, p->line, p->column,
                             "expected %d hexadecimal digits in unicode escape",
                             digits);
                return 0;
            }
            parser_advance(p);
            code = (code << 4) | (uint32_t)h;
        }
        if (code > 0x10FFFF || (code >= 0xD800 && code <= 0xDFFF)) {
            parser_error(p, p->line, p->column,
                         "unicode escape is not a scalar value");
            return 0;
        }
        if (!append_utf8(sb, code)) {
            parser_oom(p);
            return 0;
        }
        return 1;
    }
    default:
        parser_error(p, p->line, p->column, "invalid escape sequence");
        return 0;
    }
    if (!sb_putc(sb, out)) {
        parser_oom(p);
        return 0;
    }
    parser_advance(p);
    return 1;
}

static CfPkgTomlValue *parse_string_value(Parser *p) {
    int line = p->line;
    int column = p->column;
    int quote = parser_peek(p);
    int multiline = parser_peek_at(p, 1) == quote && parser_peek_at(p, 2) == quote;
    parser_advance(p);
    if (multiline) {
        parser_advance(p);
        parser_advance(p);
        if (at_newline(p)) consume_newline(p);
    }
    StrBuf sb;
    sb_init(&sb);
    for (;;) {
        if (parser_eof(p)) {
            parser_error(p, line, column, "unterminated string");
            sb_free(&sb);
            return NULL;
        }
        int c = parser_peek(p);
        if (quote == '"' && multiline && c == '"') {
            int count = 0;
            while (parser_peek_at(p, (size_t)count) == '"') count++;
            if (count >= 3) {
                if (count > 5) {
                    parser_error(p, p->line, p->column,
                                 "too many consecutive quotes in multiline string");
                    sb_free(&sb);
                    return NULL;
                }
                for (int i = 0; i < count - 3; i++)
                    if (!sb_putc(&sb, '"')) {
                        parser_oom(p);
                        sb_free(&sb);
                        return NULL;
                    }
                for (int i = 0; i < count; i++) parser_advance(p);
                break;
            }
            for (int i = 0; i < count; i++) {
                if (!sb_putc(&sb, '"')) {
                    parser_oom(p);
                    sb_free(&sb);
                    return NULL;
                }
                parser_advance(p);
            }
            continue;
        }
        if (quote == '\'' && multiline && c == '\'') {
            int count = 0;
            while (parser_peek_at(p, (size_t)count) == '\'') count++;
            if (count >= 3) {
                if (count > 5) {
                    parser_error(p, p->line, p->column,
                                 "too many consecutive quotes in multiline string");
                    sb_free(&sb);
                    return NULL;
                }
                for (int i = 0; i < count - 3; i++)
                    if (!sb_putc(&sb, '\'')) {
                        parser_oom(p);
                        sb_free(&sb);
                        return NULL;
                    }
                for (int i = 0; i < count; i++) parser_advance(p);
                break;
            }
            for (int i = 0; i < count; i++) {
                if (!sb_putc(&sb, '\'')) {
                    parser_oom(p);
                    sb_free(&sb);
                    return NULL;
                }
                parser_advance(p);
            }
            continue;
        }
        if (!multiline && c == quote) {
            parser_advance(p);
            break;
        }
        if (quote == '"' && c == '\\') {
            parser_advance(p);
            if (multiline) {
                if (is_ws(parser_peek(p)) || at_newline(p)) {
                    while (is_ws(parser_peek(p))) parser_advance(p);
                    if (!at_newline(p)) {
                        parser_error(p, p->line, p->column,
                                     "invalid escape sequence in string");
                        sb_free(&sb);
                        return NULL;
                    }
                    consume_newline(p);
                    for (;;) {
                        while (is_ws(parser_peek(p))) parser_advance(p);
                        if (at_newline(p)) {
                            consume_newline(p);
                            continue;
                        }
                        break;
                    }
                    continue;
                }
            }
            if (!parse_escape(p, &sb)) {
                sb_free(&sb);
                return NULL;
            }
            continue;
        }
        if (multiline) {
            if (c == '\r') {
                if (parser_peek_at(p, 1) != '\n') {
                    parser_error(p, p->line, p->column,
                                 "bare carriage return in multiline string");
                    sb_free(&sb);
                    return NULL;
                }
                parser_advance(p);
                parser_advance(p);
                if (!sb_putc(&sb, '\n')) {
                    parser_oom(p);
                    sb_free(&sb);
                    return NULL;
                }
                continue;
            }
            if (c == '\n') {
                parser_advance(p);
                if (!sb_putc(&sb, '\n')) {
                    parser_oom(p);
                    sb_free(&sb);
                    return NULL;
                }
                continue;
            }
        } else {
            if (c == '\n' || c == '\r') {
                parser_error(p, p->line, p->column,
                             "newline in single-line string");
                sb_free(&sb);
                return NULL;
            }
        }
        if ((c >= 0 && c < 0x20 && c != '\t') || c == 0x7F) {
            parser_error(p, p->line, p->column,
                         "unescaped control character in string");
            sb_free(&sb);
            return NULL;
        }
        if (!sb_putc(&sb, (char)c)) {
            parser_oom(p);
            sb_free(&sb);
            return NULL;
        }
        parser_advance(p);
    }
    CfPkgTomlValue *value = value_new(CFPKG_TOML_STRING, line, column);
    if (!value) {
        parser_oom(p);
        sb_free(&sb);
        return NULL;
    }
    size_t length = 0;
    value->as.string.data = sb_take(&sb, &length);
    value->as.string.length = length;
    if (!value->as.string.data) {
        parser_oom(p);
        cfpkg_toml_free(value);
        return NULL;
    }
    return value;
}

static int parse_key_segment(Parser *p, char **out, size_t *out_len,
                             int *out_line, int *out_column) {
    skip_ws(p);
    int line = p->line;
    int column = p->column;
    int c = parser_peek(p);
    if (c == '"' || c == '\'') {
        if (parser_peek_at(p, 1) == c && parser_peek_at(p, 2) == c) {
            parser_error(p, line, column, "multiline strings cannot be keys");
            return 0;
        }
        CfPkgTomlValue *value = parse_string_value(p);
        if (!value) return 0;
        *out = value->as.string.data;
        *out_len = value->as.string.length;
        value->as.string.data = NULL;
        cfpkg_toml_free(value);
        *out_line = line;
        *out_column = column;
        return 1;
    }
    size_t start = p->pos;
    while (1) {
        int d = parser_peek(p);
        if ((d >= 'A' && d <= 'Z') || (d >= 'a' && d <= 'z') ||
            (d >= '0' && d <= '9') || d == '_' || d == '-')
            parser_advance(p);
        else
            break;
    }
    size_t length = p->pos - start;
    if (!length) {
        parser_error(p, line, column, "expected a key");
        return 0;
    }
    char *part = dup_bytes(p->src + start, length);
    if (!part) {
        parser_oom(p);
        return 0;
    }
    *out = part;
    *out_len = length;
    *out_line = line;
    *out_column = column;
    return 1;
}

static int parse_key_path(Parser *p, KeyPath *path) {
    memset(path, 0, sizeof(*path));
    for (;;) {
        char *part = NULL;
        size_t length = 0;
        int line = 0, column = 0;
        if (!parse_key_segment(p, &part, &length, &line, &column)) {
            keypath_free(path);
            return 0;
        }
        if (!keypath_push(p, path, part, length, line, column)) {
            keypath_free(path);
            return 0;
        }
        skip_ws(p);
        if (parser_peek(p) != '.') break;
        parser_advance(p);
        skip_ws(p);
    }
    return 1;
}

static CfPkgTomlValue *parse_value(Parser *p);

static int parse_keyval(Parser *p, CfPkgTomlValue *base) {
    KeyPath path;
    if (!parse_key_path(p, &path)) return 0;
    skip_ws(p);
    if (parser_peek(p) != '=') {
        parser_error(p, p->line, p->column, "expected '=' after key");
        keypath_free(&path);
        return 0;
    }
    parser_advance(p);
    skip_ws(p);
    CfPkgTomlValue *value = parse_value(p);
    if (!value) {
        keypath_free(&path);
        return 0;
    }
    CfPkgTomlValue *target = base;
    for (size_t i = 0; i + 1 < path.count; i++) {
        CfPkgTomlEntry *entry = table_find(target, path.parts[i], path.lengths[i]);
        if (!entry) {
            CfPkgTomlValue *child = value_new(CFPKG_TOML_TABLE, path.lines[i],
                                              path.columns[i]);
            if (!child) {
                parser_oom(p);
                cfpkg_toml_free(value);
                keypath_free(&path);
                return 0;
            }
            child->flags = CFPKG_TOML_FLAG_DOTTED;
            char *key = dup_bytes(path.parts[i], path.lengths[i]);
            if (!key) {
                parser_oom(p);
                cfpkg_toml_free(child);
                cfpkg_toml_free(value);
                keypath_free(&path);
                return 0;
            }
            if (!table_insert_owned(p, target, key, path.lengths[i], child,
                                    path.lines[i], path.columns[i])) {
                cfpkg_toml_free(value);
                keypath_free(&path);
                return 0;
            }
            target = child;
        } else {
            CfPkgTomlValue *child = entry->value;
            if (child->kind != CFPKG_TOML_TABLE) {
                parser_error(p, path.lines[i], path.columns[i],
                             "cannot extend key '%.*s' because it is not a table",
                             (int)path.lengths[i], path.parts[i]);
                cfpkg_toml_free(value);
                keypath_free(&path);
                return 0;
            }
            if (child->flags & CFPKG_TOML_FLAG_INLINE) {
                parser_error(p, path.lines[i], path.columns[i],
                             "cannot extend inline table '%.*s'",
                             (int)path.lengths[i], path.parts[i]);
                cfpkg_toml_free(value);
                keypath_free(&path);
                return 0;
            }
            target = child;
        }
    }
    size_t last = path.count - 1;
    char *key = path.parts[last];
    path.parts[last] = NULL;
    if (!table_insert_owned(p, target, key, path.lengths[last], value,
                            path.lines[last], path.columns[last])) {
        keypath_free(&path);
        return 0;
    }
    keypath_free(&path);
    return 1;
}

static CfPkgTomlValue *parse_array(Parser *p) {
    int line = p->line;
    int column = p->column;
    parser_advance(p);
    CfPkgTomlValue *array = value_new(CFPKG_TOML_ARRAY, line, column);
    if (!array) {
        parser_oom(p);
        return NULL;
    }
    for (;;) {
        if (!skip_ws_newlines_comments(p)) {
            cfpkg_toml_free(array);
            return NULL;
        }
        if (parser_peek(p) == ']') {
            parser_advance(p);
            return array;
        }
        if (parser_eof(p)) {
            parser_error(p, line, column, "unterminated array");
            cfpkg_toml_free(array);
            return NULL;
        }
        CfPkgTomlValue *item = parse_value(p);
        if (!item) {
            cfpkg_toml_free(array);
            return NULL;
        }
        if (!array_append_owned(p, array, item)) {
            cfpkg_toml_free(array);
            return NULL;
        }
        if (!skip_ws_newlines_comments(p)) {
            cfpkg_toml_free(array);
            return NULL;
        }
        int c = parser_peek(p);
        if (c == ',') {
            parser_advance(p);
            continue;
        }
        if (c == ']') {
            parser_advance(p);
            return array;
        }
        if (parser_eof(p)) {
            parser_error(p, line, column, "unterminated array");
            cfpkg_toml_free(array);
            return NULL;
        }
        parser_error(p, p->line, p->column, "expected ',' or ']' in array");
        cfpkg_toml_free(array);
        return NULL;
    }
}

static CfPkgTomlValue *parse_inline_table(Parser *p) {
    int line = p->line;
    int column = p->column;
    parser_advance(p);
    CfPkgTomlValue *table = value_new(CFPKG_TOML_TABLE, line, column);
    if (!table) {
        parser_oom(p);
        return NULL;
    }
    table->flags = CFPKG_TOML_FLAG_INLINE | CFPKG_TOML_FLAG_DECLARED;
    p->forbid_newlines++;
    for (;;) {
        skip_ws(p);
        if (at_newline(p)) {
            parser_error(p, p->line, p->column,
                         "newlines are not allowed inside inline tables");
            p->forbid_newlines--;
            cfpkg_toml_free(table);
            return NULL;
        }
        if (parser_peek(p) == '}') {
            parser_advance(p);
            break;
        }
        if (parser_eof(p)) {
            parser_error(p, line, column, "unterminated inline table");
            p->forbid_newlines--;
            cfpkg_toml_free(table);
            return NULL;
        }
        if (!parse_keyval(p, table)) {
            p->forbid_newlines--;
            cfpkg_toml_free(table);
            return NULL;
        }
        skip_ws(p);
        int c = parser_peek(p);
        if (c == ',') {
            parser_advance(p);
            skip_ws(p);
            if (parser_peek(p) == '}') {
                parser_error(p, p->line, p->column,
                             "trailing comma is not allowed in inline tables");
                p->forbid_newlines--;
                cfpkg_toml_free(table);
                return NULL;
            }
            continue;
        }
        if (c == '}') {
            parser_advance(p);
            break;
        }
        if (parser_eof(p)) {
            parser_error(p, line, column, "unterminated inline table");
            p->forbid_newlines--;
            cfpkg_toml_free(table);
            return NULL;
        }
        if (at_newline(p))
            parser_error(p, p->line, p->column,
                         "newlines are not allowed inside inline tables");
        else
            parser_error(p, p->line, p->column,
                         "expected ',' or '}' in inline table");
        p->forbid_newlines--;
        cfpkg_toml_free(table);
        return NULL;
    }
    p->forbid_newlines--;
    return table;
}

static int digit_value(int c, int base) {
    int value = -1;
    if (c >= '0' && c <= '9') value = c - '0';
    else if (c >= 'a' && c <= 'f') value = c - 'a' + 10;
    else if (c >= 'A' && c <= 'F') value = c - 'A' + 10;
    return value >= 0 && value < base ? value : -1;
}

/* Returns 0 on success, -1 on malformed digits/underscores, -2 on overflow. */
static int scan_digits(Parser *p, int base, uint64_t limit, uint64_t *value,
                       int *digit_count, int *first_digit) {
    uint64_t result = 0;
    int count = 0;
    int previous_digit = 0;
    int first = -1;
    for (;;) {
        int c = parser_peek(p);
        int d = digit_value(c, base);
        if (d >= 0) {
            if (result > (limit - (uint64_t)d) / (uint64_t)base) return -2;
            result = result * (uint64_t)base + (uint64_t)d;
            if (first < 0) first = d;
            count++;
            previous_digit = 1;
            parser_advance(p);
            continue;
        }
        if (c == '_') {
            if (!previous_digit || digit_value(parser_peek_at(p, 1), base) < 0)
                return -1;
            previous_digit = 0;
            parser_advance(p);
            continue;
        }
        break;
    }
    if (!count) return -1;
    *value = result;
    *digit_count = count;
    *first_digit = first;
    return 0;
}

static int decimal_digits(Parser *p) {
    if (digit_value(parser_peek(p), 10) < 0) return 0;
    do {
        parser_advance(p);
        if (parser_peek(p) == '_') {
            parser_advance(p);
            if (digit_value(parser_peek(p), 10) < 0) return 0;
        }
    } while (digit_value(parser_peek(p), 10) >= 0);
    return 1;
}

static CfPkgTomlValue *parse_decimal(Parser *p, size_t start, int line, int column) {
    if (parser_peek(p) == '.') {
        parser_advance(p);
        if (!decimal_digits(p)) goto invalid;
    }
    if (parser_peek(p) == 'e' || parser_peek(p) == 'E') {
        parser_advance(p);
        if (parser_peek(p) == '+' || parser_peek(p) == '-') parser_advance(p);
        if (!decimal_digits(p)) goto invalid;
    }
    char text[128], *end;
    if (p->pos - start >= sizeof(text)) goto invalid;
    size_t n = 0;
    for (size_t i = start; i < p->pos; i++)
        if (p->src[i] != '_') text[n++] = p->src[i];
    text[n] = 0;
    double x = strtod(text, &end);
    if (*end || x > 1.7976931348623157e308 || x < -1.7976931348623157e308) goto invalid;
    CfPkgTomlValue *v = value_new(CFPKG_TOML_FLOAT, line, column);
    if (!v) parser_oom(p);
    else v->as.real = x;
    return v;
invalid:
    parser_error(p, line, column, "invalid or out-of-range decimal");
    return NULL;
}

static CfPkgTomlValue *parse_integer(Parser *p) {
    size_t start = p->pos;
    int line = p->line;
    int column = p->column;
    int negative = 0;
    int c = parser_peek(p);
    if (c == '+' || c == '-') {
        negative = c == '-';
        parser_advance(p);
        if (parser_peek(p) == '0') {
            int next = parser_peek_at(p, 1);
            if (next == 'x' || next == 'o' || next == 'b') {
                parser_error(p, p->line, p->column,
                             "prefixed integers cannot have a sign");
                return NULL;
            }
        }
    }
    uint64_t value = 0;
    int digits = 0, first = 0;
    int status;
    if (c != '+' && c != '-' && parser_peek(p) == '0') {
        int prefix = parser_peek_at(p, 1);
        int base = prefix == 'x' ? 16 : prefix == 'o' ? 8 : prefix == 'b' ? 2 : 0;
        if (base) {
            parser_advance(p);
            parser_advance(p);
            status = scan_digits(p, base, (uint64_t)INT64_MAX, &value, &digits,
                                 &first);
            if (status == -2) {
                parser_error(p, line, column, "integer is out of range");
                return NULL;
            }
            if (status < 0) {
                parser_error(p, line, column, "invalid integer");
                return NULL;
            }
            CfPkgTomlValue *v = value_new(CFPKG_TOML_INTEGER, line, column);
            if (!v) {
                parser_oom(p);
                return NULL;
            }
            v->as.integer = (int64_t)value;
            return v;
        }
    }
    uint64_t limit = negative ? ((uint64_t)INT64_MAX + 1u) : (uint64_t)INT64_MAX;
    status = scan_digits(p, 10, limit, &value, &digits, &first);
    if (status == -2) {
        parser_error(p, line, column, "integer is out of range");
        return NULL;
    }
    if (status < 0) {
        parser_error(p, line, column, "invalid integer");
        return NULL;
    }
    if (digits > 1 && first == 0) {
        parser_error(p, line, column, "leading zeros are not allowed in integers");
        return NULL;
    }
    int next = parser_peek(p);
    if (next == '.' || next == 'e' || next == 'E') {
        if (p->decimals) return parse_decimal(p, start, line, column);
        parser_error(p, line, column, "floating-point values are not supported");
        return NULL;
    }
    if (next == ':' || next == '-') {
        parser_error(p, line, column, "date/time values are not supported");
        return NULL;
    }
    CfPkgTomlValue *v = value_new(CFPKG_TOML_INTEGER, line, column);
    if (!v) {
        parser_oom(p);
        return NULL;
    }
    if (negative) {
        if (value == ((uint64_t)INT64_MAX + 1u))
            v->as.integer = INT64_MIN;
        else
            v->as.integer = -(int64_t)value;
    } else {
        v->as.integer = (int64_t)value;
    }
    return v;
}

static CfPkgTomlValue *parse_value_inner(Parser *p) {
    int c = parser_peek(p);
    int line = p->line;
    int column = p->column;
    if (c < 0 || c == '\n' || c == '\r') {
        parser_error(p, line, column, "expected a value");
        return NULL;
    }
    if (c == '"' || c == '\'') return parse_string_value(p);
    if (c == '[') return parse_array(p);
    if (c == '{') return parse_inline_table(p);
    if (c == '+' || c == '-' || (c >= '0' && c <= '9')) return parse_integer(p);
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z')) {
        size_t start = p->pos;
        while (1) {
            int d = parser_peek(p);
            if ((d >= 'A' && d <= 'Z') || (d >= 'a' && d <= 'z')) parser_advance(p);
            else break;
        }
        size_t length = p->pos - start;
        const char *word = p->src + start;
        if (length == 4 && !memcmp(word, "true", 4)) {
            CfPkgTomlValue *v = value_new(CFPKG_TOML_BOOL, line, column);
            if (!v) {
                parser_oom(p);
                return NULL;
            }
            v->as.boolean = 1;
            return v;
        }
        if (length == 5 && !memcmp(word, "false", 5)) {
            CfPkgTomlValue *v = value_new(CFPKG_TOML_BOOL, line, column);
            if (!v) {
                parser_oom(p);
                return NULL;
            }
            v->as.boolean = 0;
            return v;
        }
        if ((length == 3 && !memcmp(word, "inf", 3)) ||
            (length == 3 && !memcmp(word, "nan", 3))) {
            parser_error(p, line, column,
                         "floating-point values are not supported");
            return NULL;
        }
        parser_error(p, line, column, "unknown value '%.*s'",
                     (int)(length > 32 ? 32 : length), word);
        return NULL;
    }
    parser_error(p, line, column, "unexpected character '%c'",
                 c >= 0x20 && c < 0x7F ? c : '?');
    return NULL;
}

static CfPkgTomlValue *parse_value(Parser *p) {
    skip_ws(p);
    if (++p->depth > 128) {
        p->depth--;
        parser_error(p, p->line, p->column, "values are nested too deeply");
        return NULL;
    }
    CfPkgTomlValue *value = parse_value_inner(p);
    p->depth--;
    return value;
}

static int parse_header(Parser *p, CfPkgTomlValue **current) {
    int line = p->line;
    int column = p->column;
    parser_advance(p);
    int array_of_tables = 0;
    if (parser_peek(p) == '[') {
        array_of_tables = 1;
        parser_advance(p);
    }
    KeyPath path;
    if (!parse_key_path(p, &path)) return 0;
    skip_ws(p);
    if (parser_peek(p) != ']') {
        parser_error(p, p->line, p->column, "expected ']' in table header");
        keypath_free(&path);
        return 0;
    }
    parser_advance(p);
    if (array_of_tables) {
        if (parser_peek(p) != ']') {
            parser_error(p, p->line, p->column,
                         "expected ']]' in array-of-tables header");
            keypath_free(&path);
            return 0;
        }
        parser_advance(p);
    }
    CfPkgTomlValue *target = p->root;
    for (size_t i = 0; i + 1 < path.count; i++) {
        CfPkgTomlEntry *entry = table_find(target, path.parts[i], path.lengths[i]);
        if (!entry) {
            CfPkgTomlValue *child = value_new(CFPKG_TOML_TABLE, path.lines[i],
                                              path.columns[i]);
            if (!child) {
                parser_oom(p);
                keypath_free(&path);
                return 0;
            }
            child->flags = CFPKG_TOML_FLAG_IMPLICIT;
            char *key = dup_bytes(path.parts[i], path.lengths[i]);
            if (!key) {
                parser_oom(p);
                cfpkg_toml_free(child);
                keypath_free(&path);
                return 0;
            }
            if (!table_insert_owned(p, target, key, path.lengths[i], child,
                                    path.lines[i], path.columns[i])) {
                keypath_free(&path);
                return 0;
            }
            target = child;
            continue;
        }
        CfPkgTomlValue *value = entry->value;
        if (value->kind == CFPKG_TOML_TABLE) {
            if (value->flags & CFPKG_TOML_FLAG_INLINE) {
                parser_error(p, path.lines[i], path.columns[i],
                             "cannot extend inline table '%.*s'",
                             (int)path.lengths[i], path.parts[i]);
                keypath_free(&path);
                return 0;
            }
            if (value->flags & CFPKG_TOML_FLAG_DOTTED) {
                parser_error(p, path.lines[i], path.columns[i],
                             "cannot extend table '%.*s' defined by a dotted key with a table header",
                             (int)path.lengths[i], path.parts[i]);
                keypath_free(&path);
                return 0;
            }
            target = value;
        } else if (value->kind == CFPKG_TOML_ARRAY &&
                   (value->flags & CFPKG_TOML_FLAG_AOT)) {
            if (!value->as.array.count) {
                parser_error(p, path.lines[i], path.columns[i],
                             "array of tables '%.*s' has no elements",
                             (int)path.lengths[i], path.parts[i]);
                keypath_free(&path);
                return 0;
            }
            target = value->as.array.items[value->as.array.count - 1];
        } else {
            parser_error(p, path.lines[i], path.columns[i],
                         "key '%.*s' is not a table",
                         (int)path.lengths[i], path.parts[i]);
            keypath_free(&path);
            return 0;
        }
    }
    size_t last = path.count - 1;
    CfPkgTomlEntry *entry = table_find(target, path.parts[last], path.lengths[last]);
    if (!array_of_tables) {
        if (!entry) {
            CfPkgTomlValue *child = value_new(CFPKG_TOML_TABLE, line, column);
            if (!child) {
                parser_oom(p);
                keypath_free(&path);
                return 0;
            }
            child->flags = CFPKG_TOML_FLAG_DECLARED;
            char *key = path.parts[last];
            path.parts[last] = NULL;
            if (!table_insert_owned(p, target, key, path.lengths[last], child,
                                    path.lines[last], path.columns[last])) {
                keypath_free(&path);
                return 0;
            }
            *current = child;
        } else {
            CfPkgTomlValue *value = entry->value;
            if (value->kind != CFPKG_TOML_TABLE) {
                parser_error(p, path.lines[last], path.columns[last],
                             "duplicate key '%.*s'",
                             (int)path.lengths[last], path.parts[last]);
                keypath_free(&path);
                return 0;
            }
            if (value->flags & CFPKG_TOML_FLAG_INLINE) {
                parser_error(p, path.lines[last], path.columns[last],
                             "cannot redefine inline table '%.*s'",
                             (int)path.lengths[last], path.parts[last]);
                keypath_free(&path);
                return 0;
            }
            if (value->flags & CFPKG_TOML_FLAG_DECLARED) {
                parser_error(p, path.lines[last], path.columns[last],
                             "duplicate table '%.*s' (previously defined at line %d, column %d)",
                             (int)path.lengths[last], path.parts[last],
                             entry->line, entry->column);
                keypath_free(&path);
                return 0;
            }
            if (value->flags & CFPKG_TOML_FLAG_DOTTED) {
                parser_error(p, path.lines[last], path.columns[last],
                             "cannot redefine table '%.*s' defined by a dotted key",
                             (int)path.lengths[last], path.parts[last]);
                keypath_free(&path);
                return 0;
            }
            value->flags |= CFPKG_TOML_FLAG_DECLARED;
            *current = value;
        }
    } else {
        if (!entry) {
            CfPkgTomlValue *array = value_new(CFPKG_TOML_ARRAY, line, column);
            if (!array) {
                parser_oom(p);
                keypath_free(&path);
                return 0;
            }
            array->flags = CFPKG_TOML_FLAG_AOT;
            CfPkgTomlValue *child = value_new(CFPKG_TOML_TABLE, line, column);
            if (!child) {
                parser_oom(p);
                cfpkg_toml_free(array);
                keypath_free(&path);
                return 0;
            }
            child->flags = CFPKG_TOML_FLAG_DECLARED;
            if (!array_append_owned(p, array, child)) {
                cfpkg_toml_free(array);
                keypath_free(&path);
                return 0;
            }
            char *key = path.parts[last];
            path.parts[last] = NULL;
            if (!table_insert_owned(p, target, key, path.lengths[last], array,
                                    path.lines[last], path.columns[last])) {
                keypath_free(&path);
                return 0;
            }
            *current = child;
        } else {
            CfPkgTomlValue *array = entry->value;
            if (array->kind != CFPKG_TOML_ARRAY ||
                !(array->flags & CFPKG_TOML_FLAG_AOT)) {
                parser_error(p, path.lines[last], path.columns[last],
                             "cannot redefine '%.*s' as an array of tables",
                             (int)path.lengths[last], path.parts[last]);
                keypath_free(&path);
                return 0;
            }
            CfPkgTomlValue *child = value_new(CFPKG_TOML_TABLE, line, column);
            if (!child) {
                parser_oom(p);
                keypath_free(&path);
                return 0;
            }
            child->flags = CFPKG_TOML_FLAG_DECLARED;
            if (!array_append_owned(p, array, child)) {
                keypath_free(&path);
                return 0;
            }
            *current = child;
        }
    }
    keypath_free(&path);
    return 1;
}

static int finish_statement_line(Parser *p) {
    skip_ws(p);
    if (parser_peek(p) == '#') skip_comment(p);
    if (parser_eof(p)) return 1;
    if (at_newline(p)) {
        consume_newline(p);
        return 1;
    }
    parser_error(p, p->line, p->column, "expected newline or end of file");
    return 0;
}

static int parse_document(const char *source, size_t length, CfPkgTomlValue **out,
                          CfPkgTomlError *error, int decimals) {
    if (error) memset(error, 0, sizeof(*error));
    if (!source || !out) return -1;
    Parser p;
    memset(&p, 0, sizeof(p));
    p.decimals = decimals;
    p.src = source;
    p.length = length;
    p.pos = 0;
    p.line = 1;
    p.column = 1;
    p.error = error;
    p.root = value_new(CFPKG_TOML_TABLE, 1, 1);
    if (!p.root) {
        parser_oom(&p);
        return -1;
    }
    p.root->flags = CFPKG_TOML_FLAG_DECLARED;
    CfPkgTomlValue *current = p.root;
    while (!p.failed) {
        if (!skip_ws_newlines_comments(&p)) break;
        if (parser_eof(&p)) break;
        if (parser_peek(&p) == '[') {
            if (!parse_header(&p, &current)) break;
        } else {
            if (!parse_keyval(&p, current)) break;
        }
        if (!finish_statement_line(&p)) break;
    }
    if (p.failed) {
        cfpkg_toml_free(p.root);
        return -1;
    }
    *out = p.root;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Construction API                                                    */
/* ------------------------------------------------------------------ */

int cfpkg_toml_parse(const char *source, size_t length, CfPkgTomlValue **out,
                     CfPkgTomlError *error) {
    return parse_document(source, length, out, error, 0);
}

int cfpkg_toml_parse_config(const char *source, size_t length, CfPkgTomlValue **out,
                            CfPkgTomlError *error) {
    return parse_document(source, length, out, error, 1);
}

CfPkgTomlValue *cfpkg_toml_new_table(void) {
    return value_new(CFPKG_TOML_TABLE, 1, 1);
}

CfPkgTomlValue *cfpkg_toml_new_string(const char *data, size_t length) {
    CfPkgTomlValue *value = value_new(CFPKG_TOML_STRING, 1, 1);
    if (!value) return NULL;
    value->as.string.data = dup_bytes(data ? data : "", length);
    if (!value->as.string.data) {
        free(value);
        return NULL;
    }
    value->as.string.length = length;
    return value;
}

CfPkgTomlValue *cfpkg_toml_new_integer(int64_t integer) {
    CfPkgTomlValue *value = value_new(CFPKG_TOML_INTEGER, 1, 1);
    if (value) value->as.integer = integer;
    return value;
}

CfPkgTomlValue *cfpkg_toml_new_bool(int boolean) {
    CfPkgTomlValue *value = value_new(CFPKG_TOML_BOOL, 1, 1);
    if (value) value->as.boolean = boolean ? 1 : 0;
    return value;
}

CfPkgTomlValue *cfpkg_toml_new_array(void) {
    return value_new(CFPKG_TOML_ARRAY, 1, 1);
}

CfPkgTomlValue *cfpkg_toml_new_aot(void) {
    CfPkgTomlValue *value = value_new(CFPKG_TOML_ARRAY, 1, 1);
    if (value) value->flags = CFPKG_TOML_FLAG_AOT;
    return value;
}

int cfpkg_toml_table_set(CfPkgTomlValue *table, const char *key,
                         CfPkgTomlValue *value) {
    if (!table || table->kind != CFPKG_TOML_TABLE || !key || !value) return -1;
    size_t key_len = strlen(key);
    if (table_find(table, key, key_len)) return -1;
    char *copy = dup_bytes(key, key_len);
    if (!copy) return -1;
    if (table->as.table.count == table->as.table.capacity) {
        size_t cap = table->as.table.capacity ? table->as.table.capacity * 2 : 4;
        if (cap < table->as.table.capacity) {
            free(copy);
            return -1;
        }
        CfPkgTomlEntry *entries = (CfPkgTomlEntry *)realloc(
            table->as.table.entries, cap * sizeof(*entries));
        if (!entries) {
            free(copy);
            return -1;
        }
        table->as.table.entries = entries;
        table->as.table.capacity = cap;
    }
    CfPkgTomlEntry *entry = &table->as.table.entries[table->as.table.count++];
    entry->key = copy;
    entry->key_len = key_len;
    entry->value = value;
    entry->line = value->line;
    entry->column = value->column;
    return 0;
}

int cfpkg_toml_array_append(CfPkgTomlValue *array, CfPkgTomlValue *value) {
    if (!array || array->kind != CFPKG_TOML_ARRAY || !value) return -1;
    if (array->as.array.count == array->as.array.capacity) {
        size_t cap = array->as.array.capacity ? array->as.array.capacity * 2 : 4;
        if (cap < array->as.array.capacity) return -1;
        CfPkgTomlValue **items = (CfPkgTomlValue **)realloc(
            array->as.array.items, cap * sizeof(*items));
        if (!items) return -1;
        array->as.array.items = items;
        array->as.array.capacity = cap;
    }
    array->as.array.items[array->as.array.count++] = value;
    return 0;
}

CfPkgTomlValue *cfpkg_toml_table_get(const CfPkgTomlValue *table,
                                     const char *key) {
    if (!table || table->kind != CFPKG_TOML_TABLE || !key) return NULL;
    CfPkgTomlEntry *entry = table_find(table, key, strlen(key));
    return entry ? entry->value : NULL;
}

const char *cfpkg_toml_table_get_string(const CfPkgTomlValue *table,
                                        const char *key, size_t *length) {
    CfPkgTomlValue *value = cfpkg_toml_table_get(table, key);
    if (!value || value->kind != CFPKG_TOML_STRING) return NULL;
    if (length) *length = value->as.string.length;
    return value->as.string.data;
}

/* ------------------------------------------------------------------ */
/* Canonical writer                                                    */
/* ------------------------------------------------------------------ */

void cfpkg_toml_writer_init(CfPkgTomlWriter *writer) {
    writer->data = NULL;
    writer->length = 0;
    writer->capacity = 0;
    writer->failed = 0;
}

void cfpkg_toml_writer_free(CfPkgTomlWriter *writer) {
    free(writer->data);
    writer->data = NULL;
    writer->length = 0;
    writer->capacity = 0;
    writer->failed = 0;
}

static void w_putn(CfPkgTomlWriter *w, const char *data, size_t length) {
    if (w->failed) return;
    size_t need = w->length + length + 1;
    if (need < w->length || need < length) {
        w->failed = 1;
        return;
    }
    if (need > w->capacity) {
        size_t cap = w->capacity ? w->capacity : 64;
        while (cap < need) {
            if (cap > (size_t)-1 / 2) {
                cap = need;
                break;
            }
            cap *= 2;
        }
        char *buffer = (char *)realloc(w->data, cap);
        if (!buffer) {
            w->failed = 1;
            return;
        }
        w->data = buffer;
        w->capacity = cap;
    }
    if (length) memcpy(w->data + w->length, data, length);
    w->length += length;
    w->data[w->length] = '\0';
}

static void w_puts(CfPkgTomlWriter *w, const char *text) {
    w_putn(w, text, strlen(text));
}

static void w_putc(CfPkgTomlWriter *w, char c) {
    w_putn(w, &c, 1);
}

static void w_sb(CfPkgTomlWriter *w, const StrBuf *sb) {
    if (!sb->data) return;
    w_putn(w, sb->data, sb->length);
}

/* Appends a TOML basic-string literal with escapes into a StrBuf. */
static int append_quoted(StrBuf *out, const char *data, size_t length) {
    if (!sb_putc(out, '"')) return 0;
    for (size_t i = 0; i < length; i++) {
        unsigned char c = (unsigned char)data[i];
        switch (c) {
        case '"': if (!sb_putn(out, "\\\"", 2)) return 0; break;
        case '\\': if (!sb_putn(out, "\\\\", 2)) return 0; break;
        case '\b': if (!sb_putn(out, "\\b", 2)) return 0; break;
        case '\t': if (!sb_putn(out, "\\t", 2)) return 0; break;
        case '\n': if (!sb_putn(out, "\\n", 2)) return 0; break;
        case '\f': if (!sb_putn(out, "\\f", 2)) return 0; break;
        case '\r': if (!sb_putn(out, "\\r", 2)) return 0; break;
        default:
            if (c < 0x20 || c == 0x7F) {
                char esc[7];
                snprintf(esc, sizeof(esc), "\\u%04X", (unsigned)c);
                if (!sb_putn(out, esc, 6)) return 0;
            } else if (!sb_putc(out, (char)c)) {
                return 0;
            }
            break;
        }
    }
    return sb_putc(out, '"');
}

static int append_key_segment(StrBuf *out, const char *key, size_t length) {
    if (key_is_bare(key, length)) return sb_putn(out, key, length);
    return append_quoted(out, key, length);
}

static int append_key_path(StrBuf *path, const char *key, size_t length) {
    if (path->length && !sb_putc(path, '.')) return 0;
    return append_key_segment(path, key, length);
}

static int value_is_aot(const CfPkgTomlValue *value) {
    if (value->kind != CFPKG_TOML_ARRAY) return 0;
    if (!(value->flags & CFPKG_TOML_FLAG_AOT)) return 0;
    if (!value->as.array.count) return 0;
    for (size_t i = 0; i < value->as.array.count; i++)
        if (value->as.array.items[i]->kind != CFPKG_TOML_TABLE) return 0;
    return 1;
}

static void write_inline_table(CfPkgTomlWriter *w, const CfPkgTomlValue *table);

static void write_inline_value(CfPkgTomlWriter *w, const CfPkgTomlValue *value) {
    switch (value->kind) {
    case CFPKG_TOML_STRING: {
        StrBuf sb;
        sb_init(&sb);
        if (!append_quoted(&sb, value->as.string.data, value->as.string.length)) {
            sb_free(&sb);
            w->failed = 1;
            return;
        }
        w_sb(w, &sb);
        sb_free(&sb);
        return;
    }
    case CFPKG_TOML_INTEGER: {
        char buffer[32];
        snprintf(buffer, sizeof(buffer), "%" PRId64, value->as.integer);
        w_puts(w, buffer);
        return;
    }
    case CFPKG_TOML_FLOAT: {
        char buffer[48];
        snprintf(buffer, sizeof(buffer), "%.17g", value->as.real);
        w_puts(w, buffer);
        if (!strpbrk(buffer, ".eE")) w_puts(w, ".0");
        return;
    }
    case CFPKG_TOML_BOOL:
        w_puts(w, value->as.boolean ? "true" : "false");
        return;
    case CFPKG_TOML_ARRAY:
        w_putc(w, '[');
        for (size_t i = 0; i < value->as.array.count; i++) {
            if (i) w_puts(w, ", ");
            write_inline_value(w, value->as.array.items[i]);
        }
        w_putc(w, ']');
        return;
    case CFPKG_TOML_TABLE:
        write_inline_table(w, value);
        return;
    }
    w->failed = 1;
}

static void write_inline_table(CfPkgTomlWriter *w, const CfPkgTomlValue *table) {
    w_putc(w, '{');
    for (size_t i = 0; i < table->as.table.count; i++) {
        const CfPkgTomlEntry *entry = &table->as.table.entries[i];
        if (i) w_puts(w, ", ");
        StrBuf key;
        sb_init(&key);
        if (!append_key_segment(&key, entry->key, entry->key_len)) {
            sb_free(&key);
            w->failed = 1;
            return;
        }
        w_sb(w, &key);
        sb_free(&key);
        w_puts(w, " = ");
        write_inline_value(w, entry->value);
    }
    w_putc(w, '}');
}

static void write_table_body(CfPkgTomlWriter *w, const CfPkgTomlValue *table,
                             StrBuf *path) {
    /* Simple keys first: TOML requires a table's own scalar entries before any
     * subtable headers. */
    for (size_t i = 0; i < table->as.table.count; i++) {
        const CfPkgTomlEntry *entry = &table->as.table.entries[i];
        if (entry->value->kind == CFPKG_TOML_TABLE) continue;
        if (value_is_aot(entry->value)) continue;
        StrBuf key;
        sb_init(&key);
        if (!append_key_segment(&key, entry->key, entry->key_len)) {
            sb_free(&key);
            w->failed = 1;
            return;
        }
        w_sb(w, &key);
        sb_free(&key);
        w_puts(w, " = ");
        write_inline_value(w, entry->value);
        w_putc(w, '\n');
    }
    for (size_t i = 0; i < table->as.table.count; i++) {
        const CfPkgTomlEntry *entry = &table->as.table.entries[i];
        int is_table = entry->value->kind == CFPKG_TOML_TABLE;
        int is_aot = value_is_aot(entry->value);
        if (!is_table && !is_aot) continue;
        size_t saved = path->length;
        if (!append_key_path(path, entry->key, entry->key_len)) {
            w->failed = 1;
            return;
        }
        if (is_table) {
            if (w->length) w_putc(w, '\n');
            w_putc(w, '[');
            w_sb(w, path);
            w_puts(w, "]\n");
            write_table_body(w, entry->value, path);
        } else {
            for (size_t j = 0; j < entry->value->as.array.count; j++) {
                if (w->length) w_putc(w, '\n');
                w_puts(w, "[[");
                w_sb(w, path);
                w_puts(w, "]]\n");
                write_table_body(w, entry->value->as.array.items[j], path);
            }
        }
        path->length = saved;
        if (path->data) path->data[saved] = '\0';
    }
}

int cfpkg_toml_write(const CfPkgTomlValue *root, CfPkgTomlWriter *writer) {
    if (!root || root->kind != CFPKG_TOML_TABLE || !writer) return -1;
    StrBuf path;
    sb_init(&path);
    write_table_body(writer, root, &path);
    sb_free(&path);
    if (writer->failed) return -1;
    if (!writer->data) {
        writer->data = (char *)malloc(1);
        if (!writer->data) return -1;
        writer->data[0] = '\0';
    }
    return 0;
}
