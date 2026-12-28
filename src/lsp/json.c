#include "json.h"
#include <ctype.h>
#include <stdlib.h>
#include <string.h>

static void space(Json *j) {
    while (j->text[j->pos] && strchr(" \r\n\t", j->text[j->pos])) j->pos++;
}

static int hex(unsigned char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool unit(const char **p, unsigned *n) {
    *n = 0;
    for (int i = 0; i < 4; i++) {
        int d = hex((unsigned char)**p);
        if (d < 0) return false;
        *n = *n * 16 + (unsigned)d;
        ++*p;
    }
    return true;
}

/* Validate and optionally decode a JSON string. Output never exceeds input. */
static const char *string(const char *p, char *out) {
    if (*p++ != '"') return NULL;
    while (*p && *p != '"') {
        unsigned c = (unsigned char)*p++;
        if (c < 32) return NULL;
        if (c != '\\') {
            if (out) *out++ = (char)c;
            continue;
        }
        if (!*p) return NULL;
        c = (unsigned char)*p++;
        if (c == 'u') {
            if (!unit(&p, &c)) return NULL;
            if (c >= 0xd800 && c <= 0xdbff) {
                unsigned low;
                if (*p++ != '\\' || *p++ != 'u' || !unit(&p, &low) ||
                    low < 0xdc00 || low > 0xdfff) return NULL;
                c = 0x10000 + ((c - 0xd800) << 10) + low - 0xdc00;
            } else if (c >= 0xdc00 && c <= 0xdfff) return NULL;
            if (out) {
                /* C frontend strings cannot represent embedded NUL. */
                if (!c) return NULL;
                if (c < 0x80) *out++ = (char)c;
                else {
                    if (c >= 0x10000) *out++ = (char)(0xf0 | (c >> 18));
                    if (c >= 0x800) *out++ = (char)((c >= 0x10000 ? 0x80 : 0xe0) | ((c >> 12) & 63));
                    *out++ = (char)((c >= 0x800 ? 0x80 : 0xc0) | ((c >> 6) & 63));
                    *out++ = (char)(0x80 | (c & 63));
                }
            }
        } else {
            const char *esc = "\"\\/bfnrt";
            const char *decoded = "\"\\/\b\f\n\r\t";
            const char *at = strchr(esc, (int)c);
            if (!at) return NULL;
            if (out) *out++ = decoded[at - esc];
        }
    }
    if (*p != '"') return NULL;
    if (out) *out = 0;
    return p + 1;
}

static bool digit(char c) { return c >= '0' && c <= '9'; }

static size_t value(Json *j, unsigned depth) {
    space(j);
    if (depth > 64 || j->count >= 524288) return 0;
    if (j->count >= j->capacity) {
        size_t cap = j->capacity ? j->capacity * 2 : 128;
        JsonToken *tokens = realloc(j->tokens, cap * sizeof(*tokens));
        if (!tokens) return 0;
        j->tokens = tokens;
        j->capacity = cap;
    }
    size_t i = j->count++, start = j->pos;
    char c = j->text[j->pos];
    if (c == '{' || c == '[') {
        char end = c == '{' ? '}' : ']';
        j->pos++;
        space(j);
        if (j->text[j->pos] != end) for (;;) {
            if (c == '{') {
                if (j->text[j->pos] != '"' || !value(j, depth + 1)) return 0;
                space(j);
                if (j->text[j->pos++] != ':') return 0;
            }
            if (!value(j, depth + 1)) return 0;
            space(j);
            if (j->text[j->pos] != ',') break;
            j->pos++;
            space(j);
        }
        if (j->text[j->pos++] != end) return 0;
    } else {
        const char *p = j->text + start;
        if (c == '"') p = string(p, NULL);
        else if (!strncmp(p, "true", 4)) p += 4;
        else if (!strncmp(p, "false", 5)) p += 5;
        else if (!strncmp(p, "null", 4)) p += 4;
        else {
            if (*p == '-') p++;
            if (!digit(*p)) return 0;
            if (*p++ != '0') while (digit(*p)) p++;
            if (*p == '.') {
                if (!digit(*++p)) return 0;
                while (digit(*p)) p++;
            }
            if (*p == 'e' || *p == 'E') {
                p++;
                if (*p == '+' || *p == '-') p++;
                if (!digit(*p)) return 0;
                while (digit(*p)) p++;
            }
        }
        if (!p) return 0;
        j->pos = (size_t)(p - j->text);
    }
    j->tokens[i] = (JsonToken){start, j->pos, j->count};
    return i;
}

bool json_parse(Json *j, const char *text) {
    *j = (Json){.text = text, .count = 1};
    if (!value(j, 0)) { json_free(j); return false; }
    space(j);
    if (text[j->pos]) { json_free(j); return false; }
    return true;
}

void json_free(Json *j) { free(j->tokens); *j = (Json){0}; }

bool json_is(const Json *j, size_t token, char kind) {
    return token && token < j->count && j->text[j->tokens[token].start] == kind;
}

char *json_string(const Json *j, size_t token) {
    if (!json_is(j, token, '"')) return NULL;
    JsonToken t = j->tokens[token];
    char *result = malloc(t.end - t.start);
    if (result && !string(j->text + t.start, result)) {
        free(result);
        result = NULL;
    }
    return result;
}

size_t json_get(const Json *j, size_t object, const char *key) {
    if (!json_is(j, object, '{')) return 0;
    for (size_t i = object + 1; i < j->tokens[object].next;) {
        char *name = json_string(j, i);
        bool match = name && !strcmp(name, key);
        free(name);
        i++;
        if (match) return i;
        i = j->tokens[i].next;
    }
    return 0;
}

size_t json_first(const Json *j, size_t array) {
    return json_is(j, array, '[') && array + 1 < j->tokens[array].next ? array + 1 : 0;
}

size_t json_next(const Json *j, size_t array, size_t item) {
    size_t next = j->tokens[item].next;
    return next < j->tokens[array].next ? next : 0;
}

void json_raw(FILE *out, const Json *j, size_t token) {
    if (!token) fputs("null", out);
    else {
        JsonToken t = j->tokens[token];
        fwrite(j->text + t.start, 1, t.end - t.start, out);
    }
}

void json_quote(FILE *out, const char *text) {
    fputc('"', out);
    for (const unsigned char *p = (const unsigned char *)text; *p; p++) {
        if (*p == '"' || *p == '\\') fprintf(out, "\\%c", *p);
        else if (*p < 32) fprintf(out, "\\u%04x", (unsigned)*p);
        else fputc(*p, out);
    }
    fputc('"', out);
}

typedef struct {
    char *key;
    size_t index;
} JsonMember;

static int json_compare_members(const void *left, const void *right) {
    const JsonMember *a = left, *b = right;
    int order = strcmp(a->key, b->key);
    if (order) return order;
    return (a->index > b->index) - (a->index < b->index);
}

bool json_sorted(FILE *out, const Json *j, size_t token) {
    if (!token || token >= j->count) return false;
    if (json_is(j, token, '[')) {
        fputc('[', out);
        for (size_t i = json_first(j, token); i; i = json_next(j, token, i)) {
            if (i != token + 1) fputc(',', out);
            if (!json_sorted(out, j, i)) return false;
        }
        fputc(']', out);
    } else if (json_is(j, token, '{')) {
        size_t end = j->tokens[token].next, count = 0;
        for (size_t i = token + 1; i < end; i = j->tokens[i + 1].next) count++;
        JsonMember *members = count ? calloc(count, sizeof(JsonMember)) : NULL;
        if (count && !members) return false;
        size_t n = 0;
        for (size_t i = token + 1; i < end; i = j->tokens[i + 1].next) {
            char *key = json_string(j, i);
            if (!key) break;
            members[n++] = (JsonMember){key, i};
        }
        bool ok = n == count;
        if (ok && n > 1) qsort(members, n, sizeof(JsonMember), json_compare_members);
        fputc('{', out);
        for (size_t i = 0; ok && i < n; i++) {
            if (i && !strcmp(members[i-1].key, members[i].key)) {
                ok = false;
                break;
            }
            if (i) fputc(',', out);
            json_quote(out, members[i].key);
            fputc(':', out);
            ok = json_sorted(out, j, members[i].index + 1);
        }
        for (size_t i = 0; i < n; i++) free(members[i].key);
        free(members);
        if (!ok) return false;
        fputc('}', out);
    } else json_raw(out, j, token);
    return !ferror(out);
}
