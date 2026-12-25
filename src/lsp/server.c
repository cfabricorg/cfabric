#include "server.h"
#include "cfabric_ir.h"
#include "json.h"
#include "frontend/analysis.h"
#include "util.h"

#include <ctype.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stdint.h>
#include <limits.h>
#if defined(__linux__) || defined(__APPLE__)
#include <unistd.h>
#include <sys/wait.h>

#define MAX_MESSAGE (8u * 1024u * 1024u)
#define MAX_OCCURRENCES 4096u

typedef struct {
    unsigned core, line, start, end;
    bool definition;
    char *uri;
} Occurrence;

typedef struct Document {
    char *uri, *path, *symbols;
    CfLanguage language;
    Occurrence *occurrences;
    size_t occurrence_count;
    struct Document *next;
} Document;

typedef struct {
    Document *docs;
    char *root, *metadata;
    Json project;
    char cfpkg[PATH_MAX];
    bool initialized, shutdown;
} Server;

static void send(FILE *out, char **text, size_t *length) {
    if (!out) return;
    if (!fclose(out)) {
        printf("Content-Length: %zu\r\n\r\n", *length);
        fwrite(*text, 1, *length, stdout);
        fflush(stdout);
    }
    free(*text);
}

static FILE *reply(char **text, size_t *length, const Json *j, size_t id) {
    FILE *out = open_memstream(text, length);
    if (out) {
        fputs("{\"jsonrpc\":\"2.0\",\"id\":", out);
        json_raw(out, j, id);
    }
    return out;
}

static void result(const Json *j, size_t id, const char *value) {
    char *text = NULL;
    size_t length = 0;
    FILE *out = reply(&text, &length, j, id);
    if (!out) return;
    fprintf(out, ",\"result\":%s}", value);
    send(out, &text, &length);
}

static void error(const Json *j, size_t id, int code, const char *message) {
    char *text = NULL;
    size_t length = 0;
    FILE *out = reply(&text, &length, j, id);
    if (!out) return;
    fprintf(out, ",\"error\":{\"code\":%d,\"message\":", code);
    json_quote(out, message);
    fputs("}}", out);
    send(out, &text, &length);
}

static char *read_message(void) {
    char line[1024];
    size_t length = 0;
    bool seen = false;
    unsigned headers = 0;
    while (fgets(line, sizeof(line), stdin)) {
        if (++headers > 64 || !strchr(line, '\n')) return NULL;
        if (!strcmp(line, "\r\n") || !strcmp(line, "\n")) {
            if (!seen || !length) return NULL;
            char *text = malloc(length + 1);
            if (!text) return NULL;
            if (fread(text, 1, length, stdin) != length || memchr(text, 0, length)) {
                free(text);
                return NULL;
            }
            text[length] = 0;
            return text;
        }
        if (!strncasecmp(line, "Content-Length:", 15)) {
            const char *p = line + 15;
            while (*p == ' ' || *p == '\t') p++;
            if (seen || !isdigit((unsigned char)*p)) return NULL;
            char *end;
            unsigned long n = strtoul(p, &end, 10);
            while (*end == ' ' || *end == '\t') end++;
            if (n > MAX_MESSAGE || (strcmp(end, "\r\n") && strcmp(end, "\n"))) return NULL;
            length = (size_t)n;
            seen = true;
        }
    }
    return NULL;
}

static char *file_path(const char *uri) {
    if (!uri || strncmp(uri, "file://", 7)) return NULL;
    const char *p = uri + 7;
    if (!strncmp(p, "localhost/", 10)) p += 9;
    if (*p != '/') return NULL;
    char *path = malloc(strlen(p) + 1);
    if (!path) return NULL;
    char *out = path;
    while (*p) {
        if (*p == '%') {
            if (!isxdigit((unsigned char)p[1]) || !isxdigit((unsigned char)p[2])) goto bad;
            char hex[] = {p[1], p[2], 0};
            int c = (int)strtol(hex, NULL, 16);
            if (!c) goto bad;
            *out++ = (char)c;
            p += 3;
        } else {
            if (*p == '?' || *p == '#') goto bad;
            *out++ = *p++;
        }
    }
    *out = 0;
    return path;
bad:
    free(path);
    return NULL;
}

static char *file_uri(const char *path) {
    if (*path != '/') return NULL;
    size_t length = strlen(path);
    char *uri = malloc(8 + length * 3);
    if (!uri) return NULL;
    char *out = strcpy(uri, "file://") + 7;
    static const char hex[] = "0123456789ABCDEF";
    for (const unsigned char *p = (const unsigned char *)path; *p; p++) {
        unsigned char c = *p;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || strchr("/-._~", c)) *out++ = (char)c;
        else { *out++ = '%'; *out++ = hex[c >> 4]; *out++ = hex[c & 15]; }
    }
    *out = 0;
    return uri;
}

static void find_cfpkg(Server *s, const char *argv0) {
    char path[PATH_MAX];
    if ((strchr(argv0, '/') && realpath(argv0, path)) ||
        (!strchr(argv0, '/') && cf_find_executable(argv0, path))) {
        char *slash = strrchr(path, '/');
        if (slash && (size_t)(slash - path) + sizeof("/cfpkg") <= sizeof(path)) {
            strcpy(slash + 1, "cfpkg");
            if (access(path, X_OK) == 0) {
                strcpy(s->cfpkg, path);
                return;
            }
        }
    }
    if (!cf_find_executable("cfpkg", s->cfpkg)) s->cfpkg[0] = 0;
}

/* cfpkg metadata discovers workspace members and path dependencies without
 * running a compiler, build script, or package's external toolchain. */
static void refresh_project(Server *s) {
    json_free(&s->project);
    free(s->metadata);
    s->metadata = NULL;
    if (!s->root || !*s->cfpkg) return;
    FILE *file = tmpfile();
    if (!file) return;
    fflush(NULL);
    pid_t pid = fork();
    if (!pid) {
        alarm(10);
        if (chdir(s->root) || dup2(fileno(file), STDOUT_FILENO) < 0 ||
            !freopen("/dev/null", "r", stdin)) _exit(1);
        execl(s->cfpkg, s->cfpkg, "metadata", "--format-version", "1", (char *)NULL);
        _exit(1);
    }
    if (pid > 0 && cf_wait_child(pid)) {
        long n;
        if (!fseek(file, 0, SEEK_END) && (n = ftell(file)) > 0 && n <= MAX_MESSAGE &&
            !fseek(file, 0, SEEK_SET)) {
            char *text = malloc((size_t)n + 1);
            if (text && fread(text, 1, (size_t)n, file) == (size_t)n) {
                text[n] = 0;
                Json j;
                if (!memchr(text, 0, (size_t)n) && json_parse(&j, text)) {
                    if (json_is(&j, 1, '{')) {
                        s->metadata = text;
                        s->project = j;
                        j = (Json){0};
                        text = NULL;
                    }
                    json_free(&j);
                }
            }
            free(text);
        }
    }
    fclose(file);
}

static CfLanguage language_for(Server *s, const char *path, const char *language) {
    const Json *j = &s->project;
    size_t packages = json_get(j, 1, "packages");
    for (size_t p = json_first(j, packages); p; p = json_next(j, packages, p)) {
        size_t targets = json_get(j, p, "targets");
        for (size_t t = json_first(j, targets); t; t = json_next(j, targets, t)) {
            char *src = json_string(j, json_get(j, t, "src_path"));
            bool match = src && !strcmp(src, path);
            free(src);
            if (match) {
                char *lang = json_string(j, json_get(j, p, "language"));
                CfLanguage l = lang ? cf_frontend_parse(lang) : CF_LANG_AUTO;
                free(lang);
                if (l != CF_LANG_AUTO) return l;
            }
        }
    }
    return language ? cf_frontend_parse(language) : CF_LANG_AUTO;
}

enum RecordKind { DIAGNOSTIC, SYMBOL, OCCURRENCE, OVERFLOW };
typedef struct {
    unsigned line, core, start, end;
    enum RecordKind kind;
    bool definition;
    char path[PATH_MAX], text[1024];
} Record;

typedef struct { FILE *file; const char *path; unsigned count; } Analysis;

static void diagnostic(const CfDiagnostic *d, void *user) {
    Analysis *a = user;
    Record r = {.line = d->line > 0 ? (unsigned)d->line : 1};
    snprintf(r.text, sizeof(r.text), "%s", d->message);
    fwrite(&r, sizeof(r), 1, a->file);
}

static void function(unsigned core, const char *name, const char *path, unsigned line, void *user) {
    Analysis *a = user;
    if (strcmp(path, a->path)) return;
    Record r = {.line = line, .core = core, .kind = SYMBOL};
    snprintf(r.text, sizeof(r.text), "%s", name);
    fwrite(&r, sizeof(r), 1, a->file);
}

static void occurrence(unsigned core, const char *name, const char *path, unsigned line,
                       unsigned start, unsigned end, bool definition, void *user) {
    Analysis *a = user;
    (void)name;
    if (a->count > MAX_OCCURRENCES || !line) return;
    Record r = {.kind = OCCURRENCE, .line = line, .core = core, .start = start,
                .end = end, .definition = definition};
    if (a->count++ == MAX_OCCURRENCES) r.kind = OVERFLOW;
    if (strlen(path) >= sizeof(r.path)) return;
    strcpy(r.path, path);
    fwrite(&r, sizeof(r), 1, a->file);
}

static void range(FILE *out, unsigned line, unsigned start, unsigned end) {
    fprintf(out, "{\"start\":{\"line\":%u,\"character\":%u},"
                 "\"end\":{\"line\":%u,\"character\":%u}}", line, start, line, end);
}

static void clear_occurrences(Document *doc) {
    for (size_t i = 0; i < doc->occurrence_count; i++) free(doc->occurrences[i].uri);
    free(doc->occurrences);
    doc->occurrences = NULL;
    doc->occurrence_count = 0;
}

static int compare_occurrences(const void *ap, const void *bp) {
    const Occurrence *a = ap, *b = bp;
    int cmp = strcmp(a->uri, b->uri);
    if (cmp) return cmp;
#define COMPARE(member) if (a->member != b->member) return a->member < b->member ? -1 : 1
    COMPARE(line); COMPARE(start); COMPARE(end); COMPARE(core); COMPARE(definition);
#undef COMPARE
    return 0;
}

static void load_occurrences(Document *doc, FILE *file) {
    Record r;
    size_t capacity = 0;
    while (fread(&r, sizeof(r), 1, file) == 1) {
        if (r.kind == OVERFLOW) goto fail;
        if (r.kind != OCCURRENCE) continue;
        if (doc->occurrence_count == capacity) {
            capacity = capacity ? capacity * 2 : 32;
            Occurrence *p = realloc(doc->occurrences, capacity * sizeof(*p));
            if (!p) goto fail;
            doc->occurrences = p;
        }
        char *uri = !strcmp(r.path, doc->path) ? strdup(doc->uri) : file_uri(r.path);
        if (!uri) goto fail;
        doc->occurrences[doc->occurrence_count++] = (Occurrence){r.core, r.line - 1,
            r.start, r.end, r.definition, uri};
    }
    if (!doc->occurrence_count) return;
    qsort(doc->occurrences, doc->occurrence_count, sizeof(*doc->occurrences), compare_occurrences);
    size_t count = 1;
    for (size_t i = 1; i < doc->occurrence_count; i++) {
        if (!compare_occurrences(&doc->occurrences[count - 1], &doc->occurrences[i]))
            free(doc->occurrences[i].uri);
        else doc->occurrences[count++] = doc->occurrences[i];
    }
    doc->occurrence_count = count;
    return;
fail:
    clear_occurrences(doc);
}

static const Occurrence *definition_of(const Document *doc, unsigned core) {
    for (size_t i = 0; i < doc->occurrence_count; i++) {
        const Occurrence *o = &doc->occurrences[i];
        if (o->core == core && o->definition) return o;
    }
    return NULL;
}

static void publish(const char *uri, const char *diagnostics) {
    char *text = NULL;
    size_t length = 0;
    FILE *out = open_memstream(&text, &length);
    if (!out) return;
    fputs("{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/publishDiagnostics\",\"params\":{\"uri\":", out);
    json_quote(out, uri);
    fprintf(out, ",\"diagnostics\":%s}}", diagnostics);
    send(out, &text, &length);
}

/* Use the closest enclosing package for headers and non-entry sources too. */
static void add_project_includes(const Json *j, const char *path) {
    size_t packages = json_get(j, 1, "packages");
    size_t owner = 0, longest = 0;
    for (size_t p = json_first(j, packages); p; p = json_next(j, packages, p)) {
        char *manifest = json_string(j, json_get(j, p, "manifest_path"));
        char *slash = manifest ? strrchr(manifest, '/') : NULL;
        size_t len = slash ? (size_t)(slash - manifest + 1) : 0;
        if (len > longest && !strncmp(path, manifest, len)) {
            owner = p;
            longest = len;
        }
        free(manifest);
    }
    size_t dirs = json_get(j, owner, "include_dirs");
    for (size_t i = json_first(j, dirs); i; i = json_next(j, dirs, i)) {
        char *dir = json_string(j, i);
        if (dir) cf_add_include_dir(dir);
        free(dir);
    }
}

static void analyze(Server *server, Document *doc, const char *source) {
    clear_occurrences(doc);
    free(doc->symbols);
    doc->symbols = NULL;
    if (!cf_analysis_supported(doc->language)) return;
    FILE *file = tmpfile();
    if (!file) return;
    Analysis a = {.file = file, .path = doc->path};
    fflush(NULL);
    pid_t pid = fork();
    if (!pid) {
        alarm(10);
        /* Never let compiler chatter corrupt the LSP transport. */
        if (dup2(STDERR_FILENO, STDOUT_FILENO) < 0 ||
            !freopen("/dev/null", "r", stdin)) _exit(1);
        if (doc->language == CF_LANG_C) add_project_includes(&server->project, doc->path);
        int rc = cf_analyze_source(doc->language, source, doc->path, server->root, diagnostic, function, occurrence, &a);
        fflush(file);
        _exit(rc ? 1 : 0);
    }
    bool ok = pid > 0 && cf_wait_child(pid);
    if (ok) { rewind(file); load_occurrences(doc, file); }
    unsigned last_line = 0;
    for (const char *p = source; *p; p++) if (*p == '\n') last_line++;
    char *diagnostics = NULL;
    size_t dl = 0, sl = 0;
    FILE *d = open_memstream(&diagnostics, &dl);
    FILE *s = open_memstream(&doc->symbols, &sl);
    if (d && s) {
        bool first_d = true, first_s = true;
        fputc('[', d);
        fputc('[', s);
        rewind(file);
        Record r;
        while (fread(&r, sizeof(r), 1, file) == 1) {
            unsigned line = r.line ? r.line - 1 : 0;
            if (line > last_line) line = last_line;
            if (r.kind == SYMBOL && ok) {
                if (!first_s) fputc(',', s);
                first_s = false;
                fputs("{\"kind\":12,\"name\":", s);
                json_quote(s, r.text);
                fputs(",\"range\":", s);
                const Occurrence *o = definition_of(doc, r.core);
                if (o && !strcmp(o->uri, doc->uri)) line = o->line;
                else o = NULL;
                range(s, line, o ? o->start : 0, o ? o->end : 0);
                fputs(",\"selectionRange\":", s);
                range(s, line, o ? o->start : 0, o ? o->end : 0);
                fputc('}', s);
            } else if (r.kind == DIAGNOSTIC) {
                if (!first_d) fputc(',', d);
                first_d = false;
                fputs("{\"severity\":1,\"source\":\"cfabric\",\"range\":", d);
                range(d, line, 0, 0);
                fputs(",\"message\":", d);
                json_quote(d, r.text);
                fputc('}', d);
            }
        }
        if (!ok && first_d)
            fputs("{\"severity\":2,\"source\":\"cfabric\",\"range\":{\"start\":{\"line\":0,\"character\":0},"
                  "\"end\":{\"line\":0,\"character\":0}},\"message\":\"CFabric analysis worker failed\"}", d);
        fputc(']', d);
        fputc(']', s);
    }
    if (d) fclose(d);
    if (s) fclose(s);
    fclose(file);
    if (diagnostics && *diagnostics) publish(doc->uri, diagnostics);
    free(diagnostics);
}

static Document **find_doc(Server *s, const char *uri) {
    Document **d = &s->docs;
    while (*d && strcmp((*d)->uri, uri)) d = &(*d)->next;
    return d;
}

static void close_doc(Document **at) {
    Document *d = *at;
    if (!d) return;
    *at = d->next;
    free(d->uri);
    free(d->path);
    free(d->symbols);
    clear_occurrences(d);
    free(d);
}

static void open_doc(Server *s, const Json *j, size_t params) {
    size_t td = json_get(j, params, "textDocument");
    char *uri = json_string(j, json_get(j, td, "uri"));
    char *path = file_path(uri);
    char *text = json_string(j, json_get(j, td, "text"));
    char *lang = json_string(j, json_get(j, td, "languageId"));
    if (uri && path && text) {
        Document **at = find_doc(s, uri);
        close_doc(at);
        Document *d = calloc(1, sizeof(*d));
        if (d) {
            d->uri = uri; uri = NULL;
            d->path = path; path = NULL;
            d->language = language_for(s, d->path, lang);
            d->next = *at;
            *at = d;
            analyze(s, d, text);
        }
    }
    free(uri);
    free(path);
    free(text);
    free(lang);
}

static Document **document(Server *s, const Json *j, size_t params) {
    char *uri = json_string(j, json_get(j, json_get(j, params, "textDocument"), "uri"));
    Document **at = uri ? find_doc(s, uri) : NULL;
    free(uri);
    return at;
}

static bool uint_value(const Json *j, size_t token, unsigned *out) {
    if (!token) return false;
    const char *p = j->text + j->tokens[token].start;
    const char *end = j->text + j->tokens[token].end;
    unsigned value = 0;
    for (; p < end; p++) {
        if (*p < '0' || *p > '9' || value > (UINT_MAX - (*p - '0')) / 10u) return false;
        value = value * 10u + (unsigned)(*p - '0');
    }
    *out = value;
    return true;
}

static void locations(Server *s, const Json *j, size_t id, size_t params, bool references) {
    Document **at = document(s, j, params);
    unsigned line, column;
    size_t pos = json_get(j, params, "position");
    if (!uint_value(j, json_get(j, pos, "line"), &line) ||
        !uint_value(j, json_get(j, pos, "character"), &column)) {
        error(j, id, -32602, "Invalid position");
        return;
    }
    Document *doc = at ? *at : NULL;
    const Occurrence *hit = NULL;
    for (size_t i = 0; doc && i < doc->occurrence_count; i++) {
        const Occurrence *o = &doc->occurrences[i];
        if (o->line == line && column >= o->start && column < o->end && !strcmp(o->uri, doc->uri)) {
            if (hit && hit->core != o->core) { result(j, id, "[]"); return; }
            hit = o;
        }
    }
    if (!hit) { result(j, id, "[]"); return; }
    size_t context = json_get(j, params, "context");
    bool include_definition = json_is(j, json_get(j, context, "includeDeclaration"), 't');
    char *text = NULL;
    size_t length = 0;
    FILE *out = reply(&text, &length, j, id);
    if (!out) return;
    fputs(",\"result\":[", out);
    bool first = true;
    for (size_t i = 0; i < doc->occurrence_count; i++) {
        const Occurrence *o = &doc->occurrences[i];
        if (o->core != hit->core || (references ? o->definition && !include_definition : !o->definition)) continue;
        if (!first) fputc(',', out);
        first = false;
        fputs("{\"uri\":", out);
        json_quote(out, o->uri);
        fputs(",\"range\":", out);
        range(out, o->line, o->start, o->end);
        fputc('}', out);
    }
    fputs("]}", out);
    send(out, &text, &length);
}

static bool dispatch(Server *s, const Json *j) {
    size_t id = json_get(j, 1, "id"), params = json_get(j, 1, "params");
    char *method = json_string(j, json_get(j, 1, "method"));
    char *version = json_string(j, json_get(j, 1, "jsonrpc"));
    bool valid_id = !id || json_is(j, id, '"') || json_is(j, id, 'n') ||
        json_is(j, id, '-') || isdigit((unsigned char)j->text[j->tokens[id].start]);
    if (!method || !version || strcmp(version, "2.0") || !valid_id) {
        error(j, valid_id ? id : 0, -32600, "Invalid Request");
        free(method);
        free(version);
        return true;
    }
    free(version);
    bool running = true;
    if (!strcmp(method, "exit") && !id) running = false;
    else if (!strcmp(method, "initialize") && id && !s->initialized) {
        char *uri = json_string(j, json_get(j, params, "rootUri"));
        if (!uri) {
            size_t folder = json_first(j, json_get(j, params, "workspaceFolders"));
            uri = json_string(j, json_get(j, folder, "uri"));
        }
        s->root = file_path(uri);
        free(uri);
        if (!s->root) s->root = getcwd(NULL, 0);
        s->initialized = true;
        result(j, id, "{\"capabilities\":{\"textDocumentSync\":{\"openClose\":true,\"change\":1,\"save\":true},"
                      "\"documentSymbolProvider\":true,\"definitionProvider\":true,\"referencesProvider\":true},\"serverInfo\":{\"name\":\"CFabric\"}}");
    } else if (!strcmp(method, "initialize") && id) {
        error(j, id, -32600, "Server already initialized");
    } else if (!s->initialized || s->shutdown) {
        if (id) error(j, id, s->shutdown ? -32600 : -32002, "Server not initialized or shut down");
    } else if (!strcmp(method, "initialized") && !id) refresh_project(s);
    else if (!strcmp(method, "shutdown") && id) {
        s->shutdown = true;
        result(j, id, "null");
    } else if (!strcmp(method, "textDocument/didOpen") && !id) open_doc(s, j, params);
    else if (!strcmp(method, "textDocument/didChange") && !id) {
        Document **at = document(s, j, params);
        size_t changes = json_get(j, params, "contentChanges");
        size_t first = json_first(j, changes);
        if (at && *at && first && !json_next(j, changes, first) && !json_get(j, first, "range")) {
            char *text = json_string(j, json_get(j, first, "text"));
            if (text) analyze(s, *at, text);
            free(text);
        }
    } else if (!strcmp(method, "textDocument/didClose") && !id) {
        Document **at = document(s, j, params);
        if (at && *at) { publish((*at)->uri, "[]"); close_doc(at); }
    } else if (!strcmp(method, "textDocument/didSave") && !id) {
        size_t td = json_get(j, params, "textDocument");
        char *uri = json_string(j, json_get(j, td, "uri"));
        const char *base = uri ? strrchr(uri, '/') : NULL;
        if (base && !strcmp(base, "/cfabric.toml")) refresh_project(s);
        free(uri);
    } else if (!strcmp(method, "textDocument/documentSymbol") && id) {
        Document **at = document(s, j, params);
        result(j, id, at && *at && (*at)->symbols ? (*at)->symbols : "[]");
    } else if (!strcmp(method, "textDocument/definition") && id) {
        locations(s, j, id, params, false);
    } else if (!strcmp(method, "textDocument/references") && id) {
        locations(s, j, id, params, true);
    } else if (!strcmp(method, "cfabric/project") && id) {
        refresh_project(s);
        result(j, id, s->metadata ? s->metadata : "null");
    } else if (id) error(j, id, -32601, "Method not found");
    free(method);
    return running;
}

int cf_lsp_run(const char *argv0) {
    Server s = {0};
    find_cfpkg(&s, argv0);
    for (;;) {
        char *text = read_message();
        if (!text) break;
        Json j;
        bool running = true;
        if (json_parse(&j, text)) {
            running = dispatch(&s, &j);
            json_free(&j);
        } else error(&j, 0, -32700, "Parse error");
        free(text);
        if (!running) break;
    }
    while (s.docs) close_doc(&s.docs);
    free(s.root);
    json_free(&s.project);
    free(s.metadata);
    return s.shutdown ? 0 : 1;
}
#else
int cf_lsp_run(const char *argv0) {
    (void)argv0;
    fputs("cfabric: LSP requires a POSIX host\n", stderr);
    return 1;
}
#endif
