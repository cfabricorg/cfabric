#define _XOPEN_SOURCE 700
#include "catalog.h"
#include <ctype.h>
#include <dirent.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void *allocate(size_t size) {
    void *p = calloc(1, size);
    if (!p) {
        perror("cfdoc");
        exit(1);
    }
    return p;
}

char *cf_catalog_read(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    long n;
    char *s = NULL;
    if (!fseek(f, 0, SEEK_END) && (n = ftell(f)) >= 0 && n <= 8 * 1024 * 1024 && !fseek(f, 0, SEEK_SET)) {
        s = allocate(n + 1);
        if (fread(s, 1, n, f) != (size_t)n || memchr(s, 0, n)) {
            free(s);
            s = NULL;
        }
    }
    fclose(f);
    return s;
}

static char *trim(char *s) {
    while (isspace((unsigned char)*s))
        s++;
    size_t n = strlen(s);
    while (n && isspace((unsigned char)s[n - 1]))
        s[--n] = 0;
    return s;
}

static Symbol *add(Symbol **at, const char *kind, const char *name, const char *owner, unsigned line) {
    while (*at && (*at)->line <= line)
        at = &(*at)->next;
    Symbol *s = allocate(sizeof(*s));
    s->next = *at;
    *at = s;
    s->kind = kind;
    s->name = strdup(name);
    s->owner = strdup(owner);
    s->line = line;
    return s;
}

/* Use exact spelling positions where possible, including definitions whose
 * opening brace is on a different line. */
static bool functions(CfProject *project, Module *m, const char *path) {
    FILE *f = tmpfile();
    if (!f) return false;
    bool ok = cf_index_source(project, CF_LANG_C, path, m->source, f);
    if (ok) {
        typedef struct {
            unsigned core, line;
        } Location;
        Location *defs = NULL;
        size_t count = 0;
        Record r;
        rewind(f);
        while (fread(&r, sizeof r, 1, f) == 1) {
            if (r.kind == OCCURRENCE && r.definition && !strcmp(path, r.path)) {
                Location *next = realloc(defs, (count + 1) * sizeof(*defs));
                if (!next) break;
                defs = next;
                defs[count++] = (Location){r.core, r.line};
            }
        }
        rewind(f);
        while (fread(&r, sizeof r, 1, f) == 1)
            if (r.kind == SYMBOL) {
                unsigned line = r.line;
                for (size_t i = 0; i < count; i++)
                    if (defs[i].core == r.core) {
                        line = defs[i].line;
                        break;
                    }
                add(&m->symbols, "function", r.text, "", line);
            }
        free(defs);
    }
    fclose(f);
    return ok;
}

static char *identifier(char *p) {
    if (!isalpha((unsigned char)*p) && *p != '_') return p;
    do
        p++;
    while (isalnum((unsigned char)*p) || *p == '_');
    return p;
}

/* A deliberately limited declaration outline, never used for resolution. */
static void outline(Symbol **tail, CfLanguage lang, char *line, unsigned n, const char *owner) {
    bool py = lang == CF_LANG_PYTHON;
    bool ts = lang == CF_LANG_TS || lang == CF_LANG_JS;
    bool rust = lang == CF_LANG_RUST || lang == CF_LANG_V;
    if (!py && !ts && !rust) return;
    char *p = line;
    const char *mods[] = {"export ", "default ", "public ",   "private ", "static ",
                          "async ",  "pub ",     "abstract ", NULL};
    for (int i = 0; mods[i]; i++)
        if (!strncmp(p, mods[i], strlen(mods[i]))) p = trim(p + strlen(mods[i]));
    const char *kind = NULL;
    if (!strncmp(p, "class ", 6)) {
        kind = "class";
        p += 6;
    } else if (ts && !strncmp(p, "interface ", 10)) {
        kind = "interface";
        p += 10;
    } else if (py && !strncmp(p, "def ", 4)) {
        kind = *owner ? "method" : "function";
        p += 4;
    } else if (ts && !strncmp(p, "function ", 9)) {
        kind = "function";
        p += 9;
    } else if (rust && !strncmp(p, "fn ", 3)) {
        kind = "function";
        p += 3;
    } else if (ts && *owner)
        kind = "method";
    if (!kind) return;
    p = trim(p);
    char *end = identifier(p);
    if (end == p) return;
    char *after = end;
    while (isspace((unsigned char)*after))
        after++;
    if (!strcmp(kind, "method") && *after != '(') return;
    char *name = strndup(p, end - p);
    Symbol *s = add(tail, kind, name, owner, n);
    free(name);
    s->signature = strndup(line, strcspn(line, "{;"));
    if (ts && !*owner && (!strcmp(kind, "interface") || !strcmp(kind, "class"))) {
        char *body = strchr(after, '{');
        if (body) outline(&s->next, lang, trim(body + 1), n, s->name);
    }
}

static void describe(Module *m, CfLanguage lang) {
    char *copy = strdup(m->source), *cursor = copy, *comment = NULL;
    unsigned n = 0;
    const char *owner = "";
    int depth = 0;
    bool block = false;
    Symbol *current = m->symbols;
    Symbol **tail = &m->symbols;
    while (cursor && *cursor) {
        char *line = cursor;
        cursor = strchr(line, '\n');
        if (cursor) *cursor++ = 0;
        n++;
        char *p = trim(line);
        if (block || !strncmp(p, "//", 2) || !strncmp(p, "/*", 2) || (lang == CF_LANG_PYTHON && *p == '#')) {
            if (!block) {
                block = p[1] == '*';
                p += *p == '#' ? 1 : 2;
            }
            char *end = block ? strstr(p, "*/") : NULL;
            if (end) {
                *end = 0;
                block = false;
            }
            p = trim(p);
            if (*p == '*' || *p == '/') p = trim(p + 1);
            size_t len = comment ? strlen(comment) : 0;
            if (*p && len < 16384) {
                char *next = allocate(len + strlen(p) + 2);
                if (len) {
                    strcpy(next, comment);
                    strcat(next, " ");
                }
                strcat(next, p);
                free(comment);
                comment = next;
            }
            continue;
        }
        if (*p == '@' || !strncmp(p, "#[", 2)) continue;
        if (lang == CF_LANG_PYTHON && *p && p == line) owner = "";
        if (lang != CF_LANG_C) {
            while (*tail)
                tail = &(*tail)->next;
            if (depth == 0 || (*owner && depth == 1)) outline(tail, lang, p, n, owner);
            current = *tail;
            if (lang == CF_LANG_TS || lang == CF_LANG_JS || lang == CF_LANG_RUST || lang == CF_LANG_V) {
                for (char *q = p; *q; q++)
                    depth += (*q == '{') - (*q == '}');
                if (depth <= 0) owner = "";
            }
        }
        /* A split declarator can lose its spelling span during preprocessing.
         * Recover only a matching name directly before the reported body. */
        if (lang == CF_LANG_C && current && current->line > n && current->line - n < 32 &&
            cursor && !strpbrk(p, ";{}")) {
            char *name = strstr(p, current->name);
            if (name && (name == p || isspace((unsigned char)name[-1]) || name[-1] == '*') &&
                name[strlen(current->name)] == '(') {
                unsigned body = n + 1;
                const char *q = cursor;
                while (*q && !strchr(";{}", *q) && body <= current->line) {
                    if (*q++ == '\n') body++;
                }
                if (*q == '{' && body == current->line) current->line = n;
            }
        }
        while (current && current->line <= n) {
            if (!current->signature) {
                size_t len = strcspn(p, "{");
                if (!p[len] && cursor && !strchr(p, ')')) {
                    const char *brace = strchr(cursor, '{');
                    if (brace && brace - cursor < 4096) {
                        len += 1 + (brace - cursor);
                        current->signature = allocate(len + 1);
                        strcpy(current->signature, p);
                        strcat(current->signature, " ");
                        strncat(current->signature, cursor, brace - cursor);
                        for (char *q = current->signature; *q; q++)
                            if (isspace((unsigned char)*q)) *q = ' ';
                    }
                }
                if (!current->signature) current->signature = strndup(p, strcspn(p, "{"));
                if (!*current->signature) {
                    free(current->signature);
                    current->signature = strdup(current->name);
                }
            }
            trim(current->signature);
            current->comment = comment ? comment : strdup("");
            comment = NULL;
            if ((!strcmp(current->kind, "class") || !strcmp(current->kind, "interface")) &&
                (lang == CF_LANG_PYTHON || depth > 0))
                owner = current->name;
            current = current->next;
        }
        free(comment);
        comment = NULL;
    }
    /* A preprocessor line directive can point beyond the physical file. */
    while (current) {
        current->line = n ? n : 1;
        current->signature = strdup(current->name);
        current->comment = strdup("");
        current = current->next;
    }
    free(comment);
    free(copy);
}

typedef struct {
    CfProject *project;
    Module **head;
    char *root, *name, *version;
} Package;

static void scan(Package *pkg, const char *path, bool target) {
    struct stat st;
    if (lstat(path, &st)) return;
    if (S_ISDIR(st.st_mode)) {
        char child[PATH_MAX];
        if (strcmp(path, pkg->root) && snprintf(child, sizeof child, "%s/cfabric.toml", path) < PATH_MAX &&
            !access(child, F_OK))
            return;
        DIR *d = opendir(path);
        if (!d) return;
        struct dirent *e;
        while ((e = readdir(d))) {
            const char *name = e->d_name;
            if (*name == '.' || !strcmp(name, "target") || !strcmp(name, "build") ||
                !strcmp(name, "node_modules") || !strcmp(name, "vendor") || !strcmp(name, "third_party"))
                continue;
            if (snprintf(child, sizeof child, "%s/%s", path, name) < PATH_MAX) scan(pkg, child, false);
        }
        closedir(d);
        return;
    }
    if (!S_ISREG(st.st_mode)) return;
    CfLanguage lang = cf_project_language(pkg->project, path, NULL);
    if (lang == CF_LANG_AUTO) lang = cf_frontend_extension(path);
    if (lang == CF_LANG_AUTO && !target) return;
    const char *relative = path + strlen(pkg->root) + 1;
    Module **at = pkg->head;
    while (*at) {
        int cmp = strcmp((*at)->package, pkg->name);
        if (!cmp) cmp = strcmp((*at)->path, relative);
        if (!cmp) return;
        if (cmp > 0) break;
        at = &(*at)->next;
    }
    char *source = cf_catalog_read(path);
    if (!source) {
        fprintf(stderr, "cfdoc: skipped %s\n", path);
        return;
    }
    Module *m = allocate(sizeof(*m));
    m->next = *at;
    *at = m;
    m->package = strdup(pkg->name);
    m->version = strdup(pkg->version);
    m->path = strdup(relative);
    m->source = source;
    m->language = cf_frontend_name(lang);
    m->analysis = "source";
    if (lang == CF_LANG_C && cf_analysis_supported(lang))
        m->analysis = functions(pkg->project, m, path) ? "compiler" : "failed";
    if (m->symbols || lang != CF_LANG_C) describe(m, lang);
    if (m->symbols && lang != CF_LANG_C) m->analysis = "outline";
}

Module *cf_catalog(CfProject *project, bool dependencies) {
    Json *j = &project->project;
    Module *head = NULL;
    size_t packages = json_get(j, 1, "packages");
    for (size_t p = json_first(j, packages); p; p = json_next(j, packages, p)) {
        Package pkg = {project, &head, json_string(j, json_get(j, p, "manifest_path")),
                       json_string(j, json_get(j, p, "name")), json_string(j, json_get(j, p, "version"))};
        char *slash = pkg.root ? strrchr(pkg.root, '/') : NULL;
        size_t len = strlen(project->root);
        if (slash && pkg.name && pkg.version &&
            (dependencies || (!strncmp(pkg.root, project->root, len) && pkg.root[len] == '/'))) {
            *slash = 0;
            scan(&pkg, pkg.root, false);
            size_t targets = json_get(j, p, "targets");
            for (size_t t = json_first(j, targets); t; t = json_next(j, targets, t)) {
                char *path = json_string(j, json_get(j, t, "src_path"));
                char resolved[PATH_MAX];
                if (path && realpath(path, resolved) && !strcmp(path, resolved) &&
                    !strncmp(path, pkg.root, strlen(pkg.root)) && path[strlen(pkg.root)] == '/')
                    scan(&pkg, path, true);
                free(path);
            }
        }
        free(pkg.root);
        free(pkg.name);
        free(pkg.version);
    }
    return head;
}

void cf_catalog_free(Module *m) {
    while (m) {
        while (m->symbols) {
            Symbol *s = m->symbols;
            m->symbols = s->next;
            free(s->name);
            free(s->owner);
            free(s->signature);
            free(s->comment);
            free(s);
        }
        Module *next = m->next;
        free(m->package);
        free(m->version);
        free(m->path);
        free(m->source);
        free(m);
        m = next;
    }
}
