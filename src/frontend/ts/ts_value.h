#ifndef CF_TS_VALUE_H
#define CF_TS_VALUE_H

#include "ts_runtime.h"

enum CfTsTag {
    CF_TS_UNDEFINED, CF_TS_NULL, CF_TS_BOOLEAN, CF_TS_NUMBER, CF_TS_STRING, CF_TS_ARRAY, CF_TS_OBJECT,
    CF_TS_BUFFER, /* as.byte_length bytes immediately after the box */
    CF_TS_BIGINT, CF_TS_PROMISE,
};

enum {
    CF_TS_HIDDEN = 1, CF_TS_READONLY = 2, CF_TS_FIXED = 4, CF_TS_ACCESSOR = 8
};

typedef struct {
    CfTsString *key;
    CfTsAny *value;
    uint32_t index; /* UINT32_MAX for a property that is not an array index. */
    uint32_t flags; /* zero for ordinary enumerable, writable properties */
} CfTsProperty;

enum {
    CF_TS_DENSE_NONE = 0, CF_TS_DENSE_NUMBER = 1, CF_TS_DENSE_BOOL = 2
};

typedef struct {
    size_t length, capacity;
    CfTsProperty *entries;
    size_t *lookup; /* One-based offsets into entries, in a table twice its capacity. */
    bool stale;     /* Reused allocation whose lookup table still holds old entries. */
    unsigned char dense_kind; /* CF_TS_DENSE_*; when nonzero, entries is unused and dense_data holds elements. */
    void *dense_data;         /* double[] for CF_TS_DENSE_NUMBER, unsigned char[] for CF_TS_DENSE_BOOL. */
} CfTsCollection;

struct CfTsAny {
    union {
        uint64_t refs;
        CfTsAny *pending_release;
    } lifetime;
    enum CfTsTag tag;
    uint32_t accessors; /* an object that has or had any; compiled code tests it with the tag */
    union {
        bool boolean;
        double number;
        CfTsString *string;
        CfTsCollection *collection;
        size_t byte_length;
    } as;
};

/* One allocation, with little-endian magnitude limbs. A zero has no
 * significant limbs and never carries a sign. Literal boxes have refs=0. */
typedef struct {
    CfTsAny box;
    uint32_t length, negative, capacity;
    uint32_t words[];
} CfTsBigInt;

typedef struct TsTable TsTable;
typedef CfTsAny *(*TsCallback)(CfTsAny *, CfTsAny *, CfTsAny *);

/* A boxed collection and its header share one allocation, exactly as the linked
 * runtime does, so one free() releases both. */
typedef struct {
    CfTsAny value;
    CfTsCollection collection;
    CfTsAny *events; /* private, owned by a buffered event source */
    CfTsAny *prototype; /* inherited data properties, excluded from own keys */
    TsCallback callback;
    TsTable *table;
    unsigned char file_type;
    unsigned char regexp;
    bool file_url;
    bool error;
    bool frozen;
} TsAggregate;

typedef struct {
    CfTsAny value;
    CfTsAny *result;
    bool rejected;
} TsPromise;

CfTsString *cf_ts_new_string(size_t length);
CfTsAny *cf_ts_box_owned_string(CfTsString *string);
void *cf_ts_grow_buffer(void *data, size_t *capacity, size_t unit_size);
void cf_ts_runtime_error(const char *message) __attribute__((noreturn));

#endif
