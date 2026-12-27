#include "swift_internal.h"

#include <stdarg.h>

/* CLI-only source map. Offsets stay valid when the parser revisits a body. */
static struct {
    const char *path, *source;
    int first;
} files[256];
static int file_count;

void swift_compile_files(const char *const *paths, int count) {
    static char source[4 * SRC_BUF_INITIAL_SIZE];
    size_t used = 0;
    int line = 1;
    if (count < 1 || count > 256) cf_die(0, "invalid Swift input count");
    for (int i = 0; i < count; i++) {
        const char *part = cf_load_source(paths[i]);
        if (!part) cf_die(0, "%s", g_cf.last_err);
        size_t length = strlen(part);
        if (length + 2 > sizeof(source) - used)
            cf_die(0, "Swift sources exceed %zu bytes", sizeof(source) - 1);
        files[i].path = paths[i];
        files[i].source = source + used;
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
    file_count = 0;
}

/* One-based so zero can mean unrestricted setter access. */
int sw_source_file(int line) {
    for (int i = file_count - 1; i > 0; i--)
        if (line >= files[i].first) return i + 1;
    return 1;
}

static int sw_source_line(int line) {
    for (int i = file_count - 1; i >= 0; i--) {
        if (line < files[i].first) continue;
        cf_micro_diag_set_source("swift", files[i].path, files[i].source);
        return line - files[i].first + 1;
    }
    return line;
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
