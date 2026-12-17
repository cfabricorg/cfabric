#include "cfabric_ir.h"

#include <stdlib.h>

static const char *g_debug_path;

void cf_debug_set_file_path(const char *path) { g_debug_path = path; }
const char *cf_debug_file_path(void) { return g_debug_path; }

static void *grow(void *data, uint32_t *capacity, size_t size) {
    uint32_t next = *capacity ? *capacity * 2 : 16;
    if (next <= *capacity || next > SIZE_MAX / size) cf_die(0, "debug table overflow");
    void *p = realloc(data, next * size);
    if (!p) cf_die(0, "cannot allocate debug table");
    *capacity = next;
    return p;
}

uint32_t cf_debug_file(const char *path) {
    CfDebug *d = CF_DEBUG;
    if (!path || !*path) return 1;
    for (uint32_t i = 0; i < d->file_count; i++)
        if (!strcmp(d->files[i], path)) return i + 1;
    if (d->file_count == d->file_capacity)
        d->files = grow(d->files, &d->file_capacity, sizeof(*d->files));
    char *copy = malloc(strlen(path) + 1);
    if (!copy) cf_die(0, "cannot allocate debug file name");
    d->files[d->file_count++] = strcpy(copy, path);
    return d->file_count;
}

void cf_debug_location(const char *path, uint32_t line) {
    CF_DEBUG->current = (CfLocation){cf_debug_file(path), line};
}

void cf_debug_begin(const char *path) {
    g_cf.debug = calloc(1, sizeof(CfDebug));
    if (!CF_DEBUG) cf_die(0, "cannot allocate debug lines");
    cf_debug_location(path && *path ? path : "<inline>", 1);
}

void cf_debug_end(void) {
    CfDebug *d = CF_DEBUG;
    if (!d) return;
    for (uint32_t i = 0; i < d->file_count; i++) free(d->files[i]);
    free(d->files);
    free(d->marks);
    free(d->saved);
    free(d->rows);
    free(d);
    g_cf.debug = NULL;
}

/* Source transitions only. The C lexer converts preprocessor line numbers
 * to token indexes in place. Lisp uses bytecode offsets directly. */
void cf_debug_mark(uint32_t offset, uint32_t file, uint32_t line) {
    CfDebug *d = CF_DEBUG;
    if (!file || file > d->file_count) cf_die(0, "invalid debug file index");
    if (d->mark_count == d->mark_capacity)
        d->marks = grow(d->marks, &d->mark_capacity, sizeof(*d->marks));
    d->marks[d->mark_count++] = (CfDebugRow){offset, {file, line}};
}

void cf_debug_token(uint32_t pp_line) {
    CfDebug *d = CF_DEBUG;
    while (d->next_mark < d->mark_count && d->marks[d->next_mark].offset <= pp_line)
        d->marks[d->next_mark++].offset = g_cf.tok_count;
}

void cf_debug_join_tokens(uint32_t first, uint32_t end) {
    CfDebug *d = CF_DEBUG;
    for (uint32_t i = d->mark_count; i && d->marks[i - 1].offset > first; i--) {
        uint32_t *at = &d->marks[i - 1].offset;
        *at = (*at < end ? end : *at) - (end - first - 1);
    }
}

void cf_debug_at(uint32_t index, uint32_t line) {
    CfDebug *d = CF_DEBUG;
    uint32_t lo = 0, hi = d->mark_count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        if (d->marks[mid].offset <= index) lo = mid + 1;
        else hi = mid;
    }
    d->current = lo ? d->marks[lo - 1].loc : (CfLocation){1, 0};
    if (!d->current.line && !d->generated) d->current.line = line;
    if (line && cf_diag_region_find((int)line, NULL)) d->current.line = 0;
}

/* The object pipeline recycles its 16-bit wire IDs across bodies/batches. */
void cf_debug_save(size_t start) {
    CfDebug *d = CF_DEBUG;
    size_t end = start + g_cf.node_count;
    if (end > d->saved_capacity) {
        d->saved_capacity = end * 2;
        d->saved = realloc(d->saved, d->saved_capacity * sizeof(*d->saved));
        if (!d->saved) cf_die(0, "cannot save debug lines");
    }
    memcpy(d->saved + start, d->nodes, g_cf.node_count * sizeof(*d->nodes));
}

void cf_debug_load(size_t start, uint32_t dest, uint32_t count) {
    CfDebug *d = CF_DEBUG;
    memcpy(d->nodes + dest, d->saved + start, count * sizeof(*d->nodes));
}

/* A folded node can emit zero bytes. Keep the last location at that PC,
 * and discard tentative rows if an emitter rewinds to repeat a pass. */
static void add_pc(uint32_t offset, CfLocation loc, bool start) {
    CfDebug *d = CF_DEBUG;
    if (!loc.line) return;
    while (d->count && d->rows[d->count - 1].offset > offset) d->count--;
    if (d->count && d->rows[d->count - 1].offset == offset) {
        d->rows[d->count - 1].loc = loc;
        return;
    }
    if (!start && d->count) {
        CfLocation last = d->rows[d->count - 1].loc;
        if (last.line == loc.line && last.file == loc.file) return;
    }
    if (d->count == d->capacity)
        d->rows = grow(d->rows, &d->capacity, sizeof(*d->rows));
    d->rows[d->count++] = (CfDebugRow){offset, loc};
}

void cf_debug_pc(uint32_t offset, CfLocation loc) {
    add_pc(offset, loc, false);
}

void cf_debug_core(const IPCore *core) {
    for (uint32_t i = core->start_node; i < core->end_node; i++) {
        if (!CF_DEBUG->nodes[i].line) continue;
        add_pc(core->jit_offset, CF_DEBUG->nodes[i], true);
        break;
    }
}

void cf_debug_image(FILE *out, uint32_t base) {
    long offset = ftell(out);
    if (offset < 0 || (unsigned long)offset > UINT32_MAX) cf_die(0, "cannot locate ELF code");
    CF_DEBUG->image_base = base;
    CF_DEBUG->image_offset = (uint32_t)offset;
}
