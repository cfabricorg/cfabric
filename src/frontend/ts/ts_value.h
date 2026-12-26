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
    union {
        CfTsAny *box;
        double number;
    } slot; /* a number itself when `numeric` is set, otherwise a box; see cf_ts_slot_box */
    uint32_t index; /* UINT32_MAX for a property that is not an array index. */
    uint16_t flags; /* zero for ordinary enumerable, writable properties */
    uint16_t numeric; /* 1, or 2 in a frozen object */
} CfTsProperty;

enum {
    CF_TS_DENSE_NONE = 0, CF_TS_DENSE_NUMBER = 1, CF_TS_DENSE_BOOL = 2
};

/* Search the first three shapes directly. Further shapes share four
 * buckets indexed by the low bits of the shape, with a full tag check. */
enum { CF_TS_SITE_BUCKETS = 4, CF_TS_SITE_FIXED = 3 };
typedef struct { uint64_t object; uint64_t place; } CfTsSeen;
typedef struct { CfTsSeen bucket[CF_TS_SITE_BUCKETS], fixed[CF_TS_SITE_FIXED]; } CfTsSite;
typedef struct { CfTsSite fields; const CfTsString *key; } CfTsKeySite;

enum { CF_TS_INLINE_ENTRIES = 4 };

typedef struct {
    union {
        CfTsProperty *entries; /* `first` while they fit, then an allocation */
        void *dense_data; /* when dense_kind is set: double[] or unsigned char[] */
    };
    CfTsProperty first[CF_TS_INLINE_ENTRIES]; /* next to the tag in the box: a read touches one place */
    size_t length, capacity;
    size_t *lookup; /* One-based offsets into entries, in a table twice its capacity. */
    bool stale;     /* Reused allocation whose lookup table still holds old entries. */
    unsigned char dense_kind; /* CF_TS_DENSE_* */
    unsigned char file_type;
    unsigned char regexp;
    bool file_url;
    bool error;
    bool frozen;
    bool accessors; /* has or had any */
} CfTsCollection;

struct CfTsAny {
    union {
        uint64_t refs;
        CfTsAny *pending_release;
    } lifetime;
    enum CfTsTag tag;
    /* A number for the keys of an object, their order, which of the values are
     * numbers and whether the entries are in the box. Compiled code compares it
     * together with the tag. Zero when not known, or for other values. */
    uint32_t shape;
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

/* An immortal private buffer in the literal pool. A padded CfTsString
 * containing the source follows this header, then the ASCII class map and
 * compact transitions. A plain literal (width zero) needs only its source. */
typedef struct {
    CfTsAny box;
    uint16_t width;
    unsigned char initial, min_len, first_byte;
    bool anchored, end, fold;
} CfTsRegExp;

typedef struct TsTable TsTable;
typedef CfTsAny *(*TsCallback)(CfTsAny *, CfTsAny *, CfTsAny *);

/* A boxed collection and its header share one allocation, exactly as the linked
 * runtime does, so one free() releases both. The size is an odd number of
 * 64-byte lines: the first holds all a read of the first property needs, and
 * objects allocated in a row spread over all the sets of the cache. */
typedef struct {
    CfTsAny value;
    CfTsCollection collection;
    CfTsAny *events; /* private event data, closure captures or compiled regexp */
    CfTsAny *prototype; /* inherited data properties, excluded from own keys */
    TsCallback callback;
    TsTable *table;
} TsAggregate;

typedef void (*TsPromisePump)(void);
typedef struct {
    CfTsAny value;
    CfTsAny *result;
    bool rejected;
    TsPromisePump pump;
} TsPromise;

CfTsString *cf_ts_new_string(size_t length);
CfTsAny *cf_ts_box_owned_string(CfTsString *string);
void *cf_ts_grow_buffer(void *data, size_t *capacity, size_t unit_size);
void cf_ts_runtime_error(const char *message) __attribute__((noreturn));

#endif
