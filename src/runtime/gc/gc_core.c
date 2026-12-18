/* Shared CFabric tracing GC core.
 *
 * This unit knows nothing about language values. It owns a precise
 * non-moving mark-and-sweep heap:
 *   - every allocation has an internal header with kind/mark/bytes/list link
 *   - allocation can recycle small blocks through 16-byte size-class free lists
 *   - root scanning, object tracing and resource cleanup are language hooks
 *
 * A runtime embeds no header in its payload objects; cfrt_gc_alloc returns a
 * pointer to the payload immediately after the core header. A language's trace
 * callback calls cfrt_gc_mark(heap, child_payload) for each referenced object.
 * The service is native-only by construction (CORE runtime unit).
 *
 * The source is compiled without headers; the GC group prelude supplies the
 * small set of libc declarations this file uses. */

typedef struct CfGcHeader CfGcHeader;
typedef struct CfGcHeap CfGcHeap;
typedef void (*CfGcTraceFn)(void *ctx, void *obj, uint32_t kind);
typedef void (*CfGcCleanupFn)(void *ctx, void *obj, uint32_t kind);
typedef void (*CfGcRootFn)(void *ctx);

struct CfGcHeader {
    uint32_t kind;
    uint32_t marked;
    size_t bytes;
    CfGcHeader *next;
};

#define CF_GC_SMALL_MAX 512u
#define CF_GC_GRAN 16u
#define CF_GC_BUCKETS (CF_GC_SMALL_MAX / CF_GC_GRAN)

struct CfGcHeap {
    CfGcHeader *objects;
    size_t bytes;
    size_t threshold;
    uint32_t stress;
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

void cfrt_gc_mark(void *heap, void *obj) {
    CfGcHeap *h = cf_gc_heap_of(heap);
    if (!h || !obj) return;
    CfGcHeader *hdr = ((CfGcHeader *)obj) - 1;
    if (hdr->marked) return;
    hdr->marked = 1u;
    cf_gc_push_mark(h, hdr);
}

void cfrt_gc_collect(void *heap) {
    CfGcHeap *h = cf_gc_heap_of(heap);
    if (!h) return;
    h->mark_top = 0;
    if (h->root) h->root(h->root_ctx);
    while (h->mark_top > 0u) {
        CfGcHeader *hdr = h->mark_stack[--h->mark_top];
        if (h->trace) h->trace(h->trace_ctx, (void *)(hdr + 1), hdr->kind);
    }
    CfGcHeader **link = &h->objects;
    h->bytes = 0;
    while (*link) {
        CfGcHeader *hdr = *link;
        if (!hdr->marked) {
            *link = hdr->next;
            if (h->cleanup)
                h->cleanup(h->trace_ctx, (void *)(hdr + 1), hdr->kind);
            if (hdr->bytes <= CF_GC_SMALL_MAX) {
                uint32_t slot = (uint32_t)(hdr->bytes / CF_GC_GRAN);
                uint32_t bucket = slot > 0u ? slot - 1u : 0u;
                hdr->next = h->free_lists[bucket];
                h->free_lists[bucket] = hdr;
            } else {
                free(hdr);
            }
        } else {
            hdr->marked = 0u;
            h->bytes += hdr->bytes;
            link = &hdr->next;
        }
    }
    h->threshold = h->bytes * 2u;
    if (h->threshold < 1024u * 1024u) h->threshold = 1024u * 1024u;
}

void *cfrt_gc_alloc(void *heap, uint64_t payload, uint32_t kind) {
    CfGcHeap *h = cf_gc_heap_of(heap);
    if (!h) abort();
    if (h->stress || h->bytes > h->threshold) cfrt_gc_collect(h);
    if (payload > (uint64_t)(size_t)-1 - sizeof(CfGcHeader)) abort();
    size_t total = (size_t)payload + sizeof(CfGcHeader);
    CfGcHeader *hdr = 0;
    if (total <= CF_GC_SMALL_MAX) {
        uint32_t bucket = (uint32_t)((total + CF_GC_GRAN - 1u) / CF_GC_GRAN) - 1u;
        hdr = h->free_lists[bucket];
        if (hdr) {
            h->free_lists[bucket] = hdr->next;
            hdr->bytes = (size_t)(bucket + 1u) * CF_GC_GRAN;
        } else {
            size_t slot = (size_t)(bucket + 1u) * CF_GC_GRAN;
            hdr = (CfGcHeader *)malloc(slot);
            if (!hdr) abort();
            hdr->bytes = slot;
        }
    } else {
        hdr = (CfGcHeader *)malloc(total);
        if (!hdr) abort();
        hdr->bytes = total;
    }
    hdr->kind = kind;
    hdr->marked = 0u;
    hdr->next = h->objects;
    h->objects = hdr;
    h->bytes += hdr->bytes;
    return (void *)(hdr + 1);
}
