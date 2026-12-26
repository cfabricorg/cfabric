/* A sweep runs only at a Python loop backedge, after expression temporaries
 * have died. Values older than the loop include caller temporaries, hidden
 * range bounds and suspended outer loops. Keep them until an enclosing sweep.
 * Containers are owned by their respective runtimes. Track their addresses
 * so that only known objects are dereferenced when tracing untyped words. */
#include "../vec/vec_core.h"
#include "../obj/obj_core.h"

typedef struct BiContainer BiContainer;
struct BiContainer {
    void *ptr;
    uint64_t born;
    int kind, marked;
    BiContainer *next, *pending;
};

static BiContainer **bi_containers;
static BiContainer *bi_pending;

static size_t bi_bucket(uint64_t word) {
    return (word >> 3) & 1023;
}

long long cfrt_bigint_track(uint64_t word, long long kind) {
    if (!word) return 0;
    if (!bi_containers) {
        size_t bytes = 1024 * sizeof(BiContainer *);
        bi_containers = malloc(bytes);
        if (!bi_containers) abort();
        memset(bi_containers, 0, bytes);
    }
    size_t i = bi_bucket(word);
    BiContainer *node = malloc(sizeof(BiContainer));
    if (!node) abort();
    node->ptr = (void *)word;
    node->kind = kind;
    node->born = ++bi_clock;
    node->marked = 0;
    node->next = bi_containers[i];
    bi_containers[i] = node;
    bi_bytes += sizeof(BiContainer);
    return word;
}

long long cfrt_bigint_epoch(void) {
    return bi_clock;
}

/* An inner loop protects its caller. Also sweep on the next enclosing
 * backedge so repeated inner collections cannot starve the outer loop. */
static uint64_t bi_last_sweep;

long long cfrt_bigint_due(uint64_t epoch) {
    return bi_last_sweep > epoch || bi_bytes >= bi_threshold + 65536;
}

static void bi_enqueue(BiContainer *node) {
    if (node->marked) return;
    node->marked = 1;
    node->pending = bi_pending;
    bi_pending = node;
}

long long cfrt_bigint_mark(uint64_t word) {
    if (bi_handle(word)) {
        uint32_t i = (uint32_t)word;
        if (i < bi_used && bi_table[i]) bi_table[i]->marked = 1;
    } else if (word && bi_containers) {
        BiContainer *node = bi_containers[bi_bucket(word)];
        while (node) {
            if ((uint64_t)node->ptr == word) {
                bi_enqueue(node);
                break;
            }
            node = node->next;
        }
    }
    return 0;
}

static void bi_trace(BiContainer *node) {
    uint64_t i;
    if (node->kind == 'v') {
        CfRtVec *v = node->ptr;
        for (i = 0; i < v->len; i++) cfrt_bigint_mark(v->items[i]);
    } else if (node->kind == 'd') {
        CfDict *d = node->ptr;
        for (i = 0; i < d->count; i++) {
            CfDictEntry *e = &d->entries[d->order[i]];
            if (!e->is_str) cfrt_bigint_mark(e->key);
            cfrt_bigint_mark(e->val);
        }
    } else if (node->kind == 'c') {
        CfObjCell *cell = node->ptr;
        cfrt_bigint_mark(cell->value);
    } else if (node->kind == 'f') {
        CfObjClosure *fn = node->ptr;
        for (i = 0; i < fn->ncells; i++) cfrt_bigint_mark((uint64_t)fn->cells[i]);
    } else {
        CfObjInstance *obj = node->ptr;
        CfObjAttrMap *m = &obj->attrs;
        for (i = 0; i < m->cap; i++) {
            if (m->entries[i].used) cfrt_bigint_mark(m->entries[i].value);
        }
    }
}

static void bi_prune_containers(void) {
    if (!bi_containers) return;
    for (size_t i = 0; i < 1024; i++) {
        BiContainer **link = &bi_containers[i];
        while (*link) {
            BiContainer *node = *link;
            if (node->marked) {
                node->marked = 0;
                link = &node->next;
            } else {
                *link = node->next;
                bi_bytes -= sizeof(BiContainer);
                free(node);
            }
        }
    }
}

static void bi_forget_containers(void) {
    bi_prune_containers();
    free(bi_containers);
    bi_containers = 0;
}

long long cfrt_bigint_sweep(uint64_t epoch) {
    if (bi_containers) {
        for (size_t i = 0; i < 1024; i++) {
            BiContainer *node = bi_containers[i];
            while (node) {
                if (node->born <= epoch) bi_enqueue(node);
                node = node->next;
            }
        }
        /* Iteration also handles cyclic lists and dictionaries. */
        while (bi_pending) {
            BiContainer *node = bi_pending;
            bi_pending = node->pending;
            bi_trace(node);
        }
        bi_prune_containers();
    }
    if (bi_capacity) memset(bi_buckets, 0, bi_capacity * sizeof(uint32_t));
    bi_next_free = 0;
    for (uint32_t i = 0; i < bi_used; i++) {
        CfBigInt *b = bi_table[i];
        if (!b) continue;
        if (b->marked || b->born <= epoch) {
            b->marked = 0;
            bi_link(i);
        } else {
            bi_bytes -= b->bytes;
            bi_drop(b);
            bi_table[i] = 0;
        }
    }
    while (bi_used && !bi_table[bi_used - 1]) bi_used--;
    bi_last_sweep = epoch;
    bi_threshold = bi_bytes + bi_bytes / 2;
    return bi_bytes;
}
