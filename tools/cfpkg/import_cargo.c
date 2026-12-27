#define _POSIX_C_SOURCE 200809L

#include "import_cargo.h"

#include "manifest.h"
#include "toml.h"
#include "util.h"

#include <dirent.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <io.h>
#define getcwd(buf, size) _getcwd(buf, (int)(size))
#else
#include <unistd.h>
#endif

/* ------------------------------------------------------------------ */
/* Small text buffer and diagnostics                                   */
/* ------------------------------------------------------------------ */

typedef struct {
    char *data;
    size_t length;
    size_t capacity;
    int failed;
} IStr;

static void istr_init(IStr *s) {
    memset(s, 0, sizeof(*s));
}

static void istr_free(IStr *s) {
    free(s->data);
    memset(s, 0, sizeof(*s));
}

static void istr_add(IStr *s, const char *data, size_t length) {
    if (s->failed) return;
    size_t need = s->length + length + 1;
    if (need < s->length || need < length) {
        s->failed = 1;
        return;
    }
    if (need > s->capacity) {
        size_t cap = s->capacity ? s->capacity : 256;
        while (cap < need) {
            if (cap > (size_t)-1 / 2) {
                cap = need;
                break;
            }
            cap *= 2;
        }
        char *grown = (char *)realloc(s->data, cap);
        if (!grown) {
            s->failed = 1;
            return;
        }
        s->data = grown;
        s->capacity = cap;
    }
    if (length) memcpy(s->data + s->length, data, length);
    s->length += length;
    s->data[s->length] = '\0';
}

static void istr_puts(IStr *s, const char *text) {
    istr_add(s, text, strlen(text));
}

static void istr_printf(IStr *s, const char *fmt, ...) {
    if (s->failed) return;
    va_list args;
    va_start(args, fmt);
    va_list copy;
    va_copy(copy, args);
    int needed = vsnprintf(NULL, 0, fmt, copy);
    va_end(copy);
    if (needed < 0) {
        s->failed = 1;
        va_end(args);
        return;
    }
    size_t need = s->length + (size_t)needed + 1;
    if (need > s->capacity) {
        size_t cap = s->capacity ? s->capacity : 256;
        while (cap < need) cap *= 2;
        char *grown = (char *)realloc(s->data, cap);
        if (!grown) {
            s->failed = 1;
            va_end(args);
            return;
        }
        s->data = grown;
        s->capacity = cap;
    }
    vsnprintf(s->data + s->length, s->capacity - s->length, fmt, args);
    s->length += (size_t)needed;
    va_end(args);
}

static char *ic_dup(const char *text, size_t length) {
    char *copy = (char *)malloc(length + 1);
    if (!copy) return NULL;
    if (length) memcpy(copy, text, length);
    copy[length] = '\0';
    return copy;
}

typedef struct {
    int is_error;
    int line;
    int column;
    char *file;
    char *message;
} Diag;

typedef struct {
    Diag *items;
    size_t count;
    size_t capacity;
    int errors;
    int warnings;
    int best_effort;
} Conv;

static void diag_add(Conv *conv, const char *file, int line, int column,
                     int is_error, const char *fmt, ...) {
    if (conv->count == conv->capacity) {
        size_t cap = conv->capacity ? conv->capacity * 2 : 16;
        Diag *grown = (Diag *)realloc(conv->items, cap * sizeof(*grown));
        if (!grown) return;
        conv->items = grown;
        conv->capacity = cap;
    }
    char message[512];
    va_list args;
    va_start(args, fmt);
    vsnprintf(message, sizeof(message), fmt, args);
    va_end(args);
    Diag *d = &conv->items[conv->count++];
    d->is_error = is_error;
    d->line = line > 0 ? line : 1;
    d->column = column > 0 ? column : 1;
    d->file = file ? ic_dup(file, strlen(file)) : NULL;
    d->message = ic_dup(message, strlen(message));
    if (is_error) conv->errors++;
    else conv->warnings++;
}

static void diag_issue(Conv *conv, const char *file, int line, int column,
                       int skippable, const char *fmt, ...) {
    char message[512];
    va_list args;
    va_start(args, fmt);
    vsnprintf(message, sizeof(message), fmt, args);
    va_end(args);
    int is_error = !(conv->best_effort && skippable);
    if (is_error) diag_add(conv, file, line, column, 1, "%s", message);
    else diag_add(conv, file, line, column, 0, "%s", message);
}

static void diag_warn(Conv *conv, const char *file, int line, int column,
                      const char *fmt, ...) {
    char message[512];
    va_list args;
    va_start(args, fmt);
    vsnprintf(message, sizeof(message), fmt, args);
    va_end(args);
    diag_add(conv, file, line, column, 0, "%s", message);
}

static void diag_error(Conv *conv, const char *file, int line, int column,
                       const char *fmt, ...) {
    char message[512];
    va_list args;
    va_start(args, fmt);
    vsnprintf(message, sizeof(message), fmt, args);
    va_end(args);
    diag_add(conv, file, line, column, 1, "%s", message);
}

static void diag_print(Conv *conv) {
    for (size_t i = 0; i < conv->count; i++) {
        Diag *d = &conv->items[i];
        fprintf(stderr, "%s:%d:%d: %s: %s\n", d->file ? d->file : "Cargo.toml",
                d->line, d->column, d->is_error ? "error" : "warning",
                d->message ? d->message : "");
    }
}

static void conv_free(Conv *conv) {
    for (size_t i = 0; i < conv->count; i++) {
        free(conv->items[i].file);
        free(conv->items[i].message);
    }
    free(conv->items);
    memset(conv, 0, sizeof(*conv));
}

/* ------------------------------------------------------------------ */
/* TOML helpers and output formatting                                  */
/* ------------------------------------------------------------------ */

static const CfPkgTomlEntry *tfind(const CfPkgTomlValue *table,
                                   const char *key) {
    if (!table || table->kind != CFPKG_TOML_TABLE) return NULL;
    size_t length = strlen(key);
    for (size_t i = 0; i < table->as.table.count; i++) {
        const CfPkgTomlEntry *entry = &table->as.table.entries[i];
        if (entry->key_len == length && !memcmp(entry->key, key, length))
            return entry;
    }
    return NULL;
}

static const CfPkgTomlValue *tget(const CfPkgTomlValue *table,
                                  const char *key) {
    const CfPkgTomlEntry *entry = tfind(table, key);
    return entry ? entry->value : NULL;
}

static int key_bare(const char *key, size_t length) {
    if (!length) return 0;
    for (size_t i = 0; i < length; i++) {
        unsigned char c = (unsigned char)key[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '-'))
            return 0;
    }
    return 1;
}

static void istr_quote(IStr *out, const char *data, size_t length) {
    istr_puts(out, "\"");
    for (size_t i = 0; i < length; i++) {
        unsigned char c = (unsigned char)data[i];
        switch (c) {
        case '"': istr_puts(out, "\\\""); break;
        case '\\': istr_puts(out, "\\\\"); break;
        case '\b': istr_puts(out, "\\b"); break;
        case '\t': istr_puts(out, "\\t"); break;
        case '\n': istr_puts(out, "\\n"); break;
        case '\f': istr_puts(out, "\\f"); break;
        case '\r': istr_puts(out, "\\r"); break;
        default:
            if (c < 0x20 || c == 0x7f) istr_printf(out, "\\u%04X", c);
            else istr_add(out, (const char *)&c, 1);
            break;
        }
    }
    istr_puts(out, "\"");
}

static void istr_key(IStr *out, const char *key) {
    if (key_bare(key, strlen(key))) istr_puts(out, key);
    else istr_quote(out, key, strlen(key));
}

static int valid_list_name(const char *name, size_t length) {
    if (!length || length > 64) return 0;
    for (size_t i = 0; i < length; i++) {
        unsigned char c = (unsigned char)name[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
              (c >= '0' && c <= '9') || c == '_' || c == '-'))
            return 0;
    }
    return 1;
}

static char *tget_string(Conv *conv, const char *file,
                         const CfPkgTomlValue *value, const char *label,
                         int required_error) {
    if (!value) {
        if (required_error)
            diag_error(conv, file, 1, 1, "missing required string for %s",
                       label);
        return NULL;
    }
    if (value->kind != CFPKG_TOML_STRING) {
        diag_error(conv, file, value->line, value->column,
                   "expected a string for %s", label);
        return NULL;
    }
    if (memchr(value->as.string.data, '\0', value->as.string.length)) {
        diag_error(conv, file, value->line, value->column,
                   "%s must not contain NUL bytes", label);
        return NULL;
    }
    return ic_dup(value->as.string.data, value->as.string.length);
}

/* ------------------------------------------------------------------ */
/* Conversion context and workspace path helpers                       */
/* ------------------------------------------------------------------ */

typedef struct {
    Conv *conv;
    const char *root_doc_file;
    const CfPkgTomlValue *ws_package; /* [workspace.package] or NULL */
    const CfPkgTomlValue *ws_deps;    /* [workspace.dependencies] or NULL */
    const char *member_rel;           /* member dir relative to workspace */
} ConvertCtx;

typedef struct {
    char **items;
    size_t count;
    size_t capacity;
} DirList;

static int dirlist_contains(const DirList *list, const char *path) {
    if (!list) return 0;
    for (size_t i = 0; i < list->count; i++)
        if (!strcmp(list->items[i], path)) return 1;
    return 0;
}

static int dirlist_add(DirList *list, const char *path) {
    for (size_t i = 0; i < list->count; i++)
        if (!strcmp(list->items[i], path)) return 0;
    if (list->count == list->capacity) {
        size_t cap = list->capacity ? list->capacity * 2 : 8;
        char **grown = (char **)realloc(list->items, cap * sizeof(*grown));
        if (!grown) return -1;
        list->items = grown;
        list->capacity = cap;
    }
    char *copy = ic_dup(path, strlen(path));
    if (!copy) return -1;
    list->items[list->count++] = copy;
    return 0;
}

static void dirlist_free(DirList *list) {
    for (size_t i = 0; i < list->count; i++) free(list->items[i]);
    free(list->items);
    memset(list, 0, sizeof(*list));
}

static int cmp_str_ptr(const void *a, const void *b) {
    const char *const *sa = (const char *const *)a;
    const char *const *sb = (const char *const *)b;
    return strcmp(*sa, *sb);
}

static int glob_match(const char *pattern, const char *text) {
    if (!*pattern) return !*text;
    if (*pattern == '*') {
        while (pattern[1] == '*') pattern++;
        if (!pattern[1]) return 1;
        for (const char *t = text;; t++) {
            if (glob_match(pattern + 1, t)) return 1;
            if (!*t) break;
        }
        return 0;
    }
    if (*pattern == '?') return *text && glob_match(pattern + 1, text + 1);
    return *pattern == *text && glob_match(pattern + 1, text + 1);
}

static char *ic_normalize_abs(const char *path) {
    char cwd[4096];
    char *full;
    if (path[0] == '/') {
        full = ic_dup(path, strlen(path));
    } else {
        if (!getcwd(cwd, sizeof(cwd))) return NULL;
        size_t clen = strlen(cwd), plen = strlen(path);
        full = (char *)malloc(clen + plen + 2);
        if (!full) return NULL;
        memcpy(full, cwd, clen);
        full[clen] = '/';
        memcpy(full + clen + 1, path, plen + 1);
    }
    if (!full) return NULL;
    size_t len = strlen(full);
    char *copy = ic_dup(full, len);
    free(full);
    if (!copy) return NULL;
    char **parts = (char **)malloc((len / 2 + 3) * sizeof(*parts));
    if (!parts) {
        free(copy);
        return NULL;
    }
    size_t count = 0;
    char *cur = copy;
    while (*cur) {
        while (*cur == '/') cur++;
        if (!*cur) break;
        char *start = cur;
        while (*cur && *cur != '/') cur++;
        if (*cur) *cur++ = '\0';
        if (!strcmp(start, ".")) continue;
        if (!strcmp(start, "..")) {
            if (count) count--;
            continue;
        }
        parts[count++] = start;
    }
    size_t out_len = 1;
    for (size_t i = 0; i < count; i++) out_len += strlen(parts[i]) + 1;
    char *out = (char *)malloc(out_len + 1);
    if (!out) {
        free(parts);
        free(copy);
        return NULL;
    }
    char *w = out;
    *w++ = '/';
    for (size_t i = 0; i < count; i++) {
        size_t plen = strlen(parts[i]);
        memcpy(w, parts[i], plen);
        w += plen;
        if (i + 1 < count) *w++ = '/';
    }
    *w = '\0';
    free(parts);
    free(copy);
    return out;
}

static char *ic_dirname(const char *path) {
    char *abs = ic_normalize_abs(path);
    if (!abs) return NULL;
    char *slash = strrchr(abs, '/');
    if (!slash) {
        free(abs);
        return ic_dup(".", 1);
    }
    if (slash == abs) {
        abs[1] = '\0';
    } else {
        *slash = '\0';
    }
    return abs;
}

static char *ic_join(const char *left, const char *right) {
    size_t ll = strlen(left), rl = strlen(right);
    int slash = ll > 0 && left[ll - 1] != '/';
    char *out = (char *)malloc(ll + (size_t)slash + rl + 1);
    if (!out) return NULL;
    memcpy(out, left, ll);
    if (slash) out[ll] = '/';
    memcpy(out + ll + slash, right, rl + 1);
    return out;
}

static char *ic_relative_to(const char *base_abs, const char *target_abs) {
    char *base = ic_dup(base_abs, strlen(base_abs));
    char *target = ic_dup(target_abs, strlen(target_abs));
    if (!base || !target) {
        free(base);
        free(target);
        return NULL;
    }
    char **bparts = (char **)malloc((strlen(base) / 2 + 3) * sizeof(*bparts));
    char **tparts = (char **)malloc((strlen(target) / 2 + 3) * sizeof(*tparts));
    if (!bparts || !tparts) {
        free(base); free(target); free(bparts); free(tparts);
        return NULL;
    }
    size_t bn = 0, tn = 0;
    char *cur = base;
    while (*cur) {
        while (*cur == '/') cur++;
        if (!*cur) break;
        bparts[bn++] = cur;
        while (*cur && *cur != '/') cur++;
        if (*cur) *cur++ = '\0';
    }
    cur = target;
    while (*cur) {
        while (*cur == '/') cur++;
        if (!*cur) break;
        tparts[tn++] = cur;
        while (*cur && *cur != '/') cur++;
        if (*cur) *cur++ = '\0';
    }
    size_t common = 0;
    while (common < bn && common < tn && !strcmp(bparts[common], tparts[common]))
        common++;
    size_t out_len = 2;
    for (size_t i = common; i < bn; i++) out_len += 3;
    for (size_t i = common; i < tn; i++) out_len += strlen(tparts[i]) + 1;
    char *out = (char *)malloc(out_len + 2);
    if (!out) {
        free(bparts); free(tparts); free(base); free(target);
        return NULL;
    }
    char *w = out;
    if (common == bn && common == tn) {
        *w++ = '.';
    } else {
        for (size_t i = common; i < bn; i++) {
            if (w != out) *w++ = '/';
            memcpy(w, "..", 2);
            w += 2;
        }
        for (size_t i = common; i < tn; i++) {
            if (w != out) *w++ = '/';
            size_t l = strlen(tparts[i]);
            memcpy(w, tparts[i], l);
            w += l;
        }
    }
    *w = '\0';
    free(bparts); free(tparts); free(base); free(target);
    return out;
}

static int glob_walk_member_dirs(const char *cur_abs, const char *pattern_rest,
                                 DirList *out, Conv *conv, const char *file,
                                 int line, int column) {
    while (*pattern_rest == '/') pattern_rest++;
    if (!*pattern_rest) {
        char *manifest = ic_join(cur_abs, "Cargo.toml");
        if (!manifest) {
            diag_error(conv, file, line, column, "out of memory");
            return -1;
        }
        int ok = cfpkg_is_regular_file(manifest);
        free(manifest);
        if (ok && dirlist_add(out, cur_abs) != 0) {
            diag_error(conv, file, line, column, "out of memory");
            return -1;
        }
        return 0;
    }
    const char *slash = strchr(pattern_rest, '/');
    size_t seg_len = slash ? (size_t)(slash - pattern_rest) : strlen(pattern_rest);
    if (!seg_len || seg_len >= 256) {
        diag_error(conv, file, line, column, "invalid workspace member path");
        return -1;
    }
    char seg[256];
    memcpy(seg, pattern_rest, seg_len);
    seg[seg_len] = '\0';
    const char *rest = slash ? slash + 1 : "";
    if (!strchr(seg, '*') && !strchr(seg, '?')) {
        char *child = ic_join(cur_abs, seg);
        if (!child) {
            diag_error(conv, file, line, column, "out of memory");
            return -1;
        }
        int status = 0;
        if (cfpkg_is_directory(child))
            status = glob_walk_member_dirs(child, rest, out, conv, file, line,
                                           column);
        free(child);
        return status;
    }
    DIR *dir = opendir(cur_abs);
    if (!dir) {
        diag_error(conv, file, line, column, "cannot open directory '%s': %s",
                   cur_abs, strerror(errno));
        return -1;
    }
    int status = 0;
    struct dirent *entry;
    while (status == 0 && (entry = readdir(dir)) != NULL) {
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, ".."))
            continue;
        if (entry->d_name[0] == '.') continue;
        if (!glob_match(seg, entry->d_name)) continue;
        char *child = ic_join(cur_abs, entry->d_name);
        if (!child) {
            diag_error(conv, file, line, column, "out of memory");
            status = -1;
            break;
        }
        if (cfpkg_is_directory(child))
            status = glob_walk_member_dirs(child, rest, out, conv, file, line,
                                           column);
        free(child);
    }
    closedir(dir);
    return status;
}

static int member_pattern_inside_workspace(const char *pattern) {
    if (!pattern[0] || pattern[0] == '/') return 0;
    const char *start = pattern;
    for (const char *p = pattern;; p++) {
        if (*p != '/' && *p != '\0') continue;
        size_t len = (size_t)(p - start);
        if (len == 2 && start[0] == '.' && start[1] == '.') return 0;
        if (*p == '\0') break;
        start = p + 1;
    }
    return 1;
}

static int workspace_member_dirs(Conv *conv, const char *root_abs,
                                 const CfPkgTomlValue *ws,
                                 const char *file, DirList *out) {
    const CfPkgTomlEntry *members = tfind(ws, "members");
    if (!members) {
        diag_error(conv, file, ws->line, ws->column,
                   "workspace is missing required key 'workspace.members'");
        return -1;
    }
    if (members->value->kind != CFPKG_TOML_ARRAY ||
        members->value->as.array.count == 0) {
        diag_error(conv, file, members->value->line, members->value->column,
                   "workspace.members must be a non-empty array of strings");
        return -1;
    }
    DirList matches;
    memset(&matches, 0, sizeof(matches));
    for (size_t i = 0; i < members->value->as.array.count; i++) {
        const CfPkgTomlValue *item = members->value->as.array.items[i];
        if (item->kind != CFPKG_TOML_STRING ||
            memchr(item->as.string.data, '\0', item->as.string.length)) {
            diag_error(conv, file, item->line, item->column,
                       "workspace.members entries must be strings");
            dirlist_free(&matches);
            return -1;
        }
        char *pattern = ic_dup(item->as.string.data, item->as.string.length);
        if (!pattern) {
            diag_error(conv, file, item->line, item->column, "out of memory");
            dirlist_free(&matches);
            return -1;
        }
        if (!member_pattern_inside_workspace(pattern)) {
            diag_error(conv, file, item->line, item->column,
                       "workspace member '%s' must be relative and stay inside the workspace",
                       pattern);
            free(pattern);
            dirlist_free(&matches);
            return -1;
        }
        DirList before;
        memset(&before, 0, sizeof(before));
        size_t before_count = matches.count;
        (void)before;
        if (glob_walk_member_dirs(root_abs, pattern, &matches, conv, file,
                                  item->line, item->column) != 0) {
            free(pattern);
            dirlist_free(&matches);
            return -1;
        }
        if (matches.count == before_count &&
            !strchr(pattern, '*') && !strchr(pattern, '?')) {
            diag_error(conv, file, item->line, item->column,
                       "workspace member '%s' has no Cargo.toml", pattern);
            free(pattern);
            dirlist_free(&matches);
            return -1;
        }
        free(pattern);
    }
    const CfPkgTomlEntry *exclude = tfind(ws, "exclude");
    DirList filtered;
    memset(&filtered, 0, sizeof(filtered));
    for (size_t i = 0; i < matches.count; i++) {
        char *rel = ic_relative_to(root_abs, matches.items[i]);
        if (!rel) {
            diag_error(conv, file, 1, 1, "out of memory");
            dirlist_free(&matches);
            dirlist_free(&filtered);
            return -1;
        }
        int excluded = 0;
        if (exclude && exclude->value->kind == CFPKG_TOML_ARRAY) {
            for (size_t j = 0; j < exclude->value->as.array.count; j++) {
                const CfPkgTomlValue *item = exclude->value->as.array.items[j];
                if (item->kind != CFPKG_TOML_STRING) continue;
                char *pat = ic_dup(item->as.string.data,
                                   item->as.string.length);
                if (pat && glob_match(pat, rel)) excluded = 1;
                free(pat);
            }
        }
        free(rel);
        if (!excluded &&
            strcmp(matches.items[i], root_abs) != 0 &&
            dirlist_add(&filtered, matches.items[i]) != 0) {
            diag_error(conv, file, 1, 1, "out of memory");
            dirlist_free(&matches);
            dirlist_free(&filtered);
            return -1;
        }
    }
    dirlist_free(&matches);
    if (filtered.count > 1)
        qsort(filtered.items, filtered.count, sizeof(*filtered.items),
              cmp_str_ptr);
    *out = filtered;
    return 0;
}

/* ------------------------------------------------------------------ */
/* Actual conversion                                                   */
/* ------------------------------------------------------------------ */

static char *rebase_dep_path_impl(const char *member_rel, const char *dep_path) {
    if (!dep_path || !dep_path[0]) return ic_dup("", 0);
    if (dep_path[0] == '/') return ic_dup(dep_path, strlen(dep_path));
    const char *rel = (member_rel && member_rel[0] && strcmp(member_rel, "."))
                          ? member_rel
                          : "";
    char *rel_clean = ic_dup(rel, strlen(rel));
    if (!rel_clean) return NULL;
    for (size_t i = 0; rel_clean[i]; i++) {
        if (rel_clean[i] == '\\') rel_clean[i] = '/';
    }
    char *member_path = ic_join("/workspace-root", rel_clean);
    char *target_path = ic_join("/workspace-root", dep_path);
    char *member_abs = member_path ? ic_normalize_abs(member_path) : NULL;
    char *target_abs = target_path ? ic_normalize_abs(target_path) : NULL;
    char *out = (member_abs && target_abs)
                    ? ic_relative_to(member_abs, target_abs)
                    : NULL;
    free(rel_clean);
    free(member_path);
    free(target_path);
    free(member_abs);
    free(target_abs);
    return out;
}

static void comment_dep_line(IStr *sec, const CfPkgTomlEntry *entry,
                             const char *reason) {
    istr_puts(sec, "# ");
    IStr key;
    istr_init(&key);
    char *k = ic_dup(entry->key, entry->key_len);
    if (k) {
        istr_key(&key, k);
        free(k);
    }
    istr_add(sec, key.data ? key.data : entry->key, key.length);
    istr_puts(sec, " = ");
    const CfPkgTomlValue *v = entry->value;
    if (v->kind == CFPKG_TOML_STRING) {
        istr_quote(sec, v->as.string.data, v->as.string.length);
    } else if (v->kind == CFPKG_TOML_TABLE) {
        istr_puts(sec, "{ ... }");
    } else {
        istr_puts(sec, "(unsupported value)");
    }
    istr_puts(sec, "  # TODO: ");
    istr_puts(sec, reason);
    istr_puts(sec, "\n");
    istr_free(&key);
}

static void convert_dependency_entry(Conv *conv, ConvertCtx *ctx, IStr *sec,
                                     const CfPkgTomlEntry *entry,
                                     const char *file, int from_workspace_dep,
                                     DirList *emitted_deps) {
    const char *name = ic_dup(entry->key, entry->key_len);
    if (!name) {
        diag_error(conv, file, entry->line, entry->column, "out of memory");
        return;
    }
    const CfPkgTomlValue *value = entry->value;
    int table_form = value->kind == CFPKG_TOML_TABLE;
    const CfPkgTomlValue *effective = value;
    int effective_from_workspace = from_workspace_dep;
    const CfPkgTomlEntry *effective_entry = entry;

    if (table_form) {
        const CfPkgTomlValue *ws_flag = tget(value, "workspace");
        if (ws_flag && ws_flag->kind == CFPKG_TOML_BOOL && ws_flag->as.boolean) {
            if (!ctx->ws_deps) {
                diag_issue(conv, file, entry->line, entry->column, 1,
                           "dependency '%s' uses workspace = true but no workspace dependencies are available",
                           name);
                if (conv->best_effort)
                    comment_dep_line(sec, entry,
                                     "workspace dependency could not be resolved");
                free((char *)name);
                return;
            }
            const CfPkgTomlEntry *ws_entry = tfind(ctx->ws_deps, name);
            if (!ws_entry) {
                diag_issue(conv, file, entry->line, entry->column, 1,
                           "dependency '%s' is not defined in [workspace.dependencies]",
                           name);
                if (conv->best_effort)
                    comment_dep_line(sec, entry,
                                     "workspace dependency is not defined");
                free((char *)name);
                return;
            }
            for (size_t i = 0; i < value->as.table.count; i++) {
                const CfPkgTomlEntry *field = &value->as.table.entries[i];
                if (field->key_len == 9 &&
                    !memcmp(field->key, "workspace", 9))
                    continue;
                diag_issue(conv, file, field->line, field->column, 1,
                           "dependency '%s': field '%.*s' together with workspace = true is not supported yet",
                           name, (int)field->key_len, field->key);
            }
            effective = ws_entry->value;
            effective_entry = ws_entry;
            effective_from_workspace = 1;
            table_form = effective->kind == CFPKG_TOML_TABLE;
        }
    }

    if (!table_form) {
        if (effective->kind != CFPKG_TOML_STRING) {
            diag_issue(conv, file, entry->line, entry->column, 1,
                       "dependency '%s' must be a version string or a table",
                       name);
            free((char *)name);
            return;
        }
        IStr key;
        istr_init(&key);
        istr_key(&key, name);
        istr_add(sec, key.data ? key.data : name, key.length);
        istr_puts(sec, " = { version = ");
        istr_quote(sec, effective->as.string.data, effective->as.string.length);
        istr_puts(sec, " }\n");
        if (emitted_deps) dirlist_add(emitted_deps, name);
        istr_free(&key);
        free((char *)name);
        return;
    }

    const CfPkgTomlValue *dep = effective;
    const CfPkgTomlEntry *path_entry = tfind(dep, "path");
    const CfPkgTomlEntry *version_entry = tfind(dep, "version");
    const CfPkgTomlEntry *git_entry = tfind(dep, "git");
    const CfPkgTomlEntry *optional_entry = tfind(dep, "optional");
    const CfPkgTomlEntry *features_entry = tfind(dep, "features");
    const CfPkgTomlEntry *default_features_entry =
        tfind(dep, "default-features");
    const CfPkgTomlEntry *package_entry = tfind(dep, "package");
    const CfPkgTomlEntry *registry_entry = tfind(dep, "registry");

    int skip = 0;
    char *package_name = NULL;
    int optional = 0;
    int default_features = 1;
    if (git_entry && git_entry->value->kind != CFPKG_TOML_STRING) {
        diag_issue(conv, file, git_entry->line, git_entry->column, 1,
                   "dependency '%s': git must be a string", name);
        skip = 1;
    }
    if (version_entry && version_entry->value->kind != CFPKG_TOML_STRING) {
        diag_issue(conv, file, version_entry->line, version_entry->column, 1,
                   "dependency '%s': version must be a string", name);
        skip = 1;
    }
    if (registry_entry && registry_entry->value->kind != CFPKG_TOML_STRING) {
        diag_issue(conv, file, registry_entry->line, registry_entry->column, 1,
                   "dependency '%s': registry must be a string", name);
        skip = 1;
    }
    if (package_entry) {
        if (package_entry->value->kind != CFPKG_TOML_STRING) {
            diag_issue(conv, file, package_entry->line, package_entry->column,
                       1, "dependency '%s': package rename must be a string",
                       name);
            skip = 1;
        } else {
            package_name = tget_string(conv, file, package_entry->value,
                                       "dependency package", 1);
            if (!package_name) {
                free((char *)name);
                return;
            }
        }
    }
    if (optional_entry) {
        if (optional_entry->value->kind != CFPKG_TOML_BOOL) {
            diag_issue(conv, file, optional_entry->line,
                       optional_entry->column, 1,
                       "dependency '%s': optional must be a boolean", name);
            skip = 1;
        } else {
            optional = optional_entry->value->as.boolean;
        }
    }
    if (features_entry) {
        if (features_entry->value->kind != CFPKG_TOML_ARRAY) {
            diag_issue(conv, file, features_entry->line,
                       features_entry->column, 1,
                       "dependency '%s': features must be an array of strings",
                       name);
            skip = 1;
        } else {
            for (size_t fi = 0; fi < features_entry->value->as.array.count; fi++) {
                const CfPkgTomlValue *item =
                    features_entry->value->as.array.items[fi];
                if (item->kind != CFPKG_TOML_STRING) {
                    diag_issue(conv, file, item->line, item->column, 1,
                               "dependency '%s': features must contain only strings",
                               name);
                    skip = 1;
                    break;
                }
            }
        }
    }
    if (default_features_entry) {
        const CfPkgTomlValue *v = default_features_entry->value;
        if (v->kind != CFPKG_TOML_BOOL) {
            diag_issue(conv, file, default_features_entry->line,
                       default_features_entry->column, 1,
                       "dependency '%s': default-features must be a boolean",
                       name);
            skip = 1;
        } else {
            default_features = v->as.boolean;
        }
    }
    if (version_entry && path_entry) {
        diag_warn(conv, file, version_entry->line, version_entry->column,
                  "dependency '%s': ignored version field for path dependency",
                  name);
    }
    if (path_entry && !skip) {
        char *raw_path = tget_string(conv, file, path_entry->value,
                                     "dependency path", 1);
        if (!raw_path) {
            free(package_name);
            free((char *)name);
            return;
        }
        char *path = raw_path;
        if (effective_from_workspace) {
            path = rebase_dep_path_impl(ctx->member_rel, raw_path);
            free(raw_path);
        }
        if (!path || !path[0]) {
            diag_error(conv, file, path_entry->value->line,
                       path_entry->value->column,
                       "dependency '%s' has an invalid path", name);
            free(path);
            free(package_name);
            free((char *)name);
            return;
        }
        IStr key;
        istr_init(&key);
        istr_key(&key, name);
        istr_add(sec, key.data ? key.data : name, key.length);
        istr_puts(sec, " = { path = ");
        istr_quote(sec, path, strlen(path));
        if (package_name) {
            istr_puts(sec, ", package = ");
            istr_quote(sec, package_name, strlen(package_name));
        }
        if (optional) istr_puts(sec, ", optional = true");
        if (!default_features)
            istr_puts(sec, ", default-features = false");
        if (features_entry && features_entry->value->kind == CFPKG_TOML_ARRAY &&
            features_entry->value->as.array.count > 0) {
            istr_puts(sec, ", features = [");
            for (size_t fi = 0; fi < features_entry->value->as.array.count;
                 fi++) {
                const CfPkgTomlValue *item =
                    features_entry->value->as.array.items[fi];
                if (fi) istr_puts(sec, ", ");
                istr_quote(sec, item->as.string.data,
                           item->as.string.length);
            }
            istr_puts(sec, "]");
        }
        istr_puts(sec, " }\n");
        if (emitted_deps) dirlist_add(emitted_deps, name);
        istr_free(&key);
        free(path);
    } else if (!skip && (git_entry || version_entry)) {
        IStr key;
        istr_init(&key);
        istr_key(&key, name);
        istr_add(sec, key.data ? key.data : name, key.length);
        istr_puts(sec, " = { ");
        int wrote = 0;
        if (git_entry) {
            const char *g = git_entry->value->as.string.data;
            size_t gl = git_entry->value->as.string.length;
            istr_puts(sec, "git = ");
            istr_quote(sec, g, gl);
            wrote = 1;
        } else if (version_entry) {
            const char *v = version_entry->value->as.string.data;
            size_t vl = version_entry->value->as.string.length;
            istr_puts(sec, "version = ");
            istr_quote(sec, v, vl);
            wrote = 1;
        }
        static const char *const git_fields[] = {"branch", "tag", "rev"};
        if (git_entry) {
            for (size_t gi = 0; gi < 3; gi++) {
                const CfPkgTomlEntry *ge = tfind(dep, git_fields[gi]);
                if (!ge) continue;
                if (ge->value->kind != CFPKG_TOML_STRING) {
                    diag_issue(conv, file, ge->line, ge->column, 1,
                               "dependency '%s': %s must be a string",
                               name, git_fields[gi]);
                    continue;
                }
                if (wrote) istr_puts(sec, ", ");
                istr_puts(sec, git_fields[gi]);
                istr_puts(sec, " = ");
                istr_quote(sec, ge->value->as.string.data,
                           ge->value->as.string.length);
                wrote = 1;
            }
            if (version_entry) {
                if (wrote) istr_puts(sec, ", ");
                istr_puts(sec, "version = ");
                istr_quote(sec, version_entry->value->as.string.data,
                           version_entry->value->as.string.length);
                wrote = 1;
            }
        }
        if (registry_entry) {
            if (wrote) istr_puts(sec, ", ");
            istr_puts(sec, "registry = ");
            istr_quote(sec, registry_entry->value->as.string.data,
                       registry_entry->value->as.string.length);
            wrote = 1;
        }
        if (package_name) {
            if (wrote) istr_puts(sec, ", ");
            istr_puts(sec, "package = ");
            istr_quote(sec, package_name, strlen(package_name));
            wrote = 1;
        }
        if (optional) {
            if (wrote) istr_puts(sec, ", ");
            istr_puts(sec, "optional = true");
            wrote = 1;
        }
        if (!default_features) {
            if (wrote) istr_puts(sec, ", ");
            istr_puts(sec, "default-features = false");
            wrote = 1;
        }
        if (features_entry && features_entry->value->kind == CFPKG_TOML_ARRAY &&
            features_entry->value->as.array.count > 0) {
            if (wrote) istr_puts(sec, ", ");
            istr_puts(sec, "features = [");
            for (size_t fi = 0; fi < features_entry->value->as.array.count;
                 fi++) {
                const CfPkgTomlValue *item =
                    features_entry->value->as.array.items[fi];
                if (fi) istr_puts(sec, ", ");
                istr_quote(sec, item->as.string.data,
                           item->as.string.length);
            }
            istr_puts(sec, "]");
        }
        istr_puts(sec, " }\n");
        if (emitted_deps) dirlist_add(emitted_deps, name);
        istr_free(&key);
    } else if (!skip) {
        diag_issue(conv, file, effective_entry->line, effective_entry->column,
                   1,
                   "dependency '%s' has no path, version or git source",
                   name);
        comment_dep_line(sec, entry,
                         "dependency has no supported source");
    } else if (conv->best_effort) {
        comment_dep_line(sec, entry,
                         "dependency uses fields not supported by cfpkg");
    }
    free(package_name);
    free((char *)name);
}

static int dep_name_already_seen(DirList *seen,
                                 const CfPkgTomlEntry *dep) {
    for (size_t i = 0; i < seen->count; i++) {
        if (strlen(seen->items[i]) == dep->key_len &&
            !memcmp(seen->items[i], dep->key, dep->key_len))
            return 1;
    }
    char *copy = ic_dup(dep->key, dep->key_len);
    if (!copy) return -1;
    if (dirlist_add(seen, copy) != 0) {
        free(copy);
        return -1;
    }
    free(copy);
    return 0;
}

static void convert_dependency_section(Conv *conv, ConvertCtx *ctx, IStr *out,
                                       const CfPkgTomlValue *doc,
                                       const char *section, const char *file,
                                       DirList *emitted_deps) {
    IStr sec;
    istr_init(&sec);
    DirList seen;
    memset(&seen, 0, sizeof(seen));
    const CfPkgTomlEntry *entry = tfind(doc, section);
    if (entry) {
        if (entry->value->kind != CFPKG_TOML_TABLE) {
            diag_error(conv, file, entry->line, entry->column,
                       "[%s] must be a table", section);
        } else {
            for (size_t i = 0; i < entry->value->as.table.count; i++) {
                const CfPkgTomlEntry *dep =
                    &entry->value->as.table.entries[i];
                if (dep_name_already_seen(&seen, dep) != 0) continue;
                convert_dependency_entry(conv, ctx, &sec, dep, file, 0,
                                         emitted_deps);
            }
        }
    }
    const CfPkgTomlEntry *target = tfind(doc, "target");
    if (target && target->value->kind == CFPKG_TOML_TABLE) {
        for (size_t i = 0; i < target->value->as.table.count; i++) {
            const CfPkgTomlEntry *tentry =
                &target->value->as.table.entries[i];
            if (tentry->value->kind != CFPKG_TOML_TABLE) continue;
            const CfPkgTomlEntry *tdeps = tfind(tentry->value, section);
            if (!tdeps) continue;
            if (tdeps->value->kind != CFPKG_TOML_TABLE) {
                diag_error(conv, file, tdeps->line, tdeps->column,
                           "[target.%.*s.%s] must be a table",
                           (int)tentry->key_len, tentry->key, section);
                continue;
            }
            if (tdeps->value->as.table.count > 0) {
                diag_warn(conv, file, tentry->line, tentry->column,
                          "target-specific [%s] under [target.%.*s] applied unconditionally (target conditions are not supported by cfpkg.toml)",
                          section, (int)tentry->key_len, tentry->key);
            }
            for (size_t j = 0; j < tdeps->value->as.table.count; j++) {
                const CfPkgTomlEntry *dep =
                    &tdeps->value->as.table.entries[j];
                int seen_state = dep_name_already_seen(&seen, dep);
                if (seen_state < 0) {
                    diag_error(conv, file, dep->line, dep->column,
                               "out of memory");
                    continue;
                }
                if (seen_state > 0) {
                    diag_warn(conv, file, dep->line, dep->column,
                              "ignoring duplicate target-specific dependency '%.*s'",
                              (int)dep->key_len, dep->key);
                    continue;
                }
                convert_dependency_entry(conv, ctx, &sec, dep, file, 0,
                                         emitted_deps);
            }
        }
    }
    dirlist_free(&seen);
    if (sec.length) {
        istr_printf(out, "\n[%s]\n", section);
        istr_add(out, sec.data, sec.length);
    }
    istr_free(&sec);
}

static void convert_features(Conv *conv, ConvertCtx *ctx, IStr *out,
                             const CfPkgTomlValue *doc, const char *file,
                             const DirList *emitted_deps) {
    const CfPkgTomlEntry *entry = tfind(doc, "features");
    if (!entry) return;
    if (entry->value->kind != CFPKG_TOML_TABLE) {
        diag_error(conv, file, entry->line, entry->column,
                   "[features] must be a table");
        return;
    }
    IStr sec;
    istr_init(&sec);
    size_t emitted_any = 0;
    for (size_t i = 0; i < entry->value->as.table.count; i++) {
        const CfPkgTomlEntry *feat = &entry->value->as.table.entries[i];
        char *fname = ic_dup(feat->key, feat->key_len);
        if (!fname) continue;
        if (!valid_list_name(fname, feat->key_len)) {
            diag_issue(conv, file, feat->line, feat->column, 1,
                       "invalid feature name '%s'", fname);
            istr_printf(&sec, "# skipped invalid feature '%.*s'\n",
                        (int)feat->key_len, feat->key);
            free(fname);
            continue;
        }
        if (feat->value->kind != CFPKG_TOML_ARRAY) {
            diag_error(conv, file, feat->value->line, feat->value->column,
                       "feature '%s' must be an array of strings", fname);
            free(fname);
            continue;
        }
        IStr members;
        istr_init(&members);
        size_t member_count = 0;
        for (size_t j = 0; j < feat->value->as.array.count; j++) {
            const CfPkgTomlValue *item = feat->value->as.array.items[j];
            if (item->kind != CFPKG_TOML_STRING) {
                diag_error(conv, file, item->line, item->column,
                           "feature '%s' members must be strings", fname);
                continue;
            }
            char *member = ic_dup(item->as.string.data,
                                  item->as.string.length);
            if (!member) continue;
            int unsupported = 0;
            if (!strncmp(member, "dep:", 4)) {
                const char *dep_name = member + 4;
                if (!dirlist_contains(emitted_deps, dep_name)) {
                    diag_issue(conv, file, item->line, item->column, 1,
                               "feature '%s' references unavailable dependency '%s'",
                               fname, dep_name);
                    unsupported = 1;
                }
            } else if (strchr(member, '/')) {
                const char *slash = strchr(member, '/');
                size_t dep_len = (size_t)(slash - member);
                if (dep_len > 0 && member[dep_len - 1] == '?') dep_len--;
                char *dep_name = ic_dup(member, dep_len);
                if (dep_name && !dirlist_contains(emitted_deps, dep_name)) {
                    diag_issue(conv, file, item->line, item->column, 1,
                               "feature '%s' references unavailable dependency '%s'",
                               fname, dep_name);
                    unsupported = 1;
                }
                free(dep_name);
            } else if (strcmp(member, "default") != 0 &&
                       !tfind(entry->value, member)) {
                int optional_dep = 0;
                const CfPkgTomlEntry *deps = tfind(doc, "dependencies");
                if (deps && deps->value->kind == CFPKG_TOML_TABLE &&
                    dirlist_contains(emitted_deps, member)) {
                    const CfPkgTomlEntry *dep = tfind(deps->value, member);
                    if (dep && dep->value->kind == CFPKG_TOML_TABLE) {
                        const CfPkgTomlEntry *opt = tfind(dep->value, "optional");
                        if (opt && opt->value->kind == CFPKG_TOML_BOOL &&
                            opt->value->as.boolean)
                            optional_dep = 1;
                        const CfPkgTomlEntry *ws = tfind(dep->value, "workspace");
                        if (!optional_dep && ws &&
                            ws->value->kind == CFPKG_TOML_BOOL &&
                            ws->value->as.boolean && ctx->ws_deps) {
                            const CfPkgTomlEntry *ws_dep =
                                tfind(ctx->ws_deps, member);
                            if (ws_dep &&
                                ws_dep->value->kind == CFPKG_TOML_TABLE) {
                                const CfPkgTomlEntry *ws_opt =
                                    tfind(ws_dep->value, "optional");
                                if (ws_opt &&
                                    ws_opt->value->kind == CFPKG_TOML_BOOL &&
                                    ws_opt->value->as.boolean)
                                    optional_dep = 1;
                            }
                        }
                    }
                }
                if (!optional_dep) {
                    diag_issue(conv, file, item->line, item->column, 1,
                               "feature '%s' references unknown feature '%s'",
                               fname, member);
                    unsupported = 1;
                }
            }
            if (unsupported) {
                if (conv->best_effort)
                    istr_printf(&sec,
                                "# omitted unsupported member '%s' of feature '%s'\n",
                                member, fname);
                free(member);
                continue;
            }
            if (member_count) istr_puts(&members, ", ");
            istr_quote(&members, member, strlen(member));
            member_count++;
            free(member);
        }
        IStr key;
        istr_init(&key);
        istr_key(&key, fname);
        istr_add(&sec, key.data ? key.data : fname, key.length);
        istr_printf(&sec, " = [%s]\n", members.data ? members.data : "");
        istr_free(&key);
        istr_free(&members);
        emitted_any++;
        free(fname);
    }
    if (sec.length) {
        istr_printf(out, "\n[features]\n");
        istr_add(out, sec.data, sec.length);
    }
    (void)emitted_any;
    istr_free(&sec);
}

static void convert_profiles(Conv *conv, IStr *out,
                             const CfPkgTomlValue *doc, const char *file) {
    const CfPkgTomlEntry *profiles = tfind(doc, "profile");
    if (!profiles) return;
    if (profiles->value->kind != CFPKG_TOML_TABLE) {
        diag_warn(conv, file, profiles->line, profiles->column,
                  "ignored [profile] section (not a table)");
        return;
    }
    for (size_t i = 0; i < profiles->value->as.table.count; i++) {
        const CfPkgTomlEntry *profile = &profiles->value->as.table.entries[i];
        char *pname = ic_dup(profile->key, profile->key_len);
        if (!pname) continue;
        if (!valid_list_name(pname, profile->key_len)) {
            diag_warn(conv, file, profile->line, profile->column,
                      "ignored invalid profile name '%s'", pname);
            free(pname);
            continue;
        }
        if (profile->value->kind != CFPKG_TOML_TABLE) {
            diag_warn(conv, file, profile->line, profile->column,
                      "ignored profile '%s' (not a table)", pname);
            free(pname);
            continue;
        }
        int has_debug = 0;
        int debug = 0;
        for (size_t j = 0; j < profile->value->as.table.count; j++) {
            const CfPkgTomlEntry *field =
                &profile->value->as.table.entries[j];
            if (field->key_len == 5 && !memcmp(field->key, "debug", 5)) {
                if (field->value->kind == CFPKG_TOML_BOOL) {
                    has_debug = 1;
                    debug = field->value->as.boolean;
                } else if (field->value->kind == CFPKG_TOML_INTEGER) {
                    has_debug = 1;
                    debug = field->value->as.integer != 0;
                } else {
                    diag_warn(conv, file, field->value->line,
                              field->value->column,
                              "ignored profile.%s.debug (unsupported value)",
                              pname);
                }
            } else {
                diag_warn(conv, file, field->line, field->column,
                          "ignored profile.%s.%.*s", pname,
                          (int)field->key_len, field->key);
            }
        }
        if (has_debug) {
            IStr key;
            istr_init(&key);
            istr_key(&key, pname);
            istr_printf(out, "\n[profile.%s]\ndebug = %s\n",
                        key.data ? key.data : pname, debug ? "true" : "false");
            istr_free(&key);
        }
        free(pname);
    }
}

typedef struct {
    char *name;
    char *path;
} BinSpec;

static void convert_ignored_sections(Conv *conv, const CfPkgTomlValue *doc,
                                     const char *file) {
    static const char *known[] = {"package", "lib", "bin", "dependencies",
                                  "dev-dependencies", "build-dependencies",
                                  "features", "profile", "workspace",
                                  "target", NULL};
    for (size_t i = 0; i < doc->as.table.count; i++) {
        const CfPkgTomlEntry *entry = &doc->as.table.entries[i];
        int is_known = 0;
        for (size_t k = 0; known[k]; k++) {
            if (entry->key_len == strlen(known[k]) &&
                !memcmp(entry->key, known[k], entry->key_len)) {
                is_known = 1;
                break;
            }
        }
        if (is_known) continue;
        char *key = ic_dup(entry->key, entry->key_len);
        if (!key) continue;
        if (!strcmp(key, "patch") || !strcmp(key, "replace")) {
            diag_issue(conv, file, entry->line, entry->column, 1,
                       "[%s] is not supported by cfpkg yet", key);
        } else if (!strcmp(key, "example") || !strcmp(key, "bench") ||
                   !strcmp(key, "test") || !strcmp(key, "badges") ||
                   !strcmp(key, "lints")) {
            diag_warn(conv, file, entry->line, entry->column,
                      "ignored [%s] section (not supported by cfpkg)",
                      key);
        } else {
            diag_warn(conv, file, entry->line, entry->column,
                      "ignored unknown top-level key '%s'", key);
        }
        free(key);
    }
}

static void convert_target_specific_deps(Conv *conv, const CfPkgTomlValue *doc,
                                         const char *file) {
    const CfPkgTomlEntry *target = tfind(doc, "target");
    if (!target) return;
    if (target->value->kind != CFPKG_TOML_TABLE) {
        diag_warn(conv, file, target->line, target->column,
                  "ignored [target] section (not a table)");
        return;
    }
    for (size_t i = 0; i < target->value->as.table.count; i++) {
        const CfPkgTomlEntry *entry = &target->value->as.table.entries[i];
        if (entry->value->kind != CFPKG_TOML_TABLE) continue;
        const CfPkgTomlEntry *build =
            tfind(entry->value, "build-dependencies");
        if (!build) continue;
        if (build->value->kind != CFPKG_TOML_TABLE ||
            build->value->as.table.count > 0) {
            diag_issue(conv, file, entry->line, entry->column, 1,
                       "target-specific build-dependencies under [target.'%.*s'] are not supported yet",
                       (int)entry->key_len, entry->key);
        }
    }
}

static void emit_package_comment_header(IStr *out, const char *src_file,
                                        int best_effort) {
    istr_printf(out, "# Generated by cfpkg import cargo from %s\n", src_file);
    if (best_effort)
        istr_puts(out,
                  "# Best-effort conversion: unsupported entries are commented out.\n");
}

static char *derive_target_name(const char *path) {
    const char *slash = strrchr(path, '/');
    const char *base = slash ? slash + 1 : path;
    const char *dot = strrchr(base, '.');
    size_t len = dot ? (size_t)(dot - base) : strlen(base);
    return ic_dup(base, len);
}

static char *package_file_path(const char *pkg_dir, const char *rel) {
    char *joined = ic_join(pkg_dir, rel);
    return joined;
}

static int convert_package(Conv *conv, ConvertCtx *ctx,
                           const CfPkgTomlValue *doc, const char *src_file,
                           const char *pkg_dir, IStr *out,
                           int include_workspace_in_root,
                           const CfPkgTomlValue *workspace_table) {
    const CfPkgTomlEntry *package_entry = tfind(doc, "package");
    if (!package_entry) return 0;
    if (package_entry->value->kind != CFPKG_TOML_TABLE) {
        diag_error(conv, src_file, package_entry->line,
                   package_entry->column, "[package] must be a table");
        return -1;
    }
    const CfPkgTomlValue *package = package_entry->value;

    /* name and version, supporting workspace inheritance. */
    char *name = NULL;
    const CfPkgTomlEntry *name_entry = tfind(package, "name");
    if (!name_entry) {
        diag_error(conv, src_file, package_entry->line, package_entry->column,
                   "missing package.name");
    } else if (name_entry->value->kind != CFPKG_TOML_STRING) {
        diag_error(conv, src_file, name_entry->value->line,
                   name_entry->value->column, "package.name must be a string");
    } else {
        name = tget_string(conv, src_file, name_entry->value, "package.name",
                           1);
    }
    char *version = NULL;
    const CfPkgTomlEntry *version_entry = tfind(package, "version");
    if (!version_entry) {
        diag_error(conv, src_file, package_entry->line, package_entry->column,
                   "missing package.version");
    } else if (version_entry->value->kind == CFPKG_TOML_STRING) {
        version = tget_string(conv, src_file, version_entry->value,
                              "package.version", 1);
    } else if (version_entry->value->kind == CFPKG_TOML_TABLE) {
        const CfPkgTomlValue *ws = tget(version_entry->value, "workspace");
        if (ws && ws->kind == CFPKG_TOML_BOOL && ws->as.boolean) {
            const CfPkgTomlEntry *ws_version =
                ctx->ws_package ? tfind(ctx->ws_package, "version") : NULL;
            if (!ws_version) {
                diag_error(conv, src_file, version_entry->line,
                           version_entry->column,
                           "package.version inherits from workspace.package but workspace.package.version is missing");
            } else {
                version = tget_string(conv, src_file, ws_version->value,
                                      "workspace.package.version", 1);
            }
        } else {
            diag_error(conv, src_file, version_entry->value->line,
                       version_entry->value->column,
                       "package.version must be a string or workspace = true");
        }
    } else {
        diag_error(conv, src_file, version_entry->value->line,
                   version_entry->value->column,
                   "package.version must be a string or workspace = true");
    }
    if (name && !cfpkg_valid_package_name(name))
        diag_error(conv, src_file, name_entry->value->line,
                   name_entry->value->column,
                   "package name '%s' is not representable as a cfabric package name",
                   name);
    if (version && !cfpkg_valid_semver(version))
        diag_error(conv, src_file, version_entry->value->line,
                   version_entry->value->column,
                   "package version '%s' is not a valid cfabric version",
                   version);
    if (!name || !version) {
        free(name);
        free(version);
        return 0;
    }

    for (size_t i = 0; i < package->as.table.count; i++) {
        const CfPkgTomlEntry *entry = &package->as.table.entries[i];
        static const char *ignored[] = {
            "edition", "authors", "description", "license", "license-file",
            "repository", "homepage", "documentation", "readme", "keywords",
            "categories", "publish", "rust-version", "links", "exclude",
            "include", "default-run", "autobins", "autoexamples",
            "autotests", "autobenches", "autolib", "resolver", "metadata",
            "workspace", NULL};
        int handled = entry->key_len == 4 && !memcmp(entry->key, "name", 4);
        if (entry->key_len == 7 && !memcmp(entry->key, "version", 7))
            handled = 1;
        if (entry->key_len == 5 && !memcmp(entry->key, "build", 5))
            handled = 1;
        if (entry->key_len == 4 && !memcmp(entry->key, "kind", 4))
            handled = 1;
        if (!handled) {
            int known = 0;
            for (size_t k = 0; ignored[k]; k++) {
                if (entry->key_len == strlen(ignored[k]) &&
                    !memcmp(entry->key, ignored[k], entry->key_len)) {
                    diag_warn(conv, src_file, entry->line, entry->column,
                              "ignored package.%.*s",
                              (int)entry->key_len, entry->key);
                    known = 1;
                    break;
                }
            }
            if (!known)
                diag_warn(conv, src_file, entry->line, entry->column,
                          "ignored unknown package field '%.*s'",
                          (int)entry->key_len, entry->key);
        }
    }

    /* Targets. */
    int has_lib_entry = tfind(doc, "lib") != NULL;
    char *lib_name = NULL, *lib_path = NULL;
    int lib_ok = 0;
    if (has_lib_entry) {
        const CfPkgTomlEntry *lib_entry = tfind(doc, "lib");
        if (lib_entry->value->kind != CFPKG_TOML_TABLE) {
            diag_error(conv, src_file, lib_entry->line, lib_entry->column,
                       "[lib] must be a table");
        } else {
            const CfPkgTomlValue *lib = lib_entry->value;
            const CfPkgTomlEntry *ln = tfind(lib, "name");
            const CfPkgTomlEntry *lp = tfind(lib, "path");
            const CfPkgTomlEntry *ct = tfind(lib, "crate-type");
            if (ln)
                lib_name = tget_string(conv, src_file, ln->value, "lib.name",
                                       1);
            if (lp)
                lib_path = tget_string(conv, src_file, lp->value, "lib.path",
                                       1);
            if (ct) {
                if (ct->value->kind != CFPKG_TOML_ARRAY) {
                    diag_error(conv, src_file, ct->line, ct->column,
                               "lib.crate-type must be an array of strings");
                } else {
                    for (size_t j = 0; j < ct->value->as.array.count; j++) {
                        const CfPkgTomlValue *item =
                            ct->value->as.array.items[j];
                        if (item->kind != CFPKG_TOML_STRING) continue;
                        if (strcmp(item->as.string.data, "lib") &&
                            strcmp(item->as.string.data, "rlib")) {
                            diag_issue(conv, src_file, item->line,
                                       item->column, 1,
                                       "lib.crate-type '%.*s' is not supported yet",
                                       (int)item->as.string.length,
                                       item->as.string.data);
                        }
                    }
                }
            }
            if (!lib_name) lib_name = ic_dup(name, strlen(name));
            if (!lib_path) lib_path = ic_dup("src/lib.rs", 10);
            if (lib_name && !cfpkg_valid_package_name(lib_name))
                diag_error(conv, src_file, lib_entry->line, lib_entry->column,
                           "invalid lib.name '%s'", lib_name);
            if (lib_path && lib_path[0] == '/')
                diag_error(conv, src_file, lib_entry->line, lib_entry->column,
                           "lib.path must be relative");
            lib_ok = lib_name && lib_path;
        }
    }

    BinSpec *bins = NULL;
    size_t bin_count = 0, bin_cap = 0;
    const CfPkgTomlEntry *bin_entry = tfind(doc, "bin");
    if (bin_entry) {
        if (bin_entry->value->kind == CFPKG_TOML_ARRAY) {
            for (size_t i = 0; i < bin_entry->value->as.array.count; i++) {
                const CfPkgTomlValue *item = bin_entry->value->as.array.items[i];
                if (item->kind != CFPKG_TOML_TABLE) {
                    diag_error(conv, src_file, item->line, item->column,
                               "[[bin]] entries must be tables");
                    continue;
                }
                const CfPkgTomlEntry *bn = tfind(item, "name");
                const CfPkgTomlEntry *bp = tfind(item, "path");
                char *bname = bn
                                  ? tget_string(conv, src_file, bn->value,
                                                "bin.name", 1)
                                  : NULL;
                char *bpath = bp
                                  ? tget_string(conv, src_file, bp->value,
                                                "bin.path", 1)
                                  : NULL;
                if (!bpath && bname) {
                    char *cand = package_file_path(pkg_dir, "src/main.rs");
                    if (bin_count == 0 && bin_entry->value->as.array.count == 1 &&
                        cand && cfpkg_is_regular_file(cand)) {
                        bpath = ic_dup("src/main.rs", 11);
                    } else {
                        char rel[512];
                        snprintf(rel, sizeof(rel), "src/bin/%s.rs", bname);
                        char *cand2 = package_file_path(pkg_dir, rel);
                        if (cand2 && cfpkg_is_regular_file(cand2))
                            bpath = ic_dup(rel, strlen(rel));
                        free(cand2);
                    }
                    free(cand);
                }
                if (!bname && bpath) bname = derive_target_name(bpath);
                if (!bname) bname = ic_dup(name, strlen(name));
                if (!bpath) {
                    diag_error(conv, src_file, item->line, item->column,
                               "binary target '%s' is missing a path",
                               bname ? bname : "?");
                }
                if (bname && bin_count == bin_cap) {
                    size_t cap = bin_cap ? bin_cap * 2 : 4;
                    BinSpec *grown = (BinSpec *)realloc(bins, cap * sizeof(*grown));
                    if (grown) {
                        bins = grown;
                        bin_cap = cap;
                    }
                }
                if (bname && bpath && bin_count < bin_cap) {
                    bins[bin_count].name = bname;
                    bins[bin_count].path = bpath;
                    bin_count++;
                    bname = NULL;
                    bpath = NULL;
                }
                free(bname);
                free(bpath);
                for (size_t k = 0; k < item->as.table.count; k++) {
                    const CfPkgTomlEntry *field = &item->as.table.entries[k];
                    if ((field->key_len == 4 && !memcmp(field->key, "name", 4)) ||
                        (field->key_len == 4 && !memcmp(field->key, "path", 4)))
                        continue;
                    diag_warn(conv, src_file, field->line, field->column,
                              "ignored bin.%.*s", (int)field->key_len,
                              field->key);
                }
            }
        } else if (bin_entry->value->kind == CFPKG_TOML_TABLE) {
            /* Single [bin] table accepted as a convenience. */
            const CfPkgTomlValue *item = bin_entry->value;
            const CfPkgTomlEntry *bn = tfind(item, "name");
            const CfPkgTomlEntry *bp = tfind(item, "path");
            char *bname = bn ? tget_string(conv, src_file, bn->value,
                                           "bin.name", 1)
                             : ic_dup(name, strlen(name));
            char *bpath = bp ? tget_string(conv, src_file, bp->value,
                                           "bin.path", 1)
                             : ic_dup("src/main.rs", 11);
            if (bname && bpath) {
                bins = (BinSpec *)calloc(1, sizeof(*bins));
                if (bins) {
                    bins[0].name = bname;
                    bins[0].path = bpath;
                    bin_count = 1;
                }
            } else {
                free(bname);
                free(bpath);
            }
        } else {
            diag_error(conv, src_file, bin_entry->line, bin_entry->column,
                       "[[bin]] must be an array of tables");
        }
    }

    /* Auto-discovery of src/lib.rs, src/main.rs, and src/bin entry points. */
    const CfPkgTomlEntry *autolib = tfind(package, "autolib");
    int auto_lib = !(autolib && autolib->value->kind == CFPKG_TOML_BOOL &&
                     !autolib->value->as.boolean);
    if (!has_lib_entry && auto_lib) {
        char *libfile = package_file_path(pkg_dir, "src/lib.rs");
        if (libfile && cfpkg_is_regular_file(libfile)) {
            lib_name = ic_dup(name, strlen(name));
            lib_path = ic_dup("src/lib.rs", 11);
            lib_ok = lib_name && lib_path;
        }
        free(libfile);
    }
    const CfPkgTomlEntry *autobins = tfind(package, "autobins");
    int auto_bins = !(autobins && autobins->value->kind == CFPKG_TOML_BOOL &&
                      !autobins->value->as.boolean);
    if (bin_count == 0 && !bin_entry && auto_bins) {
        char *mainfile = package_file_path(pkg_dir, "src/main.rs");
        if (mainfile && cfpkg_is_regular_file(mainfile)) {
            bins = (BinSpec *)calloc(1, sizeof(*bins));
            if (bins) {
                bins[0].name = ic_dup(name, strlen(name));
                bins[0].path = ic_dup("src/main.rs", 11);
                if (bins[0].name && bins[0].path) {
                    bin_count = 1;
                    bin_cap = 1;
                } else {
                    free(bins[0].name);
                    free(bins[0].path);
                    free(bins);
                    bins = NULL;
                }
            }
        }
        free(mainfile);
        char *bindir = package_file_path(pkg_dir, "src/bin");
        DIR *dir = bindir ? opendir(bindir) : NULL;
        if (dir) {
            DirList files;
            memset(&files, 0, sizeof(files));
            struct dirent *entry;
            while ((entry = readdir(dir)) != NULL) {
                size_t l = strlen(entry->d_name);
                if (entry->d_name[0] == '.' || l <= 3 ||
                    strcmp(entry->d_name + l - 3, ".rs"))
                    continue;
                dirlist_add(&files, entry->d_name);
            }
            closedir(dir);
            if (files.count > 1)
                qsort(files.items, files.count, sizeof(*files.items),
                      cmp_str_ptr);
            for (size_t i = 0; i < files.count; i++) {
                char *bn = derive_target_name(files.items[i]);
                char rel[512];
                snprintf(rel, sizeof(rel), "src/bin/%s", files.items[i]);
                if (bin_count >= bin_cap) {
                    size_t cap = bin_cap ? bin_cap * 2 : 4;
                    BinSpec *grown =
                        (BinSpec *)realloc(bins, cap * sizeof(*grown));
                    if (grown) {
                        bins = grown;
                        bin_cap = cap;
                    }
                }
                if (bn && bin_count < bin_cap) {
                    bins[bin_count].name = bn;
                    bins[bin_count].path = ic_dup(rel, strlen(rel));
                    if (bins[bin_count].path) bin_count++;
                    else free(bn);
                } else {
                    free(bn);
                }
            }
            dirlist_free(&files);
        }
        free(bindir);
    }

    if (!lib_ok && bin_count == 0) {
        diag_error(conv, src_file, package_entry->line, package_entry->column,
                   "package '%s' has no library or binary target",
                   name);
    }

    /* Build scripts: auto-detected build.rs works without a directive. */
    int build_false = 0;
    char *build_path_value = NULL;
    const CfPkgTomlEntry *build_field = tfind(package, "build");
    if (build_field) {
        if (build_field->value->kind == CFPKG_TOML_BOOL) {
            build_false = !build_field->value->as.boolean;
        } else if (build_field->value->kind == CFPKG_TOML_STRING) {
            char *raw = tget_string(conv, src_file, build_field->value,
                                    "package.build", 1);
            if (raw) {
                int relative = raw[0] && raw[0] != '/';
                const char *seg = raw;
                while (relative) {
                    const char *slash = strchr(seg, '/');
                    size_t slen = slash ? (size_t)(slash - seg) : strlen(seg);
                    if (slen == 2 && seg[0] == '.' && seg[1] == '.') {
                        relative = 0;
                        break;
                    }
                    if (!slash) break;
                    seg = slash + 1;
                }
                if (!relative) {
                    diag_error(conv, src_file, build_field->value->line,
                               build_field->value->column,
                               "package.build path '%s' must be relative and stay inside the package",
                               raw);
                    free(raw);
                } else {
                    build_path_value = raw;
                }
            }
        } else {
            diag_error(conv, src_file, build_field->value->line,
                       build_field->value->column,
                       "package.build must be a path string or false");
        }
    }
    /* Emit manifest. */
    emit_package_comment_header(out, src_file, conv->best_effort);
    istr_puts(out, "\n[package]\n");
    istr_puts(out, "name = ");
    istr_quote(out, name, strlen(name));
    istr_puts(out, "\nversion = ");
    istr_quote(out, version, strlen(version));
    istr_puts(out, "\nlanguage = \"rust\"\nkind = ");
    istr_puts(out, (lib_ok && bin_count == 0) ? "\"lib\"\n" : "\"bin\"\n");
    if (build_false) {
        istr_puts(out, "build = false\n");
    } else if (build_path_value) {
        istr_puts(out, "build = ");
        istr_quote(out, build_path_value, strlen(build_path_value));
        istr_puts(out, "\n");
    }
    if (lib_ok) {
        istr_puts(out, "\n[lib]\nname = ");
        istr_quote(out, lib_name, strlen(lib_name));
        istr_puts(out, "\npath = ");
        istr_quote(out, lib_path, strlen(lib_path));
        istr_puts(out, "\n");
    }
    for (size_t i = 0; i < bin_count; i++) {
        istr_puts(out, "\n[[bin]]\nname = ");
        istr_quote(out, bins[i].name, strlen(bins[i].name));
        istr_puts(out, "\npath = ");
        istr_quote(out, bins[i].path, strlen(bins[i].path));
        istr_puts(out, "\n");
    }

    DirList emitted_deps;
    memset(&emitted_deps, 0, sizeof(emitted_deps));
    convert_dependency_section(conv, ctx, out, doc, "dependencies", src_file,
                               &emitted_deps);
    convert_dependency_section(conv, ctx, out, doc, "dev-dependencies",
                               src_file, NULL);

    const CfPkgTomlEntry *build_deps = tfind(doc, "build-dependencies");
    if (build_deps) {
        if (build_deps->value->kind != CFPKG_TOML_TABLE) {
            diag_error(conv, src_file, build_deps->line, build_deps->column,
                       "[build-dependencies] must be a table");
        } else if (build_deps->value->as.table.count > 0) {
            diag_issue(conv, src_file, build_deps->line, build_deps->column,
                       1, "build-dependencies are not supported yet");
            if (conv->best_effort) {
                istr_puts(out, "\n# TODO: build-dependencies are not supported yet:\n");
                for (size_t i = 0; i < build_deps->value->as.table.count; i++) {
                    const CfPkgTomlEntry *dep =
                        &build_deps->value->as.table.entries[i];
                    IStr line;
                    istr_init(&line);
                    comment_dep_line(&line, dep,
                                     "build-dependencies are not supported yet");
                    istr_add(out, line.data, line.length);
                    istr_free(&line);
                }
            }
        }
    }

    convert_features(conv, ctx, out, doc, src_file, &emitted_deps);
    dirlist_free(&emitted_deps);
    convert_profiles(conv, out, doc, src_file);
    convert_target_specific_deps(conv, doc, src_file);
    convert_ignored_sections(conv, doc, src_file);

    if (include_workspace_in_root && workspace_table) {
        istr_puts(out, "\n[workspace]\n");
        const CfPkgTomlEntry *members = tfind(workspace_table, "members");
        if (members && members->value->kind == CFPKG_TOML_ARRAY) {
            istr_puts(out, "members = [");
            for (size_t i = 0; i < members->value->as.array.count; i++) {
                const CfPkgTomlValue *item = members->value->as.array.items[i];
                if (item->kind != CFPKG_TOML_STRING) continue;
                if (i) istr_puts(out, ", ");
                istr_quote(out, item->as.string.data, item->as.string.length);
            }
            istr_puts(out, "]\n");
        }
        const CfPkgTomlEntry *exclude = tfind(workspace_table, "exclude");
        if (exclude && exclude->value->kind == CFPKG_TOML_ARRAY) {
            istr_puts(out, "exclude = [");
            for (size_t i = 0; i < exclude->value->as.array.count; i++) {
                const CfPkgTomlValue *item = exclude->value->as.array.items[i];
                if (item->kind != CFPKG_TOML_STRING) continue;
                if (i) istr_puts(out, ", ");
                istr_quote(out, item->as.string.data, item->as.string.length);
            }
            istr_puts(out, "]\n");
        }
        const CfPkgTomlEntry *default_members =
            tfind(workspace_table, "default-members");
        if (default_members &&
            default_members->value->kind == CFPKG_TOML_ARRAY) {
            istr_puts(out, "default-members = [");
            for (size_t i = 0; i < default_members->value->as.array.count;
                 i++) {
                const CfPkgTomlValue *item =
                    default_members->value->as.array.items[i];
                if (item->kind != CFPKG_TOML_STRING) continue;
                if (i) istr_puts(out, ", ");
                istr_quote(out, item->as.string.data, item->as.string.length);
            }
            istr_puts(out, "]\n");
        }
    }

    for (size_t i = 0; i < bin_count; i++) {
        free(bins[i].name);
        free(bins[i].path);
    }
    free(bins);
    free(lib_name);
    free(lib_path);
    free(name);
    free(version);
    free(build_path_value);
    return 0;
}

static int emit_workspace_only_manifest(Conv *conv, const CfPkgTomlValue *ws,
                                        const char *file, IStr *out) {
    const CfPkgTomlEntry *members = tfind(ws, "members");
    if (!members || members->value->kind != CFPKG_TOML_ARRAY ||
        members->value->as.array.count == 0) {
        diag_error(conv, file, ws->line, ws->column,
                   "virtual workspace requires non-empty [workspace] members");
        return -1;
    }
    istr_puts(out, "\n[workspace]\nmembers = [");
    for (size_t i = 0; i < members->value->as.array.count; i++) {
        const CfPkgTomlValue *item = members->value->as.array.items[i];
        if (item->kind != CFPKG_TOML_STRING) continue;
        if (i) istr_puts(out, ", ");
        istr_quote(out, item->as.string.data, item->as.string.length);
    }
    istr_puts(out, "]\n");
    const CfPkgTomlEntry *exclude = tfind(ws, "exclude");
    if (exclude && exclude->value->kind == CFPKG_TOML_ARRAY) {
        istr_puts(out, "exclude = [");
        for (size_t i = 0; i < exclude->value->as.array.count; i++) {
            const CfPkgTomlValue *item = exclude->value->as.array.items[i];
            if (item->kind != CFPKG_TOML_STRING) continue;
            if (i) istr_puts(out, ", ");
            istr_quote(out, item->as.string.data, item->as.string.length);
        }
        istr_puts(out, "]\n");
    }
    const CfPkgTomlEntry *default_members = tfind(ws, "default-members");
    if (default_members &&
        default_members->value->kind == CFPKG_TOML_ARRAY) {
        istr_puts(out, "default-members = [");
        for (size_t i = 0; i < default_members->value->as.array.count; i++) {
            const CfPkgTomlValue *item =
                default_members->value->as.array.items[i];
            if (item->kind != CFPKG_TOML_STRING) continue;
            if (i) istr_puts(out, ", ");
            istr_quote(out, item->as.string.data, item->as.string.length);
        }
        istr_puts(out, "]\n");
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Driver                                                              */
/* ------------------------------------------------------------------ */

typedef struct {
    char *path;
    IStr content;
} OutFile;

typedef struct {
    OutFile *items;
    size_t count;
    size_t capacity;
} OutList;

static int outlist_add(OutList *list, const char *path, IStr *content) {
    if (list->count == list->capacity) {
        size_t cap = list->capacity ? list->capacity * 2 : 4;
        OutFile *grown = (OutFile *)realloc(list->items, cap * sizeof(*grown));
        if (!grown) return -1;
        list->items = grown;
        list->capacity = cap;
    }
    OutFile *f = &list->items[list->count++];
    f->path = ic_dup(path, strlen(path));
    f->content = *content;
    memset(content, 0, sizeof(*content));
    return f->path ? 0 : -1;
}

static void outlist_free(OutList *list) {
    for (size_t i = 0; i < list->count; i++) {
        free(list->items[i].path);
        istr_free(&list->items[i].content);
    }
    free(list->items);
    memset(list, 0, sizeof(*list));
}

static CfPkgTomlValue *parse_cargo_file(Conv *conv, const char *path) {
    char *source = NULL;
    size_t length = 0;
    char error[512];
    if (cfpkg_read_file(path, &source, &length, error, sizeof(error)) != 0) {
        diag_error(conv, path, 1, 1, "%s", error);
        return NULL;
    }
    CfPkgTomlValue *root = NULL;
    CfPkgTomlError terr;
    if (cfpkg_toml_parse(source, length, &root, &terr) != 0) {
        diag_error(conv, path, terr.line, terr.column, "%s", terr.message);
        free(source);
        return NULL;
    }
    free(source);
    return root;
}

static char *find_cargo_upward(void) {
    char cwd[4096];
    if (!getcwd(cwd, sizeof(cwd))) return NULL;
    char *dir = ic_dup(cwd, strlen(cwd));
    while (dir) {
        char *cand = ic_join(dir, "Cargo.toml");
        if (cand && cfpkg_is_regular_file(cand)) {
            free(dir);
            return cand;
        }
        free(cand);
        char *slash = strrchr(dir, '/');
        if (!slash || (slash == dir)) {
            if (slash == dir && dir[1] == '\0') break;
            if (!slash) break;
            dir[1] = '\0';
            continue;
        }
        *slash = '\0';
    }
    free(dir);
    return NULL;
}

static void import_help(FILE *out) {
    fputs("Usage: cfpkg import cargo [options] [Cargo.toml]\n"
          "\n"
          "Convert a Cargo manifest (or workspace) to cfpkg.toml.\n"
          "Existing Cargo.toml, Cargo.lock and sources are left untouched.\n"
          "\n"
          "Options:\n"
          "  --workspace     Convert the workspace root and all member packages\n"
          "  --dry-run       Print generated manifests without writing files\n"
          "  --print         Alias for --dry-run\n"
          "  --force         Overwrite an existing cfpkg.toml\n"
          "  --best-effort   Comment out unsupported deps and continue when possible\n"
          "  -h, --help      Show this help\n",
          out);
}

int cfpkg_cmd_import_cargo(int argc, char **argv) {
    int dry_run = 0, force = 0, workspace = 0, best_effort = 0;
    const char *path_arg = NULL;
    for (int i = 2; i < argc; i++) {
        const char *arg = argv[i];
        if (!strcmp(arg, "-h") || !strcmp(arg, "--help")) {
            import_help(stdout);
            return 0;
        }
        if (!strcmp(arg, "--dry-run") || !strcmp(arg, "--print")) {
            dry_run = 1;
            continue;
        }
        if (!strcmp(arg, "--force")) {
            force = 1;
            continue;
        }
        if (!strcmp(arg, "--workspace")) {
            workspace = 1;
            continue;
        }
        if (!strcmp(arg, "--best-effort")) {
            best_effort = 1;
            continue;
        }
        if (arg[0] == '-' && arg[1]) {
            fprintf(stderr, "cfpkg: error: unknown option '%s'\n", arg);
            return 2;
        }
        if (path_arg) {
            fprintf(stderr, "cfpkg: error: unexpected argument '%s'\n", arg);
            return 2;
        }
        path_arg = arg;
    }
    char *manifest_path = NULL;
    if (path_arg) {
        if (cfpkg_is_directory(path_arg)) {
            manifest_path = ic_join(path_arg, "Cargo.toml");
        } else {
            manifest_path = ic_dup(path_arg, strlen(path_arg));
        }
        if (!manifest_path || !cfpkg_is_regular_file(manifest_path)) {
            fprintf(stderr, "cfpkg: error: cannot open Cargo manifest '%s'\n",
                    path_arg ? path_arg : "Cargo.toml");
            free(manifest_path);
            return 1;
        }
    } else {
        manifest_path = find_cargo_upward();
        if (!manifest_path) {
            fprintf(stderr,
                    "cfpkg: error: could not find Cargo.toml in current directory or any parent\n");
            return 1;
        }
    }
    char *abs_manifest = ic_normalize_abs(manifest_path);
    char *root_dir = ic_dirname(abs_manifest ? abs_manifest : manifest_path);
    free(abs_manifest);
    if (!root_dir) {
        fprintf(stderr, "cfpkg: error: out of memory\n");
        free(manifest_path);
        return 1;
    }

    Conv conv;
    memset(&conv, 0, sizeof(conv));
    conv.best_effort = best_effort;
    OutList outputs;
    memset(&outputs, 0, sizeof(outputs));

    CfPkgTomlValue *root_doc = parse_cargo_file(&conv, manifest_path);
    if (!root_doc) {
        diag_print(&conv);
        conv_free(&conv);
        free(manifest_path);
        free(root_dir);
        return 1;
    }
    int has_ws = tfind(root_doc, "workspace") != NULL;
    int has_pkg = tfind(root_doc, "package") != NULL;
    const CfPkgTomlValue *ws_table = NULL;
    const CfPkgTomlValue *ws_package = NULL;
    const CfPkgTomlValue *ws_deps = NULL;
    if (has_ws) {
        const CfPkgTomlEntry *ws_entry = tfind(root_doc, "workspace");
        if (ws_entry->value->kind != CFPKG_TOML_TABLE) {
            diag_error(&conv, manifest_path, ws_entry->line, ws_entry->column,
                       "[workspace] must be a table");
        } else {
            ws_table = ws_entry->value;
            const CfPkgTomlEntry *wp = tfind(ws_table, "package");
            const CfPkgTomlEntry *wd = tfind(ws_table, "dependencies");
            if (wp) {
                if (wp->value->kind == CFPKG_TOML_TABLE)
                    ws_package = wp->value;
                else
                    diag_error(&conv, manifest_path, wp->line, wp->column,
                               "[workspace.package] must be a table");
            }
            if (wd) {
                if (wd->value->kind == CFPKG_TOML_TABLE)
                    ws_deps = wd->value;
                else
                    diag_error(&conv, manifest_path, wd->line, wd->column,
                               "[workspace.dependencies] must be a table");
            }
            for (size_t i = 0; i < ws_table->as.table.count; i++) {
                const CfPkgTomlEntry *field = &ws_table->as.table.entries[i];
                if ((field->key_len == 7 && !memcmp(field->key, "members", 7)) ||
                    (field->key_len == 7 && !memcmp(field->key, "exclude", 7)) ||
                    (field->key_len == 15 &&
                     !memcmp(field->key, "default-members", 15)) ||
                    (field->key_len == 7 && !memcmp(field->key, "package", 7)) ||
                    (field->key_len == 12 &&
                     !memcmp(field->key, "dependencies", 12)))
                    continue;
                diag_warn(&conv, manifest_path, field->line, field->column,
                          "ignored workspace.%.*s", (int)field->key_len,
                          field->key);
            }
        }
    }

    if (has_ws && !has_pkg && !workspace) {
        diag_error(&conv, manifest_path, 1, 1,
                   "this is a virtual Cargo workspace (no [package]); pass --workspace to convert its members");
    }

    int first_status = 0;
    if (has_ws && workspace && ws_table) {
        ConvertCtx root_ctx;
        memset(&root_ctx, 0, sizeof(root_ctx));
        root_ctx.conv = &conv;
        root_ctx.root_doc_file = manifest_path;
        root_ctx.ws_package = ws_package;
        root_ctx.ws_deps = ws_deps;
        root_ctx.member_rel = "";
        IStr root_content;
        istr_init(&root_content);
        if (has_pkg) {
            if (convert_package(&conv, &root_ctx, root_doc, manifest_path,
                                root_dir, &root_content, 1, ws_table) != 0)
                first_status = 1;
        } else {
            emit_package_comment_header(&root_content, manifest_path,
                                        best_effort);
            if (emit_workspace_only_manifest(&conv, ws_table, manifest_path,
                                             &root_content) != 0)
                first_status = 1;
        }
        char *root_out = ic_join(root_dir, cfpkg_manifest_name(root_dir));
        if (!root_out || outlist_add(&outputs, root_out, &root_content) != 0) {
            diag_error(&conv, manifest_path, 1, 1, "out of memory");
            istr_free(&root_content);
        }
        free(root_out);
        istr_free(&root_content);

        DirList members;
        memset(&members, 0, sizeof(members));
        if (workspace_member_dirs(&conv, root_dir, ws_table, manifest_path,
                                  &members) == 0) {
            for (size_t i = 0; i < members.count; i++) {
                char *member_cargo = ic_join(members.items[i], "Cargo.toml");
                CfPkgTomlValue *member_doc =
                    member_cargo ? parse_cargo_file(&conv, member_cargo) : NULL;
                if (!member_doc) {
                    free(member_cargo);
                    continue;
                }
                if (!tfind(member_doc, "package")) {
                    diag_error(&conv, member_cargo, 1, 1,
                               "workspace member has no [package] table");
                    cfpkg_toml_free(member_doc);
                    free(member_cargo);
                    continue;
                }
                ConvertCtx member_ctx;
                memset(&member_ctx, 0, sizeof(member_ctx));
                member_ctx.conv = &conv;
                member_ctx.root_doc_file = manifest_path;
                member_ctx.ws_package = ws_package;
                member_ctx.ws_deps = ws_deps;
                char *rel = ic_relative_to(root_dir, members.items[i]);
                member_ctx.member_rel = rel ? rel : "";
                IStr content;
                istr_init(&content);
                if (convert_package(&conv, &member_ctx, member_doc,
                                    member_cargo, members.items[i], &content,
                                    0, NULL) != 0)
                    first_status = 1;
                char *out_path = ic_join(members.items[i], cfpkg_manifest_name(members.items[i]));
                if (!out_path ||
                    outlist_add(&outputs, out_path, &content) != 0) {
                    diag_error(&conv, member_cargo, 1, 1, "out of memory");
                    istr_free(&content);
                }
                free(out_path);
                istr_free(&content);
                free(rel);
                cfpkg_toml_free(member_doc);
                free(member_cargo);
            }
            dirlist_free(&members);
        }
    } else {
        if (!has_pkg) {
            if (!(has_ws && !workspace))
                diag_error(&conv, manifest_path, 1, 1,
                           "manifest has no [package] table");
        } else {
            ConvertCtx ctx;
            memset(&ctx, 0, sizeof(ctx));
            ctx.conv = &conv;
            ctx.root_doc_file = manifest_path;
            ctx.ws_package = ws_package;
            ctx.ws_deps = ws_deps;
            ctx.member_rel = "";
            IStr content;
            istr_init(&content);
            if (convert_package(&conv, &ctx, root_doc, manifest_path,
                                root_dir, &content, 0, NULL) != 0)
                first_status = 1;
            char *out_path = ic_join(root_dir, cfpkg_manifest_name(root_dir));
            if (!out_path || outlist_add(&outputs, out_path, &content) != 0) {
                diag_error(&conv, manifest_path, 1, 1, "out of memory");
                istr_free(&content);
            }
            free(out_path);
            istr_free(&content);
        }
    }
    cfpkg_toml_free(root_doc);

    /* Refuse overwriting existing manifests unless --force (dry runs only print). */
    if (!force && !dry_run) {
        for (size_t i = 0; i < outputs.count; i++) {
            if (cfpkg_path_exists(outputs.items[i].path)) {
                diag_error(&conv, outputs.items[i].path, 1, 1,
                           "manifest already exists (use --force to overwrite)");
            }
        }
    }
    diag_print(&conv);
    if (conv.errors > 0 || first_status != 0) {
        outlist_free(&outputs);
        conv_free(&conv);
        free(manifest_path);
        free(root_dir);
        return 1;
    }
    if (dry_run) {
        for (size_t i = 0; i < outputs.count; i++) {
            printf("=== %s ===\n%s", outputs.items[i].path,
                   outputs.items[i].content.data ? outputs.items[i].content.data
                                                 : "");
            if (outputs.items[i].content.length == 0 ||
                outputs.items[i].content.data[outputs.items[i].content.length - 1] != '\n')
                printf("\n");
        }
    } else {
        for (size_t i = 0; i < outputs.count; i++) {
            char error[512];
            if (cfpkg_write_file(outputs.items[i].path,
                                 outputs.items[i].content.data
                                     ? outputs.items[i].content.data
                                     : "",
                                 outputs.items[i].content.length, error,
                                 sizeof(error)) != 0) {
                fprintf(stderr, "cfpkg: error: %s\n", error);
                outlist_free(&outputs);
                conv_free(&conv);
                free(manifest_path);
                free(root_dir);
                return 1;
            }
            printf("Wrote %s\n", outputs.items[i].path);
        }
    }
    outlist_free(&outputs);
    conv_free(&conv);
    free(manifest_path);
    free(root_dir);
    return 0;
}
