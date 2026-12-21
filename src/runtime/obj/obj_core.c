#include "obj_core.h"

static uint64_t cf_obj_hash_cstr(const char *s) {
    uint64_t h = 14695981039346656037ULL;
    if (!s) return 1u;
    while (*s) {
        h ^= (uint64_t)(unsigned char)*s++;
        h *= 1099511628211ULL;
    }
    return h ? h : 1u;
}

static int cf_obj_str_eq(const char *a, const char *b) {
    if (a == b) return 1;
    if (!a || !b) return 0;
    while (*a && *b) {
        if (*a != *b) return 0;
        a++;
        b++;
    }
    return *a == *b;
}

static char *cf_obj_dup_cstr(const char *s) {
    if (!s) return (char *)0;
    uint64_t n = 0;
    while (s[n]) n++;
    char *copy = (char *)malloc((size_t)n + 1u);
    if (!copy) abort();
    for (uint64_t i = 0; i < n; i++) copy[i] = s[i];
    copy[n] = '\0';
    return copy;
}

static void cf_obj_map_grow(CfObjAttrMap *m) {
    uint64_t ncap = m->cap ? m->cap * 2u : 16u;
    CfObjAttrEntry *ne = (CfObjAttrEntry *)calloc((size_t)ncap, sizeof(CfObjAttrEntry));
    if (!ne) abort();
    uint64_t mask = ncap - 1u;
    for (uint64_t i = 0; i < m->cap; i++) {
        if (!m->entries[i].used) continue;
        uint64_t slot = m->entries[i].key_hash & mask;
        while (ne[slot].used) slot = (slot + 1u) & mask;
        ne[slot] = m->entries[i];
    }
    free(m->entries);
    m->entries = ne;
    m->cap = ncap;
}

static void cf_obj_map_set(CfObjAttrMap *m, const char *key, uint64_t value) {
    uint64_t hash = cf_obj_hash_cstr(key);
    if ((m->count + 1u) * 10u >= m->cap * 7u) cf_obj_map_grow(m);
    uint64_t mask = m->cap - 1u;
    uint64_t slot = hash & mask;
    while (m->entries[slot].used) {
        if (m->entries[slot].key_hash == hash && cf_obj_str_eq(m->entries[slot].key, key)) {
            m->entries[slot].value = value;
            return;
        }
        slot = (slot + 1u) & mask;
    }
    m->entries[slot].key = cf_obj_dup_cstr(key);
    m->entries[slot].key_hash = hash;
    m->entries[slot].value = value;
    m->entries[slot].used = 1u;
    m->count++;
}

static int cf_obj_map_get(const CfObjAttrMap *m, const char *key, uint64_t *out) {
    if (!m->cap) return 0;
    uint64_t hash = cf_obj_hash_cstr(key);
    uint64_t mask = m->cap - 1u;
    uint64_t slot = hash & mask;
    while (m->entries[slot].used) {
        if (m->entries[slot].key_hash == hash && cf_obj_str_eq(m->entries[slot].key, key)) {
            if (out) *out = m->entries[slot].value;
            return 1;
        }
        slot = (slot + 1u) & mask;
    }
    return 0;
}

/* --- Cells & Closures ---------------------------------------------------- */

void *cfrt_cell_new(uint64_t init_value) {
    CfObjCell *c = (CfObjCell *)malloc(sizeof(CfObjCell));
    if (!c) abort();
    c->value = init_value;
    return c;
}

uint64_t cfrt_cell_get(void *cell) {
    CfObjCell *c = (CfObjCell *)cell;
    return c ? c->value : 0u;
}

void cfrt_cell_set(void *cell, uint64_t value) {
    CfObjCell *c = (CfObjCell *)cell;
    if (!c) abort();
    c->value = value;
}

void *cfrt_closure_new(void *fn_ptr, uint64_t ncells) {
    CfObjClosure *cl = (CfObjClosure *)calloc(1, sizeof(CfObjClosure));
    if (!cl) abort();
    cl->fn = fn_ptr;
    cl->ncells = ncells;
    if (ncells > 0) {
        cl->cells = (CfObjCell **)calloc((size_t)ncells, sizeof(CfObjCell *));
        if (!cl->cells) abort();
    }
    return cl;
}

void cfrt_closure_set_cell(void *closure, uint64_t index, void *cell) {
    CfObjClosure *cl = (CfObjClosure *)closure;
    if (!cl || index >= cl->ncells) abort();
    cl->cells[index] = (CfObjCell *)cell;
}

void *cfrt_closure_get_cell(void *closure, uint64_t index) {
    CfObjClosure *cl = (CfObjClosure *)closure;
    if (!cl || index >= cl->ncells) return (void *)0;
    return cl->cells[index];
}

void *cfrt_closure_fn(void *closure) {
    CfObjClosure *cl = (CfObjClosure *)closure;
    return cl ? cl->fn : (void *)0;
}

/* --- Classes & Instances ------------------------------------------------- */

static void cf_obj_build_mro(CfObjClass *cls) {
    /* Simplified C3 linearization: cls, followed by unique ancestors from each
     * base's MRO in left-to-right order (preserving diamond base at the end). */
    uint64_t cap = 8u;
    uint64_t len = 0u;
    CfObjClass **mro = (CfObjClass **)calloc((size_t)cap, sizeof(CfObjClass *));
    if (!mro) abort();
    mro[len++] = cls;
    for (uint64_t bi = 0; bi < cls->n_bases; bi++) {
        CfObjClass *b = cls->bases[bi];
        if (!b) continue;
        if (b->mro && b->mro_len > 0) {
            for (uint64_t mi = 0; mi < b->mro_len; mi++) {
                CfObjClass *cand = b->mro[mi];
                int dup = 0;
                for (uint64_t k = 0; k < len; k++) {
                    if (mro[k] == cand) { dup = 1; break; }
                }
                /* If cand also appears later inside another base's tail, defer it */
                if (!dup) {
                    for (uint64_t bj = bi + 1; bj < cls->n_bases && !dup; bj++) {
                        CfObjClass *b2 = cls->bases[bj];
                        if (!b2 || !b2->mro) continue;
                        for (uint64_t mj = 1; mj < b2->mro_len; mj++) {
                            if (b2->mro[mj] == cand) { dup = 1; break; }
                        }
                    }
                }
                if (!dup) {
                    if (len == cap) {
                        cap *= 2u;
                        mro = (CfObjClass **)realloc(mro, (size_t)cap * sizeof(CfObjClass *));
                        if (!mro) abort();
                    }
                    mro[len++] = cand;
                }
            }
        }
    }
    /* Second pass: append any deferred shared diamond ancestors in order */
    for (uint64_t bi = 0; bi < cls->n_bases; bi++) {
        CfObjClass *b = cls->bases[bi];
        if (!b || !b->mro) continue;
        for (uint64_t mi = 0; mi < b->mro_len; mi++) {
            CfObjClass *cand = b->mro[mi];
            int dup = 0;
            for (uint64_t k = 0; k < len; k++) {
                if (mro[k] == cand) { dup = 1; break; }
            }
            if (!dup) {
                if (len == cap) {
                    cap *= 2u;
                    mro = (CfObjClass **)realloc(mro, (size_t)cap * sizeof(CfObjClass *));
                    if (!mro) abort();
                }
                mro[len++] = cand;
            }
        }
    }
    cls->mro = mro;
    cls->mro_len = len;
}

void *cfrt_class_new(const char *name, void *base_cls) {
    CfObjClass *cls = (CfObjClass *)calloc(1, sizeof(CfObjClass));
    if (!cls) abort();
    cls->name = cf_obj_dup_cstr(name);
    cls->base = (CfObjClass *)base_cls;
    if (base_cls) {
        cls->bases = (CfObjClass **)calloc(1, sizeof(CfObjClass *));
        if (!cls->bases) abort();
        cls->bases[0] = (CfObjClass *)base_cls;
        cls->n_bases = 1u;
    }
    cf_obj_build_mro(cls);
    return cls;
}

void *cfrt_class_new_multi(const char *name, void *bases_ptr, uint64_t n_bases) {
    CfObjClass *cls = (CfObjClass *)calloc(1, sizeof(CfObjClass));
    if (!cls) abort();
    cls->name = cf_obj_dup_cstr(name);
    if (bases_ptr && n_bases > 0) {
        CfObjClass **src = (CfObjClass **)bases_ptr;
        cls->bases = (CfObjClass **)calloc((size_t)n_bases, sizeof(CfObjClass *));
        if (!cls->bases) abort();
        for (uint64_t i = 0; i < n_bases; i++) cls->bases[i] = src[i];
        cls->n_bases = n_bases;
        cls->base = src[0];
    }
    cf_obj_build_mro(cls);
    return cls;
}

void cfrt_class_set_attr(void *cls_ptr, const char *key, uint64_t value) {
    CfObjClass *cls = (CfObjClass *)cls_ptr;
    if (!cls || !key) abort();
    cf_obj_map_set(&cls->attrs, key, value);
}

uint64_t cfrt_class_get_attr(void *cls_ptr, const char *key) {
    CfObjClass *cls = (CfObjClass *)cls_ptr;
    if (!cls || !key) return 0u;
    uint64_t val = 0u;
    if (cls->mro && cls->mro_len > 0) {
        for (uint64_t i = 0; i < cls->mro_len; i++) {
            if (cf_obj_map_get(&cls->mro[i]->attrs, key, &val)) return val;
        }
        return 0u;
    }
    while (cls) {
        if (cf_obj_map_get(&cls->attrs, key, &val)) return val;
        cls = cls->base;
    }
    return 0u;
}

const char *cfrt_class_name(void *cls_ptr) {
    CfObjClass *cls = (CfObjClass *)cls_ptr;
    return cls && cls->name ? cls->name : "";
}

uint64_t cfrt_class_issubclass(void *cls_ptr, void *target_ptr) {
    CfObjClass *cls = (CfObjClass *)cls_ptr;
    CfObjClass *target = (CfObjClass *)target_ptr;
    if (!cls || !target) return 0u;
    if (cls->mro && cls->mro_len > 0) {
        for (uint64_t i = 0; i < cls->mro_len; i++) {
            if (cls->mro[i] == target) return 1u;
        }
        return 0u;
    }
    while (cls) {
        if (cls == target) return 1u;
        cls = cls->base;
    }
    return 0u;
}

void *cfrt_class_base(void *cls_ptr) {
    CfObjClass *cls = (CfObjClass *)cls_ptr;
    return cls ? cls->base : (void *)0;
}

void *cfrt_obj_new(void *cls_ptr) {
    CfObjInstance *inst = (CfObjInstance *)calloc(1, sizeof(CfObjInstance));
    if (!inst) abort();
    inst->cls = (CfObjClass *)cls_ptr;
    return inst;
}

void *cfrt_obj_class(void *obj_ptr) {
    CfObjInstance *inst = (CfObjInstance *)obj_ptr;
    return inst ? inst->cls : (void *)0;
}

uint64_t cfrt_obj_isinstance(void *obj_ptr, void *cls_ptr) {
    CfObjInstance *inst = (CfObjInstance *)obj_ptr;
    return inst ? cfrt_class_issubclass(inst->cls, cls_ptr) : 0u;
}

uint64_t cfrt_obj_has_attr(void *obj_ptr, const char *key) {
    CfObjInstance *inst = (CfObjInstance *)obj_ptr;
    if (!inst || !key) return 0u;
    uint64_t val = 0u;
    if (cf_obj_map_get(&inst->attrs, key, &val)) return 1u;
    CfObjClass *cls = inst->cls;
    if (cls && cls->mro && cls->mro_len > 0) {
        for (uint64_t i = 0; i < cls->mro_len; i++) {
            if (cf_obj_map_get(&cls->mro[i]->attrs, key, &val)) return 1u;
        }
        return 0u;
    }
    while (cls) {
        if (cf_obj_map_get(&cls->attrs, key, &val)) return 1u;
        cls = cls->base;
    }
    return 0u;
}

void cfrt_obj_del_attr(void *obj_ptr, const char *key) {
    CfObjInstance *inst = (CfObjInstance *)obj_ptr;
    if (!inst || !key || !inst->attrs.cap) return;
    uint64_t h = cf_obj_hash_cstr(key);
    uint64_t mask = inst->attrs.cap - 1u;
    uint64_t slot = h & mask;
    while (inst->attrs.entries[slot].used) {
        if (inst->attrs.entries[slot].key_hash == h &&
            cf_obj_str_eq(inst->attrs.entries[slot].key, key)) {
            inst->attrs.entries[slot].used = 2u; /* tombstone */
            inst->attrs.entries[slot].key = (const char *)0;
            inst->attrs.entries[slot].value = 0u;
            if (inst->attrs.count > 0u) inst->attrs.count--;
            return;
        }
        slot = (slot + 1u) & mask;
    }
}

void *cfrt_dyn_box(uint64_t kind, uint64_t payload) {
    CfDynBox *b = (CfDynBox *)calloc(1, sizeof(CfDynBox));
    if (!b) abort();
    b->kind = (uint32_t)kind;
    b->payload = payload;
    return b;
}

uint64_t cfrt_dyn_kind(void *box_ptr) {
    CfDynBox *b = (CfDynBox *)box_ptr;
    return b ? (uint64_t)b->kind : 0u;
}

uint64_t cfrt_dyn_unbox(void *box_ptr) {
    CfDynBox *b = (CfDynBox *)box_ptr;
    return b ? b->payload : 0u;
}

void cfrt_obj_set_attr(void *obj_ptr, const char *key, uint64_t value) {
    CfObjInstance *inst = (CfObjInstance *)obj_ptr;
    if (!inst || !key) abort();
    cf_obj_map_set(&inst->attrs, key, value);
}

uint64_t cfrt_obj_get_attr(void *obj_ptr, const char *key) {
    CfObjInstance *inst = (CfObjInstance *)obj_ptr;
    if (!inst || !key) return 0u;
    uint64_t val = 0u;
    if (cf_obj_map_get(&inst->attrs, key, &val)) return val;
    return cfrt_class_get_attr(inst->cls, key);
}

/* --- Insertion-ordered 64-bit dict (int/str keys via tag) ---------------- */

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

static uint64_t cf_dict_hash_u64(uint64_t x) {
    x ^= x >> 30;
    x *= 0xbf58476d1ce4e5b9ULL;
    x ^= x >> 27;
    x *= 0x94d049bb133111ebULL;
    x ^= x >> 31;
    return x ? x : 1u;
}

static uint64_t cf_dict_hash_key(uint64_t key, uint32_t is_str) {
    return is_str ? cf_obj_hash_cstr((const char *)key) : cf_dict_hash_u64(key);
}

static int cf_dict_key_eq(const CfDictEntry *e, uint64_t key, uint32_t is_str) {
    if (e->is_str != is_str) return 0;
    return is_str ? cf_obj_str_eq((const char *)e->key, (const char *)key) : (e->key == key);
}

static void cf_dict_grow(CfDict *d) {
    uint64_t ncap = d->cap ? d->cap * 2u : 16u;
    CfDictEntry *ne = (CfDictEntry *)calloc((size_t)ncap, sizeof(CfDictEntry));
    uint64_t *norder = (uint64_t *)calloc((size_t)ncap, sizeof(uint64_t));
    if (!ne || !norder) abort();
    uint64_t mask = ncap - 1u;
    uint64_t out_n = 0;
    for (uint64_t i = 0; i < d->count; i++) {
        CfDictEntry ent = d->entries[d->order[i]];
        uint64_t slot = ent.hash & mask;
        while (ne[slot].used) slot = (slot + 1u) & mask;
        ne[slot] = ent;
        norder[out_n++] = slot;
    }
    free(d->entries);
    free(d->order);
    d->entries = ne;
    d->order = norder;
    d->cap = ncap;
}

void *cfrt_dict_new(void) {
    CfDict *d = (CfDict *)calloc(1, sizeof(CfDict));
    if (!d) abort();
    return d;
}

uint64_t cfrt_dict_len(void *dict_ptr) {
    CfDict *d = (CfDict *)dict_ptr;
    return d ? d->count : 0u;
}

void cfrt_dict_set(void *dict_ptr, uint64_t key, uint64_t val, uint64_t is_str) {
    CfDict *d = (CfDict *)dict_ptr;
    if (!d) abort();
    if ((d->count + 1u) * 10u >= d->cap * 7u) cf_dict_grow(d);
    uint32_t sflag = is_str ? 1u : 0u;
    uint64_t hash = cf_dict_hash_key(key, sflag);
    uint64_t mask = d->cap - 1u;
    uint64_t slot = hash & mask;
    while (d->entries[slot].used) {
        if (d->entries[slot].hash == hash && cf_dict_key_eq(&d->entries[slot], key, sflag)) {
            d->entries[slot].val = val;
            return;
        }
        slot = (slot + 1u) & mask;
    }
    d->entries[slot].key = sflag ? (uint64_t)cf_obj_dup_cstr((const char *)key) : key;
    d->entries[slot].val = val;
    d->entries[slot].hash = hash;
    d->entries[slot].is_str = sflag;
    d->entries[slot].used = 1u;
    d->order[d->count++] = slot;
}

uint64_t cfrt_dict_get(void *dict_ptr, uint64_t key, uint64_t is_str, uint64_t def_val) {
    CfDict *d = (CfDict *)dict_ptr;
    if (!d || !d->cap) return def_val;
    uint32_t sflag = is_str ? 1u : 0u;
    uint64_t hash = cf_dict_hash_key(key, sflag);
    uint64_t mask = d->cap - 1u;
    uint64_t slot = hash & mask;
    while (d->entries[slot].used) {
        if (d->entries[slot].hash == hash && cf_dict_key_eq(&d->entries[slot], key, sflag))
            return d->entries[slot].val;
        slot = (slot + 1u) & mask;
    }
    return def_val;
}

uint64_t cfrt_dict_has(void *dict_ptr, uint64_t key, uint64_t is_str) {
    CfDict *d = (CfDict *)dict_ptr;
    if (!d || !d->cap) return 0u;
    uint32_t sflag = is_str ? 1u : 0u;
    uint64_t hash = cf_dict_hash_key(key, sflag);
    uint64_t mask = d->cap - 1u;
    uint64_t slot = hash & mask;
    while (d->entries[slot].used) {
        if (d->entries[slot].hash == hash && cf_dict_key_eq(&d->entries[slot], key, sflag))
            return 1u;
        slot = (slot + 1u) & mask;
    }
    return 0u;
}

uint64_t cfrt_dict_key_at(void *dict_ptr, uint64_t index) {
    CfDict *d = (CfDict *)dict_ptr;
    if (!d || index >= d->count) return 0u;
    return d->entries[d->order[index]].key;
}

uint64_t cfrt_dict_val_at(void *dict_ptr, uint64_t index) {
    CfDict *d = (CfDict *)dict_ptr;
    if (!d || index >= d->count) return 0u;
    return d->entries[d->order[index]].val;
}

uint64_t cfrt_dict_del(void *dict_ptr, uint64_t key, uint64_t is_str) {
    CfDict *d = (CfDict *)dict_ptr;
    if (!d || !d->cap || !d->count) return 0u;
    uint32_t sflag = is_str ? 1u : 0u;
    uint64_t hash = cf_dict_hash_key(key, sflag);
    uint64_t mask = d->cap - 1u;
    uint64_t slot = hash & mask;
    while (d->entries[slot].used) {
        if (d->entries[slot].hash == hash && cf_dict_key_eq(&d->entries[slot], key, sflag)) {
            d->entries[slot].used = 2u; /* tombstone */
            d->entries[slot].key = 0u;
            d->entries[slot].val = 0u;
            for (uint64_t i = 0; i < d->count; i++) {
                if (d->order[i] == slot) {
                    for (uint64_t j = i + 1u; j < d->count; j++) d->order[j - 1u] = d->order[j];
                    d->count--;
                    break;
                }
            }
            return 1u;
        }
        slot = (slot + 1u) & mask;
    }
    return 0u;
}

uint64_t cfrt_dict_pop(void *dict_ptr, uint64_t key, uint64_t is_str, uint64_t def_val) {
    CfDict *d = (CfDict *)dict_ptr;
    if (!d || !d->cap || !d->count) return def_val;
    uint64_t val = cfrt_dict_get(dict_ptr, key, is_str, def_val);
    (void)cfrt_dict_del(dict_ptr, key, is_str);
    return val;
}

void cfrt_dict_update(void *dst_ptr, void *src_ptr) {
    CfDict *src = (CfDict *)src_ptr;
    if (!dst_ptr || !src) return;
    for (uint64_t i = 0; i < src->count; i++) {
        CfDictEntry *e = &src->entries[src->order[i]];
        cfrt_dict_set(dst_ptr, e->key, e->val, (uint64_t)e->is_str);
    }
}

uint64_t cfrt_dict_setdefault(void *dict_ptr, uint64_t key, uint64_t is_str, uint64_t def_val) {
    if (cfrt_dict_has(dict_ptr, key, is_str))
        return cfrt_dict_get(dict_ptr, key, is_str, def_val);
    cfrt_dict_set(dict_ptr, key, def_val, is_str);
    return def_val;
}
