#include "swift_internal.h"

#include <limits.h>
#include <stdarg.h>

/* CLI-only source map. Offsets stay valid when the parser revisits a body. */
static struct {
    const char *path;
    size_t offset;
    int first;
} *files;
static char *source;
static int file_count;

void swift_compile_files(const char *const *paths, int count) {
    static char initial[4 * SRC_BUF_INITIAL_SIZE];
    size_t capacity = sizeof(initial);
    source = initial;
    size_t used = 0;
    int line = 1;
    if (count < 1) cf_die(0, "invalid Swift input count");
    files = calloc((size_t)count, sizeof(*files));
    if (!files) cf_die(0, "cannot allocate Swift source map");
    for (int i = 0; i < count; i++) {
        const char *part = cf_load_source(paths[i]);
        if (!part) cf_die(0, "%s", g_cf.last_err);
        size_t length = strlen(part);
        /* Lexer positions and line numbers are signed ints. Reserve a
         * newline per input, including a file without a final newline. */
        if (used >= INT_MAX - 1 || length > INT_MAX - 2 - used)
            cf_die(0, "Swift sources exceed the lexer offset range");
        while (used + length + 2 > capacity) {
            char *grown = cf_grow_source_buffer(source, initial, &capacity);
            if (!grown) {
                if (!g_cf.allow_buffer_growth)
                    cf_die(0, "Swift sources exceed %zu bytes (use --grow-buffers)", capacity - 1);
                cf_die(0, "cannot grow Swift source buffer");
            }
            source = grown;
        }
        files[i].path = paths[i];
        files[i].offset = used;
        files[i].first = line;
        memcpy(source + used, part, length);
        used += length;
        source[used++] = '\n';
        for (const char *s = part; *s; s++) line += *s == '\n';
        line++;
    }
    source[used] = 0;
    file_count = count;
    swift_compile_pipeline(source, paths[0]);
    cf_micro_diag_clear_source();
    file_count = 0;
    free(files);
    files = NULL;
    if (source != initial) free(source);
    source = NULL;
}

/* One-based so zero can mean unrestricted setter access. */
int sw_source_file(int line) {
    int lo = 0, hi = file_count;
    while (lo + 1 < hi) {
        int mid = lo + (hi - lo) / 2;
        if (line < files[mid].first) hi = mid;
        else lo = mid;
    }
    return lo + 1;
}

static int sw_source_line(int line) {
    if (!file_count || line < 1) return line;
    int i = sw_source_file(line) - 1;
    cf_micro_diag_set_source("swift", files[i].path, source + files[i].offset);
    return line - files[i].first + 1;
}

void sw_die(int line, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    cf_micro_diag_v_error_at(sw_source_line(line), 0, fmt, ap);
    va_end(ap);
}

void sw_diag_at(int line, int column, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    cf_micro_diag_v_error_at(sw_source_line(line), column, fmt, ap);
    va_end(ap);
}

void sw_nest_enter(SwiftParser *p, int line) {
    if (++p->nest_depth > SW_MAX_NESTING)
        sw_die(line, "nesting too deep (limit %d)", SW_MAX_NESTING);
}

void sw_nest_leave(SwiftParser *p) {
    if (p->nest_depth > 0) p->nest_depth--;
}
