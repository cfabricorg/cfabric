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

/* Vala places the type before the name. An initializer call belongs to the
 * field, while an accessor block belongs to a property. */
static void vala_member(Symbol **tail, char *line, unsigned n, const char *owner,
                        const char *rest, unsigned *continuation) {
    char *stop = line + strcspn(line, "(=;{");
    if (!*stop || *line == '[' || *line == '}') return;
    char *end = stop;
    while (end > line && isspace((unsigned char)end[-1])) end--;
    char *name = end;
    while (name > line && (isalnum((unsigned char)name[-1]) || name[-1] == '_' || name[-1] == '.'))
        name--;
    if (name == end || identifier(name) == name) return;
    const char *kind = *stop == '(' ? "method" : *stop == '{' ? "property" : "field";
    char *id = strndup(name, end - name);
    Symbol *s = add(tail, kind, id, owner, n);
    free(id);
    s->signature = ts_signature(line, rest, continuation);
}

static char *skip_literal(char *p) {
    char quote = *p++;
    while (*p && *p != quote) {
        if (*p == '\\' && p[1]) p++;
        p++;
    }
    return *p ? p + 1 : p;
}

static char *skip_comment(char *p) {
    if (p[1] == '/') return p + strcspn(p, "\n");
    char *end = strstr(p + 2, "*/");
    return end ? end + 2 : p + strlen(p);
}

/* TypeScript parameter properties declare members as well as arguments.
 * Split only at parameter boundaries, never inside a type or default value. */
static void parameter_properties(Symbol *ctor) {
    char *start = strchr(ctor->signature, '(');
    if (!start) return;
    unsigned line = ctor->line;
    int depth = 0;
    Symbol *last = ctor;
    for (char *p = ++start; *p; p++) {
        if (*p == '\'' || *p == '"' || *p == '`') {
            char *end = skip_literal(p);
            while (p < end)
                if (*p++ == '\n') line++;
            p--;
            continue;
        }
        if (*p == '\n') line++;
        if (depth == 0 && (*p == ',' || *p == ')')) {
            char *arg = strndup(start, p - start);
            char *text = trim(arg);
            char *name = text;
            const char *mods[] = {"public ", "private ", "protected ", "override ", "readonly ", NULL};
            for (int i = 0; mods[i]; i++)
                if (!strncmp(name, mods[i], strlen(mods[i]))) name = trim(name + strlen(mods[i]));
            char *end = identifier(name);
            if (name != text && end != name) {
                unsigned n = line;
                for (char *q = name; *q; q++)
                    if (*q == '\n') n--;
                char *id = strndup(name, end - name);
                last = add(&last->next, "property", id, ctor->owner, n);
                last->signature = strdup(text);
                last->comment = strdup("");
                free(id);
            }
            free(arg);
            if (*p == ')') break;
            start = p + 1;
        } else if (strchr("([{<", *p))
            depth++;
        else if (depth && strchr(")]}>", *p) && p[-1] != '=')
            depth--;
    }
}

/* A deliberately limited declaration outline, never used for resolution. */
static void outline(Symbol **tail, CfLanguage lang, char *line, unsigned n, const char *owner,
                    const char *rest, unsigned *continuation) {
    bool py = lang == CF_LANG_PYTHON;
    bool ts = lang == CF_LANG_TS || lang == CF_LANG_JS;
    bool rust = lang == CF_LANG_RUST || lang == CF_LANG_V;
    bool vala = lang == CF_LANG_VALA;
    if (!py && !ts && !rust && !vala) return;
    if (vala && *owner) {
        vala_member(tail, line, n, owner, rest, continuation);
        return;
    }
    char *p = line;
    const char *mods[] = {"export ", "default ",  "public ",   "private ",  "protected ", "static ", "async ",
                          "pub ",    "abstract ", "readonly ", "override ", "declare ", "internal ", "sealed ", NULL};
    for (;;) {
        int i = 0;
        while (mods[i] && strncmp(p, mods[i], strlen(mods[i]))) i++;
        if (!mods[i]) break;
        p = trim(p + strlen(mods[i]));
    }
    if (ts && !strncmp(p, "const enum ", 11)) p += 6;
    if (ts && *owner && (!strncmp(p, "get ", 4) || !strncmp(p, "set ", 4))) p = trim(p + 4);
    const char *kind = NULL;
    if ((rust || vala) && !strncmp(p, "struct ", 7)) {
        kind = "struct";
        p += 7;
    } else if ((rust || ts) && !strncmp(p, "enum ", 5)) {
        kind = "enum";
        p += 5;
    } else if (!strncmp(p, "class ", 6)) {
        kind = "class";
        p += 6;
    } else if ((ts || vala) && !strncmp(p, "interface ", 10)) {
        kind = "interface";
        p += 10;
    } else if (py && *owner && identifier(p) != p &&
               (*trim(identifier(p)) == '=' || *trim(identifier(p)) == ':')) {
        kind = "property";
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
    s->signature = (ts || vala) ? ts_signature(line, rest, continuation) : strndup(line, strcspn(line, "{;"));
}

static char *skip_space(char *p) {
    while (isspace((unsigned char)*p))
        p++;
    return p;
}

/* Scan the original source after describe() has resolved the typedef name.
 * Keep declarations intact for display, including arrays and callback types. */
static char *doc_text(char *start, char *end) {
    char *p = start + 2;
    if (*p == '*' || *p == '/') p++;
    if (start[1] == '*' && end - start >= 4) end -= 2;
    while (p < end && isspace((unsigned char)*p)) p++;
    while (end > p && isspace((unsigned char)end[-1])) end--;
    return strndup(p, end > p ? (size_t)(end - p) : 0);
}

/* Find the declarator, ignoring names inside array bounds, nested aggregates
 * and parameter lists. A comma starts a new declarator with the same type. */
static Symbol *c_fields(Symbol *last, Symbol *type, char *sig, unsigned line, const char *doc) {
    int depth = 0;
    char *name = NULL, *end = NULL;
    bool width = false;
    for (char *p = sig;;) {
        if (!*p || (!depth && *p == ',')) {
            if (name && name != sig) {
                char *id = strndup(name, end - name);
                Symbol *field = add(&last->next, "field", id, type->name, line);
                free(id);
                field->signature = strdup(sig);
                field->comment = strdup(doc ? doc : "");
                last = field;
            }
            if (!*p) return last;
            name = NULL;
            width = false;
        } else if (*p == '"' || *p == '\'') {
            p = skip_literal(p);
            continue;
        } else if (*p == '/' && (p[1] == '/' || p[1] == '*')) {
            p = skip_comment(p);
            continue;
        } else if (strchr("([{", *p)) {
            if (!depth && *p == '(' && *skip_space(p + 1) == '*') {
                char *fn = skip_space(skip_space(p + 1) + 1);
                if (identifier(fn) != fn) {
                    name = fn;
                    end = identifier(fn);
                }
            }
            depth++;
        } else if (strchr(")]}", *p)) {
            if (depth) depth--;
        } else if (!depth && *p == ':') {
            width = true;
        } else if (!depth && !width && identifier(p) != p) {
            name = p;
            p = end = identifier(p);
            continue;
        }
        p++;
    }
}

static Symbol *enum_field(Symbol *last, Symbol *type, char *sig, unsigned line, const char *doc) {
    char *name = sig, *end;
    if (*name == '"' || *name == '\'') {
        end = skip_literal(name);
        if (end - name < 3 || end[-1] != *name) return last;
        name++;
        end--;
    } else {
        end = identifier(name);
        if (end == name) return last;
    }
    char *id = strndup(name, end - name);
    Symbol *field = add(&last->next, "field", id, type->name, line);
    free(id);
    field->signature = strdup(trim(sig));
    field->comment = strdup(doc ? doc : "");
    return field;
}

static void aggregate_fields(Symbol *type, char *line, unsigned n, CfLanguage lang) {
    bool is_enum = !strcmp(type->kind, "enum");
    char *p = line;
    while (*p && *p != '{' && *p != ';') {
        if (*p == '\n') n++;
        p++;
    }
    if (*p != '{') return;
    Symbol *last = type;
    char *start = NULL, *doc = NULL;
    unsigned first = n, previous = 0;
    int depth = 0;
    for (p++; *p;) {
        bool close = !depth && *p == '}';
        bool separator = is_enum ? (*p == ',' || (lang == CF_LANG_V && *p == '\n')) : *p == ';';
        if (!depth && (separator || close)) {
            if (start && p - start <= 16384 && (!close || is_enum)) {
                char *sig = strndup(start, p - start);
                last = is_enum ? enum_field(last, type, sig, first, doc)
                               : c_fields(last, type, sig, first, doc);
                free(sig);
                previous = n;
            }
            if (close) break;
            if (start) {
                free(doc);
                doc = start = NULL;
            }
            if (*p++ == '\n') n++;
            continue;
        }
        if (*p == '\n') n++;
        if (*p == '/' && (p[1] == '/' || p[1] == '*')) {
            char *end = skip_comment(p);
            if (!start) {
                char *text = doc_text(p, end);
                if (previous == n && last != type) {
                    free(last->comment);
                    last->comment = text;
                } else {
                    free(doc);
                    doc = text;
                }
            }
            while (p < end)
                if (*p++ == '\n') n++;
            continue;
        }
        if (!start && *p == '#') {
            p += strcspn(p, "\n");
            continue;
        }
        if (!start && !isspace((unsigned char)*p)) {
            start = p;
            first = n;
        }
        if (*p == '"' || *p == '\'' || *p == '`') {
            char *end = skip_literal(p);
            while (p < end)
                if (*p++ == '\n') n++;
            continue;
        }
        if (*p == '{' || (is_enum && (*p == '(' || *p == '['))) depth++;
        if (*p == '}' || (is_enum && (*p == ')' || *p == ']'))) {
            if (depth) depth--;
        }
        p++;
    }
    free(doc);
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
    int depth = 0, owner_depth = 0;
    bool block = false, in_template = false;
    size_t py_indent = 0;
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
        if (!in_template && (block || !strncmp(p, "//", 2) || !strncmp(p, "/*", 2) ||
                             (lang == CF_LANG_PYTHON && *p == '#'))) {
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
        if (!in_template && (*p == '@' || !strncmp(p, "#[", 2))) continue;
        if (lang == CF_LANG_PYTHON && *p) {
            if (p == line) {
                owner = "";
                py_indent = 0;
            } else if (*owner && !py_indent) py_indent = (size_t)(p - line);
        }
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
            bool py_local = lang == CF_LANG_PYTHON && *owner && (size_t)(p - line) > py_indent;
            if (!py_local && !in_template && !in_signature &&
                (depth == 0 || (*owner && depth == owner_depth) || (lang == CF_LANG_VALA && !*owner)))
                outline(tail, lang, p, n, owner, cursor, &continuation);
            current = *tail;
            if (lang == CF_LANG_TS || lang == CF_LANG_JS || lang == CF_LANG_RUST ||
                lang == CF_LANG_V || lang == CF_LANG_VALA) {
                /* A class may have several declarations on a single line.
                 * Only resume after a complete member at the class depth. */
                bool script = lang == CF_LANG_TS || lang == CF_LANG_JS || lang == CF_LANG_VALA;
                bool declaration = current && (!strcmp(current->kind, "class") ||
                    !strcmp(current->kind, "interface") || !strcmp(current->kind, "struct"));
                const char *scope = declaration ? current->name : owner;
                int level = declaration ? depth + 1 : owner_depth;
                int parens = 0;
                for (char *q = p; *q;) {
                    if (*q == '`') {
                        in_template = !in_template;
                        q++;
                    } else if (in_template) {
                        q += *q == '\\' && q[1] ? 2 : 1;
                    } else if (*q == '\'' || *q == '"')
                        q = skip_literal(q);
                    else if (*q == '/' && (q[1] == '/' || q[1] == '*'))
                        q = skip_comment(q);
                    else {
                        char c = *q++;
                        parens += (c == '(') - (c == ')');
                        depth += (c == '{') - (c == '}');
                        if (script && *scope && !parens && depth == level &&
                            ((declaration && c == '{') || c == ';' || c == '}')) {
                            declaration = false;
                            char *next = skip_space(q);
                            if (identifier(next) != next) {
                                while (*tail) tail = &(*tail)->next;
                                outline(tail, lang, next, n, scope, cursor, &continuation);
                                if (!current) current = *tail;
                            }
                        }
                    }
                }
                if (depth < owner_depth) owner = "";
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
            if ((!strcmp(current->kind, "class") || !strcmp(current->kind, "interface") ||
                 (lang == CF_LANG_VALA && !strcmp(current->kind, "struct"))) &&
                (lang == CF_LANG_PYTHON || depth > 0)) {
                owner = current->name;
                owner_depth = depth;
            }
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
    if (lang == CF_LANG_TS) {
        for (Symbol *s = m->symbols; s; s = s->next)
            if (!strcmp(s->kind, "method") && !strcmp(s->name, "constructor")) parameter_properties(s);
    }
    if (lang == CF_LANG_C || lang == CF_LANG_TS || lang == CF_LANG_JS ||
        lang == CF_LANG_RUST || lang == CF_LANG_V) {
        char *pos = m->source;
        unsigned line = 1;
        for (Symbol *s = m->symbols; s; s = s->next) {
            if (strcmp(s->kind, "enum") &&
                (lang != CF_LANG_C || (strcmp(s->kind, "struct") && strcmp(s->kind, "union")))) continue;
            while (*pos && line < s->line)
                if (*pos++ == '\n') line++;
            aggregate_fields(s, pos, line, lang);
        }
    }
}

typedef struct {
    CfProject *project;
    Module **head;
    char *root, *name, *version;
    bool outline_only, follow;
    struct PerlImport *imports;
} Package;

typedef struct PerlImport {
    char *path;
    struct PerlImport *next;
} PerlImport;

/* Resolve static imports locally, without running Perl or consulting system @INC. */
static void perl_import(Package *pkg, const Module *m, char *name) {
    char file[PATH_MAX], path[PATH_MAX], resolved[PATH_MAX];
    size_t len = 0;
    bool quoted = *name == '\'' || *name == '"';
    if (quoted) {
        char quote = *name++;
        char *end = strchr(name, quote);
        if (!end || end - name < 4 || end - name >= PATH_MAX || strncmp(end - 3, ".pm", 3)) return;
        *end = 0;
        if (!strncmp(name, "./", 2)) name += 2;
        if (*name == '/' || strstr(name, "../")) return;
        strcpy(file, name);
    } else {
        for (;;) {
            if (!isalpha((unsigned char)*name) && *name != '_') return;
            while (isalnum((unsigned char)*name) || *name == '_') {
                if (len >= sizeof file - 4) return;
                file[len++] = *name++;
            }
            if (strncmp(name, "::", 2)) break;
            file[len++] = '/';
            name += 2;
        }
        if (*name && !isspace((unsigned char)*name) && *name != ';' && *name != '(') return;
        strcpy(file + len, ".pm");
    }
    const char *slash = strrchr(m->path, '/');
    int dir = slash ? (int)(slash - m->path + 1) : 0;
    const char *dirs[] = {"lib/", "", m->path};
    for (int i = quoted ? 2 : 0; i < 3; i++) {
        int n = i == 2 ? dir : (int)strlen(dirs[i]);
        if (snprintf(path, sizeof path, "%s/%.*s%s", pkg->root, n, dirs[i], file) >= PATH_MAX ||
            !realpath(path, resolved) || strcmp(path, resolved)) continue;
        PerlImport *entry = allocate(sizeof(*entry));
        entry->path = strdup(path);
        entry->next = pkg->imports;
        pkg->imports = entry;
        break;
    }
}

static Symbol *perl_statement(Package *pkg, Module *m, Symbol **tail, char *p, unsigned line) {
    size_t word = strcspn(p, " \t");
    if (!p[word]) return NULL;
    char *name = trim(p + word);
    if ((word == 3 && !strncmp(p, "use", word)) || (word == 7 && !strncmp(p, "require", word))) {
        if (pkg->follow) perl_import(pkg, m, name);
    } else if (word == 3 && !strncmp(p, "sub", word)) {
        size_t len = strcspn(name, " \t({;");
        if (!len) return NULL;
        char *id = strndup(name, len);
        Symbol *s = add(tail, "function", id, "", line);
        free(id);
        s->signature = strndup(p, strcspn(p, "{;"));
        trim(s->signature);
        return s;
    }
    return NULL;
}

static void pod_text(char *text);

static void finish_perl_comment(Symbol *section, char *body, size_t used) {
    if (!section) return;
    while (used && isspace((unsigned char)body[used - 1])) used--;
    body[used] = 0;
    if (!strcmp(section->kind, "section")) {
        /* Retain formatting for HTML and man while keeping the plain API stable. */
        section->pod = strdup(body);
        char *out = body;
        for (char *line = body; line;) {
            char *next = strchr(line, '\n');
            if (next) *next++ = 0;
            if (strcmp(line, "=back")) {
                if (!strncmp(line, "=item ", 6)) line += 6;
                if (!isspace((unsigned char)*line)) pod_text(line);
                size_t len = strlen(line);
                memmove(out, line, len);
                out += len;
                if (next) *out++ = '\n';
            }
            line = next;
        }
        while (out > body && isspace((unsigned char)out[-1])) out--;
        *out = 0;
    }
    section->comment = strdup(body);
}

/* Flatten common POD formatting codes. Verbatim lines bypass this step. */
static void pod_text(char *text) {
    char *out = text;
    unsigned depth = 0;
    for (char *p = text; *p; p++) {
        if (strchr("BCFILSU", *p) && p[1] == '<' && p[2] != '<') {
            depth++;
            p++;
        } else if (*p == '>' && depth) {
            depth--;
        } else if (!strncmp(p, "E<lt>", 5) || !strncmp(p, "E<gt>", 5)) {
            *out++ = p[2] == 'l' ? '<' : '>';
            p += 4;
        } else {
            *out++ = *p;
        }
    }
    *out = 0;
}

static void perl_pod(Package *pkg, Module *m) {
    char *copy = strdup(m->source), *cursor = copy;
    /* Each output line fits in its original source line plus a newline. */
    char *body = allocate(strlen(copy) + 2);
    size_t used = 0;
    unsigned n = 0, hidden = 0;
    bool data = false, active = false, skip = false;
    Symbol **tail = &m->symbols;
    while (cursor && *cursor) {
        char *line = cursor;
        cursor = strchr(line, '\n');
        if (cursor) *cursor++ = 0;
        n++;
        line[strcspn(line, "\r")] = 0;
        bool command = *line == '=' && isalpha((unsigned char)line[1]);
        if (command) {
            if (!active) used = 0;
            char *arg = line + strcspn(line, " \t");
            if (*arg) *arg++ = 0;
            arg = trim(arg);
            skip = false;
            if (!strcmp(line, "=cut")) {
                active = false;
                hidden = 0;
                finish_perl_comment(*tail, body, used);
                used = 0;
                if (*tail) tail = &(*tail)->next;
                continue;
            }
            active = true;
            if (!strcmp(line, "=begin")) hidden++;
            if (hidden) {
                if (!strcmp(line, "=end")) hidden--;
                continue;
            }
            if (!strcmp(line, "=for") || !strcmp(line, "=encoding")) {
                skip = true;
                continue;
            }
            if (!strncmp(line, "=head", 5) && line[5] >= '1' && line[5] <= '4' && !line[6]) {
                finish_perl_comment(*tail, body, used);
                if (*tail) tail = &(*tail)->next;
                pod_text(arg);
                Symbol *s = add(tail, "section", arg, "", n);
                s->heading = line[5] - '0';
                s->signature = strdup("");
                used = 0;
                continue;
            }
            if (!strcmp(line, "=item")) {
                if (*arg) {
                    memmove(line + 6, arg, strlen(arg) + 1);
                    line[5] = ' ';
                }
            } else if (strcmp(line, "=back") || !*tail) continue;
        }
        if (!active) {
            char *p = trim(line);
            if (!strcmp(p, "__END__") || !strcmp(p, "__DATA__")) data = true;
            if (data) continue;
            if (*p != '#' || (n == 1 && p[1] == '!')) {
                Symbol *sub = perl_statement(pkg, m, tail, p, n);
                if (sub) {
                    finish_perl_comment(sub, body, used);
                    tail = &sub->next;
                }
                used = 0;
                continue;
            }
            line = trim(p + 1);
        }
        if (active) {
            if (hidden) continue;
            if (!*line) skip = false;
            if (skip || (!used && !*line)) continue;
            if (!*tail) {
                Symbol *s = add(tail, "section", "POD", "", n);
                s->signature = strdup("");
                used = 0;
            }
        }
        size_t len = strlen(line);
        memcpy(body + used, line, len);
        used += len;
        body[used++] = '\n';
    }
    finish_perl_comment(*tail, body, used);
    free(body);
    free(copy);
}

enum ScanMode { ROOT, TREE, FILE_ONLY, TARGET };

static void scan(Package *pkg, const char *path, enum ScanMode mode) {
    struct stat st;
    if (lstat(path, &st)) return;
    if (S_ISDIR(st.st_mode)) {
        if (mode == FILE_ONLY || mode == TARGET) return;
        char child[PATH_MAX];
        if (strcmp(path, pkg->root)) {
            const char *names[] = {"cfpkg.toml", "cfabric.toml"};
            for (size_t i = 0; i < 2; i++)
                if (snprintf(child, sizeof child, "%s/%s", path, names[i]) < PATH_MAX &&
                    !access(child, F_OK))
                    return;
        }
        DIR *d = opendir(path);
        if (!d) return;
        struct dirent *e;
        while ((e = readdir(d))) {
            const char *name = e->d_name;
            if (*name == '.' || !strcmp(name, "target") || !strcmp(name, "build") ||
                !strcmp(name, "node_modules") || !strcmp(name, "vendor") || !strcmp(name, "third_party"))
                continue;
            bool descend = mode == TREE || !strcmp(name, "src") || !strcmp(name, "include");
            if (snprintf(child, sizeof child, "%s/%s", path, name) < PATH_MAX)
                scan(pkg, child, descend ? TREE : FILE_ONLY);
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
    if (ext && !strcmp(ext, ".vapi")) lang = CF_LANG_VALA;
    if (lang == CF_LANG_AUTO && mode != TARGET &&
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
    if (lang == CF_LANG_CFPERL) perl_pod(pkg, m);
    else describe(m, lang, c_text, header);
    if (m->symbols) {
        Symbol *fn = m->symbols;
        while (fn && strcmp(fn->kind, "function"))
            fn = fn->next;
        if (lang != CF_LANG_C || c_text || !fn) m->analysis = "outline";
    }
}

static bool workspace_member(Json *j, size_t package) {
    size_t members = json_get(j, 1, "workspace_members");
    char *id = json_string(j, json_get(j, package, "id"));
    bool found = false;
    for (size_t i = json_first(j, members); id && i && !found; i = json_next(j, members, i)) {
        char *member = json_string(j, i);
        found = member && !strcmp(id, member);
        free(member);
    }
    free(id);
    return found;
}

Module *cf_catalog(CfProject *project, bool dependencies, FILE *files, bool outline_only, bool recursive) {
    Json *j = &project->project;
    Module *head = NULL;
    size_t packages = json_get(j, 1, "packages");
    for (size_t p = json_first(j, packages); p; p = json_next(j, packages, p)) {
        Package pkg = {project,
                       &head,
                       json_string(j, json_get(j, p, "manifest_path")),
                       json_string(j, json_get(j, p, "name")),
                       json_string(j, json_get(j, p, "version")),
                       outline_only, !files && !recursive, NULL};
        char *slash = pkg.root ? strrchr(pkg.root, '/') : NULL;
        if (slash && pkg.name && pkg.version && (dependencies || workspace_member(j, p))) {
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
                    scan(&pkg, path, FILE_ONLY);
                }
                if (ferror(files)) {
                    perror("cfdoc: input");
                    exit(1);
                }
                free(entry);
            } else if (!files) {
                scan(&pkg, pkg.root, recursive ? TREE : ROOT);
                size_t targets = json_get(j, p, "targets");
                for (size_t t = json_first(j, targets); t; t = json_next(j, targets, t)) {
                    char *path = json_string(j, json_get(j, t, "src_path"));
                    char resolved[PATH_MAX];
                    if (path && realpath(path, resolved) && !strcmp(path, resolved) &&
                        !strncmp(path, pkg.root, strlen(pkg.root)) && path[strlen(pkg.root)] == '/')
                        scan(&pkg, path, TARGET);
                    free(path);
                }
                while (pkg.imports) {
                    PerlImport *entry = pkg.imports;
                    pkg.imports = entry->next;
                    scan(&pkg, entry->path, FILE_ONLY);
                    free(entry->path);
                    free(entry);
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
            free(s->pod);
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
