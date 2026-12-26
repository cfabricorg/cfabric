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

/* Collect a signature across physical lines. Stop before the implementation,
 * keeping nested function types, defaults and object-shaped parameters. */
static char *ts_signature(char *line, const char *rest, unsigned *continuation) {
    size_t len = strlen(line);
    if (len > 16384) return strdup(line);
    char sig[16386];
    memcpy(sig, line, len + 1);
    int parens = 0, brackets = 0, braces = 0;
    char quote = 0, last = 0;
    for (size_t i = 0; i < len; i++) {
        char c = sig[i];
        if (quote) {
            if (c == '\\' && i + 1 < len)
                i++;
            else if (c == quote)
                quote = 0;
        } else if (c == '/' && sig[i + 1] == '/') {
            len = i;
            sig[i] = 0;
        } else if (c == '"' || c == '\'' || c == '`')
            quote = c;
        else if (c == '(')
            parens++;
        else if (c == ')')
            parens--;
        else if (c == '[')
            brackets++;
        else if (c == ']')
            brackets--;
        else if (c == '{' && (parens || brackets || braces || last == ':'))
            braces++;
        else if (c == '}' && braces)
            braces--;
        else if (!parens && !brackets && !braces && (c == '{' || c == ';' || c == '}')) {
            sig[i] = 0;
            break;
        }
        if (i < len && !isspace((unsigned char)c)) last = c;
        if (i + 1 >= len && (parens > 0 || brackets > 0 || braces > 0 || last == ':') && rest && *rest) {
            size_t n = strcspn(rest, "\n");
            if (len + n + 1 > 16384) break;
            i = len;
            sig[len++] = '\n';
            memcpy(sig + len, rest, n);
            len += n;
            sig[len] = 0;
            rest += n;
            if (*rest) rest++;
            (*continuation)++;
        }
    }
    return strdup(trim(sig));
}

/* A deliberately limited declaration outline, never used for resolution. */
static void outline(Symbol **tail, CfLanguage lang, char *line, unsigned n, const char *owner,
                    const char *rest, unsigned *continuation) {
    bool py = lang == CF_LANG_PYTHON;
    bool ts = lang == CF_LANG_TS || lang == CF_LANG_JS;
    bool rust = lang == CF_LANG_RUST || lang == CF_LANG_V;
    if (!py && !ts && !rust) return;
    char *p = line;
    const char *mods[] = {"export ", "default ",  "public ",   "private ",  "protected ", "static ", "async ",
                          "pub ",    "abstract ", "readonly ", "override ", "declare ",   NULL};
    for (int i = 0; mods[i]; i++)
        if (!strncmp(p, mods[i], strlen(mods[i]))) p = trim(p + strlen(mods[i]));
    if (ts && *owner && (!strncmp(p, "get ", 4) || !strncmp(p, "set ", 4))) p = trim(p + 4);
    const char *kind = NULL;
    if (rust && !strncmp(p, "struct ", 7)) {
        kind = "struct";
        p += 7;
    } else if ((rust || ts) && !strncmp(p, "enum ", 5)) {
        kind = "enum";
        p += 5;
    } else if (!strncmp(p, "class ", 6)) {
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
    if (ts && (*after == '?' || *after == '!')) after++;
    while (isspace((unsigned char)*after))
        after++;
    if (!strcmp(kind, "method") && *after != '(') {
        if (ts && (*after == ':' || *after == '='))
            kind = "property";
        else if (!ts || *after != '<')
            return;
    }
    char *name = strndup(p, end - p);
    Symbol *s = add(tail, kind, name, owner, n);
    free(name);
    s->signature = ts ? ts_signature(line, rest, continuation) : strndup(line, strcspn(line, "{;"));
    if (ts && !*owner && (!strcmp(kind, "interface") || !strcmp(kind, "class"))) {
        char *body = strchr(after, '{');
        if (body) outline(&s->next, lang, trim(body + 1), n, s->name, rest, continuation);
    }
}

static char *skip_space(char *p) {
    while (isspace((unsigned char)*p))
        p++;
    return p;
}

/* Index named C tags and typedefs, including anonymous aggregate bodies.
 * These are source outlines even when the compiler supplies function names. */
static void c_type(Symbol **at, char *line, char *rest, unsigned n) {
    bool alias = !strncmp(line, "typedef ", 8);
    char *p = alias ? skip_space(line + 8) : line;
    const char *kind;
    if (!strncmp(p, "struct ", 7))
        kind = "struct";
    else if (!strncmp(p, "enum ", 5))
        kind = "enum";
    else if (!strncmp(p, "union ", 6))
        kind = "union";
    else
        return;
    char *name = skip_space(p + strlen(kind));
    char *end = identifier(name);
    p = skip_space(end);
    if (!*p && rest) p = skip_space(rest);
    if (*p == '{') {
        if (alias) {
            /* The declaration may span lines. The first line is already
             * NUL-terminated by describe(), the remaining text is intact. */
            unsigned depth = 1;
            char *q = p + 1;
            bool first = !rest || p < rest;
            while (depth) {
                if (!*q) {
                    if (!first || !rest) return;
                    first = false;
                    q = rest;
                    continue;
                }
                if (!strncmp(q, "/*", 2)) {
                    char *close = strstr(q + 2, "*/");
                    if (!close) return;
                    q = close + 2;
                } else if (!strncmp(q, "//", 2)) {
                    q += strcspn(q, "\n");
                } else {
                    if (*q == '{') depth++;
                    if (*q == '}') depth--;
                    q++;
                }
            }
            q = skip_space(q);
            if (identifier(q) != q) {
                name = q;
                end = identifier(name);
            }
        }
    } else if (alias && identifier(p) != p && *skip_space(identifier(p)) == ';') {
        name = p;
        end = identifier(name);
    } else
        return;
    if (name == end) return;
    char *id = strndup(name, end - name);
    Symbol *s = add(at, kind, id, "", n);
    free(id);
    size_t size = strlen(kind) + strlen(s->name) + 2;
    s->signature = allocate(size);
    snprintf(s->signature, size, "%s %s", kind, s->name);
}

/* Limit C outlines to ordinary, unindented function declarations. A closing
 * parenthesis and either a body or a terminating semicolon are required. */
static void c_outline(Symbol **tail, char *line, const char *rest, unsigned n, bool header) {
    if (!isalpha((unsigned char)*line) || !strncmp(line, "typedef ", 8) || !strncmp(line, "return ", 7))
        return;
    char *open = strchr(line, '(');
    if (!open || strcspn(line, "=;{}\"") < (size_t)(open - line)) return;
    char *end = open;
    while (end > line && isspace((unsigned char)end[-1]))
        end--;
    char *name = end;
    while (name > line && (isalnum((unsigned char)name[-1]) || name[-1] == '_'))
        name--;
    if (name == line || name == end || (!isspace((unsigned char)name[-1]) && name[-1] != '*')) return;
    size_t size = strlen(line);
    if (size >= 4096) return;
    char sig[4096];
    memcpy(sig, line, size + 1);
    if (rest && !strpbrk(open, ";{"))
        snprintf(sig + size, sizeof(sig) - size, " %.*s", (int)(sizeof(sig) - size - 1), rest);
    char *stop = strpbrk(sig, ";{}");
    if (!stop || (*stop != '{' && !(header && *stop == ';'))) return;
    *stop = 0;
    char *p = trim(sig);
    size_t len = strlen(p);
    if (!len || p[len - 1] != ')') return;
    for (char *q = p; *q; q++)
        if (isspace((unsigned char)*q)) *q = ' ';
    char *id = strndup(name, end - name);
    Symbol *s = add(tail, "function", id, "", n);
    free(id);
    s->signature = strdup(p);
}

static void describe(Module *m, CfLanguage lang, bool c_text, bool header) {
    char *copy = strdup(m->source), *cursor = copy, *comment = NULL;
    unsigned n = 0, continuation = 0;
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
        bool in_signature = continuation != 0;
        if (in_signature) continuation--;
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
        if (lang == CF_LANG_C && line == p) {
            while (*tail && (*tail)->comment)
                tail = &(*tail)->next;
            c_type(tail, p, cursor, n);
            if (c_text && !*tail) c_outline(tail, p, cursor, n, header);
            current = *tail;
        }
        if (lang != CF_LANG_C) {
            while (*tail)
                tail = &(*tail)->next;
            if (!in_signature && (depth == 0 || (*owner && depth == 1)))
                outline(tail, lang, p, n, owner, cursor, &continuation);
            current = *tail;
            if (lang == CF_LANG_TS || lang == CF_LANG_JS || lang == CF_LANG_RUST || lang == CF_LANG_V) {
                for (char *q = p; *q; q++)
                    depth += (*q == '{') - (*q == '}');
                if (depth <= 0) owner = "";
            }
        }
        /* A split declarator can lose its spelling span during preprocessing.
         * Recover only a matching name directly before the reported body. */
        if (lang == CF_LANG_C && current && current->line > n && current->line - n < 32 && cursor &&
            !strpbrk(p, ";{}")) {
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
    bool outline_only;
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
    const char *ext = strrchr(path, '.');
    bool fragment = ext && !strcmp(ext, ".inc");
    bool header = ext && !strcmp(ext, ".h");
    if (fragment) lang = CF_LANG_C;
    if (lang == CF_LANG_AUTO && !target &&
        (!ext || (strcmp(ext, ".src") && strcmp(ext, ".def") && strcmp(ext, ".asm"))))
        return;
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
    m->language = lang == CF_LANG_AUTO ? "text" : cf_frontend_name(lang);
    m->analysis = "source";
    bool c_text = lang == CF_LANG_C && (fragment || pkg->outline_only);
    if (lang == CF_LANG_C && !c_text && cf_analysis_supported(lang))
        m->analysis = functions(pkg->project, m, path) ? "compiler" : "failed";
    describe(m, lang, c_text, header);
    if (m->symbols) {
        Symbol *fn = m->symbols;
        while (fn && strcmp(fn->kind, "function"))
            fn = fn->next;
        if (lang != CF_LANG_C || c_text || !fn) m->analysis = "outline";
    }
}

Module *cf_catalog(CfProject *project, bool dependencies, FILE *files, bool outline_only) {
    Json *j = &project->project;
    Module *head = NULL;
    size_t packages = json_get(j, 1, "packages");
    for (size_t p = json_first(j, packages); p; p = json_next(j, packages, p)) {
        Package pkg = {project,
                       &head,
                       json_string(j, json_get(j, p, "manifest_path")),
                       json_string(j, json_get(j, p, "name")),
                       json_string(j, json_get(j, p, "version")),
                       outline_only};
        char *slash = pkg.root ? strrchr(pkg.root, '/') : NULL;
        size_t len = strlen(project->root);
        if (slash && pkg.name && pkg.version &&
            (dependencies || (!strncmp(pkg.root, project->root, len) && pkg.root[len] == '/'))) {
            *slash = 0;
            if (files && !strcmp(pkg.root, project->root)) {
                char *entry = NULL;
                size_t capacity = 0;
                ssize_t length;
                while ((length = getdelim(&entry, &capacity, 0, files)) != -1) {
                    char path[PATH_MAX], resolved[PATH_MAX];
                    struct stat st;
                    if (entry[length - 1] ||
                        snprintf(path, sizeof path, "%s/%s", pkg.root, entry) >= PATH_MAX ||
                        !realpath(path, resolved) || strcmp(path, resolved) || stat(path, &st) ||
                        !S_ISREG(st.st_mode)) {
                        fprintf(stderr, "cfdoc: invalid source path %s\n", entry);
                        exit(1);
                    }
                    scan(&pkg, path, false);
                }
                if (ferror(files)) {
                    perror("cfdoc: input");
                    exit(1);
                }
                free(entry);
            } else if (!files) {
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
