/* Shared CFabric dynamic object, class, closure, and cell core.
 *
 * Language-agnostic primitives for Python, Lua, Ruby, JS, PHP, and Wren-like
 * frontends:
 *  - CfObjCell: shared mutable 64-bit box for closure-captured variables.
 *  - CfObjClosure: function pointer + captured cell array.
 *  - CfObjClass: name, optional base class pointer (single inheritance), and
 *    insertion-ordered attribute/method dictionary.
 *  - CfObjInstance: class pointer + instance attribute dictionary.
 *
 * Uses open-addressed pointer/string tables so it stays completely
 * self-contained and compiles cleanly via tools/gen_core_unit.py. */
#ifndef CF_RT_OBJ_CORE_H
#define CF_RT_OBJ_CORE_H

typedef struct CfObjCell {
    uint64_t value;
} CfObjCell;

typedef struct CfObjClosure {
    void *fn;
    uint64_t ncells;
    CfObjCell **cells;
} CfObjClosure;

typedef struct CfObjAttrEntry {
    const char *key;
    uint64_t key_hash;
    uint64_t value;
    uint32_t used;
} CfObjAttrEntry;

typedef struct CfObjAttrMap {
    CfObjAttrEntry *entries;
    uint64_t cap;
    uint64_t count;
} CfObjAttrMap;

typedef enum CfDynKind {
    CF_DYN_NONE = 0,
    CF_DYN_BOOL = 1,
    CF_DYN_INT = 2,
    CF_DYN_FLOAT = 3,
    CF_DYN_STR = 4,
    CF_DYN_LIST = 5,
    CF_DYN_DICT = 6,
    CF_DYN_OBJ = 7,
    CF_DYN_CLASS = 8,
    CF_DYN_FN = 9,
    CF_DYN_CLOSURE = 10,
    CF_DYN_CORO = 11
} CfDynKind;

typedef struct CfDynBox {
    uint32_t kind;
    uint32_t reserved;
    uint64_t payload;
} CfDynBox;

typedef struct CfObjClass {
    const char *name;
    struct CfObjClass *base;
    struct CfObjClass **bases;
    uint64_t n_bases;
    struct CfObjClass **mro;
    uint64_t mro_len;
    CfObjAttrMap attrs;
} CfObjClass;

typedef struct CfObjInstance {
    CfObjClass *cls;
    CfObjAttrMap attrs;
} CfObjInstance;

typedef struct CfDictEntry {
    uint64_t key;
    uint64_t val;
    uint64_t hash;
    uint32_t is_str;
    uint32_t used;
} CfDictEntry;

typedef struct CfDict {
    CfDictEntry *entries;
    uint64_t *order; /* indices into entries preserving insertion order */
    uint64_t cap;
    uint64_t count;
} CfDict;

#endif
