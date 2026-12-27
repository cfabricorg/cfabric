#define _POSIX_C_SOURCE 200809L
#include "commands.h"
#include "manifest.h"
#include "util.h"
#include "../../src/lsp/json.h"
#include <ctype.h>
#include <dirent.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#include <process.h>
#define chdir _chdir
#define getcwd(buf, size) _getcwd(buf, (int)(size))
static char *im_strndup(const char *s, size_t n) {
    char *copy = (char *)malloc(n + 1);
    if (!copy) return NULL;
    memcpy(copy, s, n);
    copy[n] = '\0';
    return copy;
}
#define strndup im_strndup
#else
#include <unistd.h>
#endif

typedef struct {
    char *name, *version;
    FILE *out;
    int deps;
} Module;

static void dependency(Module *m, const char *name, const char *version) {
    if (!m->deps++)
        fputs("# External dependencies (install separately)\n", m->out);
    fputs("# ", m->out);
    json_quote(m->out, name);
    if (version) {
        fputc(' ', m->out);
        json_quote(m->out, version);
    }
    fputc('\n', m->out);
}

static char *json_version(Json *j, size_t i) {
    if (json_is(j, i, '"')) return json_string(j, i);
    if (!i || !isdigit((unsigned char)j->text[j->tokens[i].start])) return NULL;
    JsonToken t = j->tokens[i];
    return strndup(j->text + t.start, t.end - t.start);
}

static int read_meta(Module *m, const char *text) {
    Json j;
    if (!json_parse(&j, text)) return 0;
    m->name = json_string(&j, json_get(&j, 1, "name"));
    m->version = json_version(&j, json_get(&j, 1, "version"));
    size_t prereqs = json_get(&j, 1, "prereqs");
    size_t runtime = json_get(&j, prereqs, "runtime");
    size_t req = json_get(&j, runtime, "requires");
    if (!req) req = json_get(&j, 1, "requires");
    int ok = m->name && m->version && (!req || json_is(&j, req, '{'));
    if (ok && req) {
        for (size_t i = req + 1; i < j.tokens[req].next; i = j.tokens[i + 1].next) {
            char *name = json_string(&j, i);
            char *version = json_version(&j, i + 1);
            ok = name && version;
            if (ok) dependency(m, name, version);
            free(name);
            free(version);
            if (!ok) break;
        }
    }
    json_free(&j);
    return ok;
}

/* Parse literal declarations only. Never run a cpanfile as Perl. */
static char *skip(char *p, int perl) {
    for (;;) {
        while (isspace((unsigned char)*p)) p++;
        if (perl ? *p != '#' : strncmp(p, "//", 2)) return p;
        p += strcspn(p, "\n");
    }
}

static char *literal(char **cursor) {
    char *p = *cursor;
    if (*p != '\'' && *p != '"') return NULL;
    char quote = *p++;
    char *start = p, *dst = p;
    while (*p && *p != quote) {
        if (*p == '\\') {
            p++;
            if (*p != quote && *p != '\\') return NULL;
        }
        *dst++ = *p++;
    }
    if (!*p) return NULL;
    *dst = 0;
    *cursor = p + 1;
    return start;
}

static int read_cpanfile(Module *m, char *p) {
    while (*(p = skip(p, 1))) {
        if (strncmp(p, "requires", 8)) return 0;
        p = skip(p + 8, 1);
        int parens = *p == '(';
        if (parens) p = skip(p + 1, 1);
        char *name = literal(&p), *version = NULL;
        if (!name || !*name) return 0;
        p = skip(p, 1);
        char number[64];
        if (*p == ',' || !strncmp(p, "=>", 2)) {
            p = skip(p + (*p == ',' ? 1 : 2), 1);
            version = literal(&p);
            if (!version) {
                size_t len = strspn(p, "0123456789.");
                if (!isdigit((unsigned char)*p) || len >= sizeof(number)) return 0;
                memcpy(number, p, len);
                number[len] = 0;
                version = number;
                p += len;
            }
            p = skip(p, 1);
        }
        if (parens) {
            if (*p != ')') return 0;
            p = skip(p + 1, 1);
        }
        if (*p && *p != ';') return 0;
        if (*p) p++;
        dependency(m, name, version);
    }
    return 1;
}

static int read_vmod(Module *m, char *p) {
    p = skip(p, 0);
    if (strncmp(p, "Module", 6)) return 0;
    p = skip(p + 6, 0);
    if (*p != '{') return 0;
    p = skip(p + 1, 0);
    while (*p != '}') {
        char *key = p;
        while (isalnum((unsigned char)*p) || *p == '_') p++;
        size_t len = p - key;
        p = skip(p, 0);
        if (!len || *p != ':') return 0;
        key[len] = 0;
        p = skip(p + 1, 0);
        if (*p == '[') {
            if (!strcmp(key, "name") || !strcmp(key, "version")) return 0;
            p = skip(p + 1, 0);
            while (*p != ']') {
                char *item = literal(&p);
                if (!item) return 0;
                if (!strcmp(key, "dependencies")) dependency(m, item, NULL);
                p = skip(p, 0);
                if (*p == ',') p = skip(p + 1, 0);
                else if (*p != ']') return 0;
            }
            p++;
        } else {
            char *value = literal(&p);
            if (!value || !strcmp(key, "dependencies")) return 0;
            if (!strcmp(key, "name") || !strcmp(key, "version")) {
                char **field = !strcmp(key, "name") ? &m->name : &m->version;
                if (*field || !(*field = strdup(value))) return 0;
            }
        }
        p = skip(p, 0);
        if (*p == ',') p = skip(p + 1, 0);
    }
    return !*skip(p + 1, 0);
}

static int ends(const char *s, const char *suffix) {
    size_t n = strlen(s), len = strlen(suffix);
    return n >= len && !strcmp(s + n - len, suffix);
}

static int find_entry(char *path, const char *name, int perl) {
    const char *defaults[] = {perl ? "main.pl" : "main.v", perl ? "src/main.pl" : "src/main.v",
                              perl ? "app.pl" : "src/lib.v", NULL};
    for (int i = 0; defaults[i]; i++) {
        if (cfpkg_is_regular_file(defaults[i])) {
            strcpy(path, defaults[i]);
            return 1;
        }
    }
    if (perl) {
        snprintf(path, CFPKG_PATH_MAX, "bin/%s", name);
        if (cfpkg_is_regular_file(path)) return 1;
        snprintf(path, CFPKG_PATH_MAX, "lib/%s.pm", name);
        for (char *p = path; *p; p++) if (*p == '-') *p = '/';
        if (cfpkg_is_regular_file(path)) return 1;
    } else {
        snprintf(path, CFPKG_PATH_MAX, "%s.v", name);
        if (cfpkg_is_regular_file(path)) return 1;
    }
    const char *dirs[] = {".", perl ? "bin" : "src", perl ? "lib" : NULL, NULL};
    int count = 0;
    for (int i = 0; dirs[i]; i++) {
        DIR *dir = opendir(dirs[i]);
        if (!dir) continue;
        struct dirent *e;
        while ((e = readdir(dir))) {
            const char *f = e->d_name;
            if (*f == '.') continue;
            if (perl ? (i != 1 && !ends(f, i == 2 ? ".pm" : ".pl"))
                     : (!ends(f, ".v") || ends(f, "_test.v"))) continue;
            char file[CFPKG_PATH_MAX];
            if (snprintf(file, sizeof(file), "%s%s%s", i ? dirs[i] : "", i ? "/" : "", f)
                >= (int)sizeof(file) || !cfpkg_is_regular_file(file)) continue;
            strcpy(path, file);
            count++;
        }
        closedir(dir);
    }
    return count == 1;
}

static int convert(Module *m, int perl, const char *entry) {
    char cwd[CFPKG_PATH_MAX], path[CFPKG_PATH_MAX];
    if (!m->name) {
        if (!getcwd(cwd, sizeof(cwd))) return 0;
        m->name = strdup(strrchr(cwd, '/') + 1);
        if (!m->name) return 0;
    }
    for (char *p = m->name; *p; p++)
        if (*p == '.' || *p == ' ') *p = '-';
    if (!cfpkg_valid_package_name(m->name)) {
        fprintf(stderr, "cfpkg: invalid package name '%s'\n", m->name);
        return 0;
    }
    if (!entry && find_entry(path, m->name, perl)) entry = path;
    if (!entry || !cfpkg_is_regular_file(entry) || entry[0] == '-' ||
        (!perl && !ends(entry, ".v")) || (perl && !ends(entry, ".pl") &&
         !ends(entry, ".pm") && strncmp(entry, "bin/", 4) && strncmp(entry, "script/", 7))) {
        fputs("cfpkg: specify a single existing source with --entry PATH relative to the package\n", stderr);
        return 0;
    }
    int lib = ends(entry, ".pm");
    if (!perl) {
        char *src, error[512];
        size_t length;
        if (cfpkg_read_file(entry, &src, &length, error, sizeof(error))) {
            fprintf(stderr, "cfpkg: %s\n", error);
            return 0;
        }
        char *p = skip(src, 0);
        lib = !strncmp(p, "module", 6) && isspace((unsigned char)p[6]);
        if (lib) {
            p = skip(p + 6, 0);
            lib = strncmp(p, "main", 4) || isalnum((unsigned char)p[4]) || p[4] == '_';
        }
        free(src);
    }
    const char *version = m->version && *m->version ? m->version : "0.1.0";
    if (*version == 'v') version++;
    char padded[128];
    if (!cfpkg_valid_semver(version)) {
        fputs("# Original version: ", m->out);
        json_quote(m->out, m->version);
        fputc('\n', m->out);
        int n = snprintf(padded, sizeof(padded), "%s%s", version, strchr(version, '.') ? ".0" : ".0.0");
        version = n > 0 && n < (int)sizeof(padded) && cfpkg_valid_semver(padded) ? padded : "0.0.0";
    }
    if (m->deps) fputs("cfpkg: warning: external dependencies listed as comments only\n", stderr);
    const char *kind = lib ? "lib" : "bin";
    fprintf(m->out, "[package]\nname = \"%s\"\nversion = \"%s\"\nlanguage = \"%s\"\n"
            "kind = \"%s\"\n\n[%s]\nname = \"%s\"\npath = ", m->name, version, perl ? "cfperl" : "v", kind, kind, m->name);
    json_quote(m->out, entry);
    fputc('\n', m->out);
    if (perl && cfpkg_is_directory("lib"))
        fputs("\n[profile.dev]\nflags = [\"-Ilib\"]\n\n[profile.release]\nflags = [\"-Ilib\"]\n", m->out);
    return 1;
}

int cfpkg_cmd_import_module(int argc, char **argv, int cpan) {
    const char *file = NULL, *entry = NULL;
    int print = 0, force = 0;
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            printf("Usage: cfpkg import %s [--print|--dry-run] [--force] [--entry PATH] [directory|%s]\n"
                   "Select a source relative to the package. External dependencies become comments.\n",
                   argv[1], cpan ? "META.json|cpanfile" : "v.mod");
            return 0;
        }
        if (!strcmp(argv[i], "--print") || !strcmp(argv[i], "--dry-run")) print = 1;
        else if (!strcmp(argv[i], "--force")) force = 1;
        else if (!strcmp(argv[i], "--entry") && !entry && i + 1 < argc) entry = argv[++i];
        else if (!file && argv[i][0] != '-') file = argv[i];
        else { fprintf(stderr, "cfpkg: unexpected argument '%s'\n", argv[i]); return 2; }
    }
    if (!file) file = ".";
    if (cfpkg_is_directory(file)) {
        if (chdir(file)) { perror(file); return 1; }
        file = !cpan ? "v.mod" : cfpkg_is_regular_file("META.json") ? "META.json" : "cpanfile";
    } else {
        const char *slash = strrchr(file, '/');
        if (slash) {
            char *dir = strndup(file, slash + 1 - file);
            int failed = !dir || chdir(dir);
            free(dir);
            if (failed) { perror(file); return 1; }
            file = slash + 1;
        }
    }
    const char *dest = cfpkg_manifest_name(".");
    if (!print && !force && cfpkg_path_exists(dest)) {
        fprintf(stderr, "cfpkg: %s already exists (use --force to replace it)\n", dest);
        return 1;
    }
    char *data, *text = NULL, error[512];
    size_t size, len = 0;
    if (cfpkg_read_file(file, &data, &size, error, sizeof(error))) {
        fprintf(stderr, "cfpkg: %s\n", error);
        return 1;
    }
#ifdef _WIN32
    /* No open_memstream in the UCRT: buffer through a tmpfile. */
    Module m = {.out = tmpfile()};
#else
    Module m = {.out = open_memstream(&text, &len)};
#endif
    if (!m.out) { free(data); perror("cfpkg"); return 1; }
    int ok = !memchr(data, 0, size) && (!cpan ? read_vmod(&m, data) :
             ends(file, ".json") ? read_meta(&m, data) : read_cpanfile(&m, data));
    if (!ok) fprintf(stderr, "cfpkg: invalid or unsupported %s%s\n", file,
                     cpan ? " (expected CPAN metadata or literal requires statements)" : "");
    else ok = convert(&m, cpan, entry);
    free(m.name);
    free(m.version);
    free(data);
#ifdef _WIN32
    if (ok) {
        if (fflush(m.out) || fseek(m.out, 0, SEEK_END)) ok = 0;
        else {
            long tsize = ftell(m.out);
            if (tsize < 0 || fseek(m.out, 0, SEEK_SET)) ok = 0;
            else {
                text = (char *)malloc((size_t)tsize + 1);
                if (!text) ok = 0;
                else {
                    len = fread(text, 1, (size_t)tsize, m.out);
                    text[len] = '\0';
                    if (len != (size_t)tsize) ok = 0;
                }
            }
        }
    }
#endif
    if (fclose(m.out)) ok = 0;
    CfPkgManifest *manifest = NULL;
    CfPkgManifestError err;
    if (ok && cfpkg_manifest_parse(text, len, &manifest, &err)) {
        fprintf(stderr, "cfpkg: %s\n", err.message);
        ok = 0;
    }
    if (manifest) cfpkg_manifest_free(manifest);
    if (ok && print) ok = fwrite(text, 1, len, stdout) == len;
    else if (ok && cfpkg_write_file_atomic(dest, text, len, error, sizeof(error))) {
        fprintf(stderr, "cfpkg: %s\n", error);
        ok = 0;
    }
    free(text);
    return !ok;
}
