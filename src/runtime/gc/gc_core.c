/* Shared CFabric tracing GC core.
 *
 * This unit owns the heap and the precise non-moving mark-and-sweep pass;
 * language runtimes provide only trace, cleanup and root-scan hooks. The heap
 * layout and the inline allocation fast path live in gc_core.h, generated into
 * src/ir/gc_core_header.inc so frontends can share the same ABI without a
 * runtime library. */

#include "gc_core.h"

static CfGcHeap *cf_gc_heap_of(void *heap) {
    return (CfGcHeap *)heap;
}

static void cf_gc_push_mark(CfGcHeap *h, CfGcHeader *obj) {
    if (h->mark_top == h->mark_cap) {
        size_t ncap = h->mark_cap ? h->mark_cap * 2u : 64u;
        CfGcHeader **next = (CfGcHeader **)realloc(h->mark_stack,
                                                   ncap * sizeof(CfGcHeader *));
        if (!next) abort();
        h->mark_stack = next;
        h->mark_cap = ncap;
    }
    h->mark_stack[h->mark_top++] = obj;
}

void *cfrt_gc_init(void) {
    CfGcHeap *h = (CfGcHeap *)calloc(1u, sizeof(CfGcHeap));
    if (!h) abort();
    h->threshold = 1024u * 1024u;
    return h;
}

void cfrt_gc_set_trace(void *heap, void *trace_fn, void *cleanup_fn, void *ctx) {
    CfGcHeap *h = cf_gc_heap_of(heap);
    if (!h) return;
    h->trace = (CfGcTraceFn)trace_fn;
    h->cleanup = (CfGcCleanupFn)cleanup_fn;
    h->trace_ctx = ctx;
}

void cfrt_gc_set_root(void *heap, void *root_fn, void *ctx) {
    CfGcHeap *h = cf_gc_heap_of(heap);
    if (!h) return;
    h->root = (CfGcRootFn)root_fn;
    h->root_ctx = ctx;
}

void cfrt_gc_set_stress(void *heap, uint32_t on) {
    CfGcHeap *h = cf_gc_heap_of(heap);
    if (!h) return;
    h->stress = on != 0u;
}

void cfrt_gc_set_threshold(void *heap, uint64_t bytes) {
    CfGcHeap *h = cf_gc_heap_of(heap);
    if (!h) return;
    if (bytes < 1024u) bytes = 1024u;
    h->threshold = (size_t)bytes;
}

void cfrt_gc_destroy(void *heap) {
    CfGcHeap *h = cf_gc_heap_of(heap);
    if (!h) return;
    CfGcHeader *hdr = h->objects;
    while (hdr) {
        CfGcHeader *next = hdr->next;
        if (h->cleanup)
            h->cleanup(h->trace_ctx, (void *)(hdr + 1), hdr->kind_flags & CF_GC_KIND_MASK);
        free(hdr);
        hdr = next;
    }
    for (uint32_t i = 0; i < CF_GC_BUCKETS; i++) {
        hdr = h->free_lists[i];
        while (hdr) {
            CfGcHeader *next = hdr->next;
            free(hdr);
            hdr = next;
        }
    }
    free(h->mark_stack);
    free(h);
}

void cfrt_gc_mark(void *heap, void *obj) {
    CfGcHeap *h = cf_gc_heap_of(heap);
    if (!h || !obj) return;
    CfGcHeader *hdr = ((CfGcHeader *)obj) - 1;
    if (hdr->kind_flags & CF_GC_MARK_BIT) return;
    hdr->kind_flags |= CF_GC_MARK_BIT;
    cf_gc_push_mark(h, hdr);
}

void cfrt_gc_collect(void *heap) {
    CfGcHeap *h = cf_gc_heap_of(heap);
    if (!h || h->collecting) return;
    h->collecting = 1u;
    h->mark_top = 0;
    if (h->root) h->root(h->root_ctx);
    while (h->mark_top > 0u) {
        CfGcHeader *hdr = h->mark_stack[--h->mark_top];
        if (h->trace) h->trace(h->trace_ctx, (void *)(hdr + 1), hdr->kind_flags & CF_GC_KIND_MASK);
    }
    CfGcHeader **link = &h->objects;
    h->bytes = 0;
    while (*link) {
        CfGcHeader *hdr = *link;
        if (!(hdr->kind_flags & CF_GC_MARK_BIT)) {
            *link = hdr->next;
            if (h->cleanup)
                h->cleanup(h->trace_ctx, (void *)(hdr + 1), hdr->kind_flags & CF_GC_KIND_MASK);
            if (hdr->bytes <= CF_GC_SMALL_MAX) {
                uint32_t slot = hdr->bytes / CF_GC_GRAN;
                uint32_t bucket = slot > 0u ? slot - 1u : 0u;
                hdr->next = h->free_lists[bucket];
                h->free_lists[bucket] = hdr;
            } else {
                free(hdr);
            }
        } else {
            hdr->kind_flags &= ~CF_GC_MARK_BIT;
            h->bytes += hdr->bytes;
            link = &hdr->next;
        }
    }
    h->threshold = h->bytes * 2u;
    if (h->threshold < 1024u * 1024u) h->threshold = 1024u * 1024u;
    h->collecting = 0u;
}

void *cfrt_gc_alloc(void *heap, uint64_t payload, uint32_t kind) {
    CfGcHeap *h = cf_gc_heap_of(heap);
    if (!h) abort();
    if (payload > (uint64_t)(size_t)-1 - sizeof(CfGcHeader)) abort();
    return cf_gc_alloc_fast(h, (size_t)payload, kind);
}
