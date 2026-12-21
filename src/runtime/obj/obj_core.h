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

typedef struct CfObjClass {
    const char *name;
    struct CfObjClass *base;
    CfObjAttrMap attrs;
} CfObjClass;

typedef struct CfObjInstance {
    CfObjClass *cls;
    CfObjAttrMap attrs;
} CfObjInstance;

#endif
