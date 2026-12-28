#include "swift_internal.h"

#include "policy.h"
#include <dirent.h>
#include <sys/stat.h>
#include <limits.h>
#include <stdarg.h>

/* CLI-only source map. Offsets stay valid when the parser revisits a body. */
typedef struct {
    const char *path;
    size_t offset;
    int first, module;
} SwFile;
static SwFile *files;
static char *source;
static char initial[4 * SRC_BUF_INITIAL_SIZE];
static int file_count;

/* Source modules use the SwiftPM Sources/<module>/ layout. Keep a single
 * work list for transitive imports and a stable order within each module. */
typedef struct {
    char name[96];
    int loaded, first, end, visited;
    int *deps, ndeps;
} SwModule;

static SwModule *modules;
static int module_count;

int sw_import_kind(const char *name) {
    return !strcmp(name, "protocol") || !strcmp(name, "struct") || !strcmp(name, "class") ||
           !strcmp(name, "enum") || !strcmp(name, "typealias") || !strcmp(name, "func") ||
           !strcmp(name, "let") || !strcmp(name, "var");
}

int sw_source_module(const char *name) {
    for (int i = 0; i < module_count; i++)
        if (!strcmp(modules[i].name, name)) return modules[i].loaded;
    return 0;
}

static int sw_path_order(const void *a, const void *b) {
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

typedef struct {
    const char **paths;
    int count, capacity;
} SwInputs;

static void sw_add_source(SwInputs *inputs, const char *path) {
    if (inputs->count == inputs->capacity) {
        if (inputs->capacity >= INT_MAX / 2) cf_die(0, "too many Swift inputs");
        inputs->capacity = inputs->capacity ? 2 * inputs->capacity : 16;
        const char **grown = realloc(inputs->paths, sizeof(*grown) * inputs->capacity);
        if (!grown) cf_die(0, "cannot allocate Swift module paths");
        inputs->paths = grown;
    }
    inputs->paths[inputs->count++] = path;
}

static void sw_module_files(SwInputs *inputs, const char *dir) {
    if (!cf_safe_read_allowed(dir)) return;
    DIR *folder = opendir(dir);
    if (!folder) return;
    struct dirent *entry;
    while ((entry = readdir(folder))) {
        if (entry->d_name[0] == '.') continue;
        char path[4096];
        if (snprintf(path, sizeof(path), "%s/%s", dir, entry->d_name) >= (int)sizeof(path))
            cf_die(0, "Swift module path too long");
        struct stat st;
        if (!cf_safe_read_allowed(path) || lstat(path, &st)) continue;
        if (S_ISDIR(st.st_mode)) {
            sw_module_files(inputs, path);
            continue;
        }
        const char *ext = strrchr(entry->d_name, '.');
        if (!S_ISREG(st.st_mode) || !ext || strcmp(ext, ".swift")) continue;
        char *copy = malloc(strlen(path) + 1);
        if (!copy) cf_die(0, "cannot allocate Swift source path");
        strcpy(copy, path);
        sw_add_source(inputs, copy);
    }
    closedir(folder);
}

static int sw_same_source(const char *a, const char *b) {
    if (!a || !b) return 0;
    if (!strcmp(a, b)) return 1;
    const char *left = strrchr(a, '/'), *right = strrchr(b, '/');
    if (strcmp(left ? left + 1 : a, right ? right + 1 : b)) return 0;
    struct stat x, y;
    return !stat(a, &x) && !stat(b, &y) && x.st_dev == y.st_dev && x.st_ino == y.st_ino;
}

static void sw_resolve_module(SwInputs *inputs, const char *name) {
    if (!sw_is_id_start(*name)) return;
    for (const char *s = name; *s; s++) if (!sw_is_id(*s)) return;
    for (int i = 0; i < module_count; i++)
        if (!strcmp(modules[i].name, name)) return;
    SwModule *grown = realloc(modules, (module_count + 1) * sizeof(*modules));
    if (!grown) cf_die(0, "cannot allocate Swift module list");
    modules = grown;
    SwModule *module = &modules[module_count++];
    cf_str_copy(module->name, sizeof(module->name), name);
    module->loaded = module->visited = module->ndeps = 0;
    module->deps = NULL;
    for (unsigned i = 0; i < g_cf.inc_dir_count; i++) {
        char dir[4096];
        if (snprintf(dir, sizeof(dir), "%s/%s", g_cf.inc_dirs[i], name) >= (int)sizeof(dir)) continue;
        int first = inputs->count;
        sw_module_files(inputs, dir);
        if (first == inputs->count) continue;
        module->loaded = 1;
        qsort(inputs->paths + first, inputs->count - first, sizeof(*inputs->paths), sw_path_order);
        /* Explicit group inputs can already include the module. */
        int end = inputs->count;
        inputs->count = first;
        for (int k = first; k < end; k++) {
            const char *path = inputs->paths[k];
            int j = 0;
            while (j < first && !sw_same_source(path, inputs->paths[j])) j++;
            if (j == first) inputs->paths[inputs->count++] = path;
            else free((void *)path);
        }
        module->first = first;
        module->end = inputs->count;
        break;
    }
}

static void sw_find_imports(SwInputs *inputs, int owner, const char *part, const char *path) {
    if (!g_cf.inc_dir_count || !strstr(part, "import")) return;
    cf_micro_diag_set_source("swift", path, part);
    SwLexer lex = {.src = part, .line = 1};
    SwSkip skips[64];
    sw_conditions(&lex, skips, 64);
    sw_next(&lex);
    while (lex.t.kind != SW_EOF) {
        if (lex.t.kind == SW_ID && !strcmp(lex.t.text, "import")) {
            sw_next(&lex);
            if (lex.t.kind == SW_ID && sw_import_kind(lex.t.text)) sw_next(&lex);
            if (lex.t.kind != SW_ID) continue;
            sw_resolve_module(inputs, lex.t.text);
            if (owner < 0) continue;
            SwModule *m = &modules[owner];
            for (int j = 0; j < module_count; j++) {
                if (!modules[j].loaded || strcmp(modules[j].name, lex.t.text)) continue;
                int k = 0;
                while (k < m->ndeps && m->deps[k] != j) k++;
                if (k == m->ndeps) {
                    m->deps = realloc(m->deps, (k + 1) * sizeof(int));
                    if (!m->deps) cf_die(0, "cannot allocate Swift module dependencies");
                    m->deps[m->ndeps++] = j;
                }
                break;
            }
        } else sw_next(&lex);
    }
    if (lex.skips && lex.skips != skips) free((void *)lex.skips);
    cf_micro_diag_clear_source();
}

/* Actor fields and inheritance can need imported types during declaration. */
static void sw_order_module(SwModule *m, int *order, int *n) {
    if (m->visited || !m->loaded) return;
    m->visited = 1;
    for (int j = 0; j < m->ndeps; j++) sw_order_module(&modules[m->deps[j]], order, n);
    for (int i = m->first; i < m->end; i++) order[(*n)++] = i;
}

static void sw_order_sources(int explicit_count, size_t used, int line) {
    int *order = malloc(file_count * sizeof(int));
    SwFile *sorted = malloc(file_count * sizeof(SwFile));
    char *buf = malloc(used + 1);
    if (!order || !sorted || !buf) cf_die(0, "cannot reorder Swift sources");
    int n = 0;
    for (int j = 0; j < module_count; j++) sw_order_module(&modules[j], order, &n);
    for (int i = 0; i < explicit_count; i++) order[n++] = i;
    size_t off = 0;
    int first = 1;
    for (int i = 0; i < n; i++) {
        int k = order[i];
        size_t len = (k + 1 < n ? files[k+1].offset : used) - files[k].offset;
        sorted[i] = (SwFile){files[k].path, off, first, files[k].module};
        memcpy(buf + off, source + files[k].offset, len);
        off += len;
        first += (k + 1 < n ? files[k+1].first : line) - files[k].first;
    }
    buf[used] = 0;
    free(order);
    free(files);
    files = sorted;
    if (source != initial) free(source);
    source = buf;
}

static void sw_compile_inputs(const char *const *paths, int count, const char *single) {

    size_t capacity = sizeof(initial);
    source = initial;
    size_t used = 0;
    int line = 1;
    if (count < 1) cf_die(0, "invalid Swift input count");
    SwInputs inputs = {0};
    for (int i = 0; i < count; i++) sw_add_source(&inputs, paths[i]);
    int mapped = 0;
    for (int i = 0; i < inputs.count; i++) {
        if (mapped < inputs.capacity) {
            mapped = inputs.capacity;
            files = realloc(files, (size_t)mapped * sizeof(*files));
            if (!files) cf_die(0, "cannot allocate Swift source map");
        }
        const char *part = !i && single ? single : cf_load_source(inputs.paths[i]);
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
        files[i].path = inputs.paths[i];
        int owner = -1;
        if (i >= count)
            for (int j = 0; j < module_count; j++)
                if (modules[j].loaded && i >= modules[j].first && i < modules[j].end) { owner = j; break; }
        files[i].module = owner + 1;
        sw_find_imports(&inputs, owner, part, files[i].path);
        files[i].offset = used;
        files[i].first = line;
        memcpy(source + used, part, length);
        used += length;
        source[used++] = '\n';
        for (const char *s = part; *s; s++) line += *s == '\n';
        line++;
    }
    source[used] = 0;
    file_count = inputs.count;
    if (file_count > count) sw_order_sources(count, used, line);
    sw_compile_unit(source, paths[0]);
    cf_micro_diag_clear_source();
    file_count = 0;
    for (int i = count; i < inputs.count; i++) free((void *)inputs.paths[i]);
    free(inputs.paths);
    for (int i = 0; i < module_count; i++) free(modules[i].deps);
    free(modules);
    modules = NULL;
    module_count = 0;
    free(files);
    files = NULL;
    if (source != initial) free(source);
    source = NULL;
}

void swift_compile_files(const char *const *paths, int count) {
    sw_compile_inputs(paths, count, NULL);
}

void swift_compile_pipeline(const char *text, const char *path) {
    if (g_cf.inc_dir_count && strstr(text, "import")) sw_compile_inputs(&path, 1, text);
    else sw_compile_unit(text, path);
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

int sw_source_owner(int line) {
    return file_count && line > 0 ? files[sw_source_file(line) - 1].module : 0;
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
