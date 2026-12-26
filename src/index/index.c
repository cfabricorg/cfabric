#include "cfabric_ir.h"
#include "index.h"
#include "util.h"
#if defined(__linux__) || defined(__APPLE__)
#include <unistd.h>
#include <stdlib.h>
#include <string.h>

#define MAX_METADATA (8u * 1024u * 1024u)
#define MAX_OCCURRENCES 4096u

void cf_project_free(CfProject *s) {
    free(s->root);
    json_free(&s->project);
    free(s->metadata);
}

void cf_project_init(CfProject *s, const char *argv0) {
    *s = (CfProject){0};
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
void cf_project_refresh(CfProject *s) {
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
        if (!fseek(file, 0, SEEK_END) && (n = ftell(file)) > 0 && n <= MAX_METADATA &&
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

CfLanguage cf_project_language(const CfProject *s, const char *path, const char *language) {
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

/* Use the closest enclosing package for headers and non-entry sources too. */
static void apply_project_options(const Json *j, const char *path) {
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
    g_cf.allow_buffer_growth = json_is(j, json_get(j, owner, "grow_buffers"), 't');
    size_t dirs = json_get(j, owner, "include_dirs");
    for (size_t i = json_first(j, dirs); i; i = json_next(j, dirs, i)) {
        char *dir = json_string(j, i);
        if (dir) cf_add_include_dir(dir);
        free(dir);
    }
}

bool cf_index_source(const CfProject *server, CfLanguage language, const char *path,
                     const char *source, FILE *file) {
    Analysis a = {.file = file, .path = path};
    fflush(NULL);
    pid_t pid = fork();
    if (!pid) {
        alarm(10);
        /* Never let compiler chatter corrupt the LSP transport. */
        if (dup2(STDERR_FILENO, STDOUT_FILENO) < 0 ||
            !freopen("/dev/null", "r", stdin)) _exit(1);
        if (language == CF_LANG_C) apply_project_options(&server->project, path);
        int rc = cf_analyze_source(language, source, path, server->root, diagnostic, function, occurrence, &a);
        fflush(file);
        _exit(rc ? 1 : 0);
    }
    return pid > 0 && cf_wait_child(pid);
}
#endif
