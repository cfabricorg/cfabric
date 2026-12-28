#ifndef CF_LSP_JSON_H
#define CF_LSP_JSON_H
#include <stdio.h>
#include <stdbool.h>

typedef struct {
    size_t start, end, next;
} JsonToken;

typedef struct {
    const char *text;
    size_t pos, count, capacity;
    JsonToken *tokens;
} Json;

/* Token 0 is absent; root is 1. next skips the complete subtree. */
bool json_parse(Json *j, const char *text);
void json_free(Json *j);
size_t json_get(const Json *j, size_t object, const char *key);
size_t json_first(const Json *j, size_t array);
size_t json_next(const Json *j, size_t array, size_t item);
char *json_string(const Json *j, size_t token);
bool json_is(const Json *j, size_t token, char kind);
void json_raw(FILE *out, const Json *j, size_t token);
/* Sort object keys recursively and reject duplicates.
 * Preserve array order and scalar spellings in the compact output. */
bool json_sorted(FILE *out, const Json *j, size_t token);
void json_quote(FILE *out, const char *text);
#endif
