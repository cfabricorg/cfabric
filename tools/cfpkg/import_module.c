#define _POSIX_C_SOURCE 200809L
#include "commands.h"
#include "manifest.h"
#include "util.h"
#include "../../src/lsp/json.h"
#include <ctype.h>
#include <dirent.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct {
    char *name, *version;
    FILE *out;
    int deps;
} Module;

static void dependency(Module *m, const char *name) {
    if (!m->deps++)
        fputs("# External dependencies (install separately)\n", m->out);
    fputs("# ", m->out);
    json_quote(m->out, name);
    fputc('\n', m->out);
}

static char *skip(char *p) {
    for (;;) {
        while (isspace((unsigned char)*p)) p++;
        if (strncmp(p, "//", 2)) return p;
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

static int read_vmod(Module *m, char *p) {
    p = skip(p);
    if (strncmp(p, "Module", 6)) return 0;
    p = skip(p + 6);
    if (*p != '{') return 0;
    p = skip(p + 1);
    while (*p != '}') {
        char *key = p;
        while (isalnum((unsigned char)*p) || *p == '_') p++;
        size_t len = p - key;
        p = skip(p);
        if (!len || *p != ':') return 0;
        key[len] = 0;
        p = skip(p + 1);
        if (*p == '[') {
            if (!strcmp(key, "name") || !strcmp(key, "version")) return 0;
            p = skip(p + 1);
            while (*p != ']') {
                char *item = literal(&p);
                if (!item) return 0;
                if (!strcmp(key, "dependencies")) dependency(m, item);
                p = skip(p);
                if (*p == ',') p = skip(p + 1);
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
        p = skip(p);
        if (*p == ',') p = skip(p + 1);
    }
    return !*skip(p + 1);
}

static int ends(const char *s, const char *suffix) {
    size_t n = strlen(s), len = strlen(suffix);
    return n >= len && !strcmp(s + n - len, suffix);
}

static int find_entry(char *path, const char *name) {
    const char *defaults[] = {"main.v", "src/main.v", "src/lib.v", NULL};
    for (int i = 0; defaults[i]; i++) {
        if (cfpkg_is_regular_file(defaults[i])) {
            strcpy(path, defaults[i]);
            return 1;
        }
    }
    snprintf(path, CFPKG_PATH_MAX, "%s.v", name);
    if (cfpkg_is_regular_file(path)) return 1;
    const char *dirs[] = {".", "src", NULL};
    int count = 0;
    for (int i = 0; dirs[i]; i++) {
        DIR *dir = opendir(dirs[i]);
        if (!dir) continue;
        struct dirent *e;
        while ((e = readdir(dir))) {
            const char *f = e->d_name;
            if (*f == '.') continue;
            if (!ends(f, ".v") || ends(f, "_test.v")) continue;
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

static int convert(Module *m, const char *entry) {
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
    if (!entry && find_entry(path, m->name)) entry = path;
    if (!entry || !cfpkg_is_regular_file(entry) || entry[0] == '-' ||
        !ends(entry, ".v")) {
        fputs("cfpkg: specify a single existing source with --entry PATH relative to the package\n", stderr);
        return 0;
    }
    int lib;
    {
        char *src, error[512];
        size_t length;
        if (cfpkg_read_file(entry, &src, &length, error, sizeof(error))) {
            fprintf(stderr, "cfpkg: %s\n", error);
            return 0;
        }
        char *p = skip(src);
        lib = !strncmp(p, "module", 6) && isspace((unsigned char)p[6]);
        if (lib) {
            p = skip(p + 6);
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
            "kind = \"%s\"\n\n[%s]\nname = \"%s\"\npath = ", m->name, version, "v", kind, kind, m->name);
    json_quote(m->out, entry);
    fputc('\n', m->out);
    return 1;
}

int cfpkg_cmd_import_module(int argc, char **argv) {
    const char *file = NULL, *entry = NULL;
    int print = 0, force = 0;
    for (int i = 2; i < argc; i++) {
        if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
            printf("Usage: cfpkg import %s [--print|--dry-run] [--force] [--entry PATH] [directory|v.mod]\n"
                   "Select a source relative to the package. External dependencies become comments.\n",
                   argv[1]);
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
        file = "v.mod";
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
    const char *dest = "cfabric.toml";
    if (!print && !force && cfpkg_path_exists(dest)) {
        fputs("cfpkg: cfabric.toml already exists (use --force to replace it)\n", stderr);
        return 1;
    }
    char *data, *text = NULL, error[512];
    size_t size, len = 0;
    if (cfpkg_read_file(file, &data, &size, error, sizeof(error))) {
        fprintf(stderr, "cfpkg: %s\n", error);
        return 1;
    }
    Module m = {.out = open_memstream(&text, &len)};
    if (!m.out) { free(data); perror("cfpkg"); return 1; }
    int ok = !memchr(data, 0, size) && read_vmod(&m, data);
    if (!ok) fprintf(stderr, "cfpkg: invalid or unsupported %s\n", file);
    else ok = convert(&m, entry);
    free(m.name);
    free(m.version);
    free(data);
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
