/* Shared CFabric tracing GC core layout and inline allocation fast path.
 *
 * gc_core.c includes this file (inlined into the CORE capability unit by
 * tools/gen_core_unit.py).  A frontend that wants an inline allocation fast
 * path embeds the same definitions (the committed src/ir/gc_core_header.inc
 * is generated from this file) and calls cf_gc_alloc_fast(); collection,
 * tracing and sweep remain in the CORE unit via cfrt_gc_collect(). */

#ifndef CF_GC_CORE_H
#define CF_GC_CORE_H

typedef struct CfGcHeader CfGcHeader;
typedef struct CfGcHeap CfGcHeap;
typedef void (*CfGcTraceFn)(void *ctx, void *obj, uint32_t kind);
typedef void (*CfGcCleanupFn)(void *ctx, void *obj, uint32_t kind);
typedef void (*CfGcRootFn)(void *ctx);

#define CF_GC_MARK_BIT 0x80000000u
#define CF_GC_KIND_MASK 0x7fffffffu

struct CfGcHeader {
    uint32_t kind_flags;
    uint32_t bytes;
    CfGcHeader *next;
};

#define CF_GC_SMALL_MAX 512u
#define CF_GC_GRAN 16u
#define CF_GC_GRAN_SHIFT 4u
#define CF_GC_BUCKETS (CF_GC_SMALL_MAX / CF_GC_GRAN)

struct CfGcHeap {
    CfGcHeader *objects;
    size_t bytes;
    size_t threshold;
    uint32_t stress;
    uint32_t collecting;
    CfGcHeader **mark_stack;
    size_t mark_top;
    size_t mark_cap;
    CfGcHeader *free_lists[CF_GC_BUCKETS];
    CfGcTraceFn trace;
    CfGcCleanupFn cleanup;
    CfGcRootFn root;
    void *trace_ctx;
    void *root_ctx;
};

void cfrt_gc_collect(void *heap);

/* Inline allocation fast path: reuse a free-list block or malloc the rounded
 * slot, link it into the heap list, and only cross into the CORE unit when a
 * collection is due. */
static inline void *cf_gc_alloc_fast(CfGcHeap *h, size_t payload, uint32_t kind) {
    if (payload > (size_t)0xffffffffu - sizeof(CfGcHeader)) abort();
    if (!h->collecting && (h->stress || h->bytes > h->threshold)) cfrt_gc_collect(h);
    size_t total = payload + sizeof(CfGcHeader);
    CfGcHeader *hdr = 0;
    if (total <= CF_GC_SMALL_MAX) {
        uint32_t bucket = (uint32_t)((total + CF_GC_GRAN - 1u) >> CF_GC_GRAN_SHIFT) - 1u;
        hdr = h->free_lists[bucket];
        if (hdr) {
            h->free_lists[bucket] = hdr->next;
            hdr->bytes = (uint32_t)((bucket + 1u) * CF_GC_GRAN);
        } else {
            size_t slot = (size_t)(bucket + 1u) * CF_GC_GRAN;
            hdr = (CfGcHeader *)malloc(slot);
            if (!hdr) abort();
            hdr->bytes = (uint32_t)slot;
        }
    } else {
        hdr = (CfGcHeader *)malloc(total);
        if (!hdr) abort();
        hdr->bytes = (uint32_t)total;
    }
    hdr->kind_flags = kind & CF_GC_KIND_MASK;
    hdr->next = h->objects;
    h->objects = hdr;
    h->bytes += hdr->bytes;
    return (void *)(hdr + 1);
}

#endif
