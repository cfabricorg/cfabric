/* Minimal TOML subset shared by manifest validation and Cargo import.
 *
 * Supported syntax: tables, arrays of tables, dotted keys, inline tables,
 * arrays, basic/literal/multiline strings, integers and booleans. Floats and
 * datetimes are rejected with a diagnostic. */
#ifndef CFPKG_TOML_H
#define CFPKG_TOML_H

#include <stddef.h>
#include <stdint.h>

typedef enum {
    CFPKG_TOML_TABLE,
    CFPKG_TOML_ARRAY,
    CFPKG_TOML_STRING,
    CFPKG_TOML_INTEGER,
    CFPKG_TOML_BOOL,
    CFPKG_TOML_FLOAT
} CfPkgTomlKind;

typedef struct CfPkgTomlValue CfPkgTomlValue;

typedef struct {
    char *key;
    size_t key_len;
    CfPkgTomlValue *value;
    int line;
    int column;
} CfPkgTomlEntry;

typedef struct {
    int line;
    int column;
    char message[240];
} CfPkgTomlError;

/* Parser metadata stored on tables/arrays. Construction callers can leave
 * these zero; cfpkg_toml_new_aot() sets CFPKG_TOML_FLAG_AOT. */
enum {
    CFPKG_TOML_FLAG_DECLARED = 1u << 0,
    CFPKG_TOML_FLAG_IMPLICIT = 1u << 1,
    CFPKG_TOML_FLAG_DOTTED = 1u << 2,
    CFPKG_TOML_FLAG_INLINE = 1u << 3,
    CFPKG_TOML_FLAG_AOT = 1u << 4
};

struct CfPkgTomlValue {
    CfPkgTomlKind kind;
    int line;
    int column;
    unsigned flags;
    union {
        struct {
            CfPkgTomlEntry *entries;
            size_t count;
            size_t capacity;
        } table;
        struct {
            CfPkgTomlValue **items;
            size_t count;
            size_t capacity;
        } array;
        struct {
            char *data;
            size_t length;
        } string;
        int64_t integer;
        int boolean;
        double real;
    } as;
};

/* Parse a complete TOML document. On success returns 0 and stores the root
 * table in *out. On failure returns -1, fills *error when non-NULL, and leaves
 * *out unchanged. The parser allocates everything with malloc/free. */
int cfpkg_toml_parse(const char *source, size_t length, CfPkgTomlValue **out,
                     CfPkgTomlError *error);
/* Application configs can also opt into finite decimal values. */
int cfpkg_toml_parse_config(const char *source, size_t length, CfPkgTomlValue **out,
                            CfPkgTomlError *error);
void cfpkg_toml_free(CfPkgTomlValue *value);

/* Construction helpers for manifests, importers and tests. */
CfPkgTomlValue *cfpkg_toml_new_table(void);
CfPkgTomlValue *cfpkg_toml_new_string(const char *data, size_t length);
CfPkgTomlValue *cfpkg_toml_new_integer(int64_t integer);
CfPkgTomlValue *cfpkg_toml_new_bool(int boolean);
CfPkgTomlValue *cfpkg_toml_new_array(void);
CfPkgTomlValue *cfpkg_toml_new_aot(void);
/* Takes ownership of key and value on success. Returns 0 on success and -1 on
 * duplicate key or allocation failure; on failure the caller still owns both. */
int cfpkg_toml_table_set(CfPkgTomlValue *table, const char *key,
                         CfPkgTomlValue *value);
/* Takes ownership of value on success. Returns 0 on success, -1 on failure
 * (caller still owns value). */
int cfpkg_toml_array_append(CfPkgTomlValue *array, CfPkgTomlValue *value);
CfPkgTomlValue *cfpkg_toml_table_get(const CfPkgTomlValue *table,
                                     const char *key);
const char *cfpkg_toml_table_get_string(const CfPkgTomlValue *table,
                                        const char *key, size_t *length);

/* Canonical writer. The writer owns its output buffer until freed. */
typedef struct {
    char *data;
    size_t length;
    size_t capacity;
    int failed;
} CfPkgTomlWriter;

void cfpkg_toml_writer_init(CfPkgTomlWriter *writer);
void cfpkg_toml_writer_free(CfPkgTomlWriter *writer);
int cfpkg_toml_write(const CfPkgTomlValue *root, CfPkgTomlWriter *writer);

#endif
