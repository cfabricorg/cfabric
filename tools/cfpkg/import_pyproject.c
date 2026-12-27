#define _POSIX_C_SOURCE 200809L

#include "import_pyproject.h"

#include "manifest.h"
#include "toml.h"
#include "util.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *const import_pyproject_help =
    "Usage: cfpkg import pyproject [options] [pyproject.toml]\n"
    "\n"
    "Convert a PEP 621 pyproject.toml manifest to cfpkg.toml without\n"
    "modifying pyproject.toml or Python sources.\n"
    "\n"
    "Options:\n"
    "  --dry-run        Validate and print the generated cfpkg.toml\n"
    "  --print          Alias for --dry-run\n"
    "  --force          Overwrite existing cfpkg.toml\n"
    "  --best-effort    Warn and skip unsupported dependencies instead of failing\n"
    "  -h, --help       Show this help\n";

typedef struct {
    char *data;
    size_t len;
    size_t cap;
    int failed;
} Buf;

static void buf_appendf(Buf *b, const char *fmt, ...) {
    if (b->failed) return;
    va_list ap, cp;
    va_start(ap, fmt);
    va_copy(cp, ap);
    int n = vsnprintf(NULL, 0, fmt, cp);
    va_end(cp);
    if (n < 0) { b->failed = 1; va_end(ap); return; }
    size_t need = b->len + (size_t)n + 1;
    if (need > b->cap) {
        size_t cap = b->cap ? b->cap : 512;
        while (cap < need) cap *= 2;
        char *grown = (char *)realloc(b->data, cap);
        if (!grown) { b->failed = 1; va_end(ap); return; }
        b->data = grown;
        b->cap = cap;
    }
    vsnprintf(b->data + b->len, b->cap - b->len, fmt, ap);
    b->len += (size_t)n;
    va_end(ap);
}

static char *ip_dup(const char *s, size_t n) {
    char *p = (char *)malloc(n + 1);
    if (!p) return NULL;
    if (n) memcpy(p, s, n);
    p[n] = '\0';
    return p;
}

static char *ip_join(const char *a, const char *b) {
    size_t al = strlen(a), bl = strlen(b);
    int slash = al > 0 && a[al - 1] != '/';
    char *out = (char *)malloc(al + (size_t)slash + bl + 1);
    if (!out) return NULL;
    memcpy(out, a, al);
    if (slash) out[al++] = '/';
    memcpy(out + al, b, bl + 1);
    return out;
}

static char *ip_dirname(const char *path) {
    const char *slash = strrchr(path, '/');
    if (!slash) return ip_dup(".", 1);
    if (slash == path) return ip_dup("/", 1);
    return ip_dup(path, (size_t)(slash - path));
}

static const CfPkgTomlEntry *ip_find(const CfPkgTomlValue *t, const char *key) {
    if (!t || t->kind != CFPKG_TOML_TABLE) return NULL;
    size_t klen = strlen(key);
    for (size_t i = 0; i < t->as.table.count; i++) {
        const CfPkgTomlEntry *e = &t->as.table.entries[i];
        if (e->key_len == klen && !memcmp(e->key, key, klen)) return e;
    }
    return NULL;
}

static char *ip_normalize_mod(const char *name) {
    size_t n = strlen(name);
    char *out = ip_dup(name, n);
    if (!out) return NULL;
    for (size_t i = 0; i < n; i++) {
        if (out[i] == '-') out[i] = '_';
    }
    return out;
}

static void ip_error(const char *fmt, ...) {
    fputs("cfpkg: error: ", stderr);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

static void ip_warn(const char *fmt, ...) {
    fputs("cfpkg: warning: ", stderr);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

/* Parse a minimal PEP 508 entry:
 *   "pkg @ file:///path/to/pkg" -> name + local path
 *   "pkg>=1.0" / "pkg" -> name only (unsupported registry dep) */
static int parse_pep508(const char *spec, char **out_name, char **out_path) {
    *out_name = NULL;
    *out_path = NULL;
    while (*spec && isspace((unsigned char)*spec)) spec++;
    const char *ne = spec;
    while (*ne && (isalnum((unsigned char)*ne) || *ne == '_' || *ne == '-' || *ne == '.')) ne++;
    if (ne == spec) return 0;
    *out_name = ip_dup(spec, (size_t)(ne - spec));
    if (!*out_name) return 0;

    const char *at = strchr(ne, '@');
    if (at) {
        const char *url = at + 1;
        while (*url && isspace((unsigned char)*url)) url++;
        if (!strncmp(url, "file://", 7)) {
            const char *p = url + 7;
            const char *pe = p + strlen(p);
            while (pe > p && (isspace((unsigned char)pe[-1]) || pe[-1] == ';')) pe--;
            *out_path = ip_dup(p, (size_t)(pe - p));
        }
    }
    return 1;
}

typedef struct {
    char *name;
    char *path;
} DepItem;

typedef struct {
    char *name;
    char *path;
} BinItem;

static int generate_from_pyproject(const char *pyproject_path, int best_effort,
                                   Buf *out, char **out_dir) {
    char error[512];
    char *src = NULL;
    size_t len = 0;
    if (cfpkg_read_file(pyproject_path, &src, &len, error, sizeof(error)) != 0) {
        ip_error("%s", error);
        return 1;
    }
    CfPkgTomlValue *root = NULL;
    CfPkgTomlError terr;
    if (cfpkg_toml_parse(src, len, &root, &terr) != 0) {
        ip_error("%s:%d:%d: %s", pyproject_path, terr.line, terr.column, terr.message);
        free(src);
        return 1;
    }
    free(src);

    const CfPkgTomlEntry *proj_e = ip_find(root, "project");
    if (!proj_e || proj_e->value->kind != CFPKG_TOML_TABLE) {
        ip_error("%s: missing [project] table", pyproject_path);
        cfpkg_toml_free(root);
        return 1;
    }
    const CfPkgTomlValue *proj = proj_e->value;
    const CfPkgTomlEntry *name_e = ip_find(proj, "name");
    if (!name_e || name_e->value->kind != CFPKG_TOML_STRING) {
        ip_error("%s: missing string project.name", pyproject_path);
        cfpkg_toml_free(root);
        return 1;
    }
    char *pkg_name = ip_dup(name_e->value->as.string.data, name_e->value->as.string.length);
    if (!pkg_name || !cfpkg_valid_package_name(pkg_name)) {
        ip_error("%s: invalid project.name '%s'", pyproject_path, pkg_name ? pkg_name : "");
        free(pkg_name);
        cfpkg_toml_free(root);
        return 1;
    }
    const CfPkgTomlEntry *ver_e = ip_find(proj, "version");
    char *pkg_ver = ver_e && ver_e->value->kind == CFPKG_TOML_STRING
                        ? ip_dup(ver_e->value->as.string.data, ver_e->value->as.string.length)
                        : ip_dup("0.1.0", 5);
    if (!pkg_ver || !cfpkg_valid_semver(pkg_ver)) {
        if (best_effort) {
            ip_warn("%s: non-semver version '%s', using 0.1.0", pyproject_path, pkg_ver ? pkg_ver : "");
            free(pkg_ver);
            pkg_ver = ip_dup("0.1.0", 5);
        } else {
            ip_error("%s: invalid version '%s' (expected MAJOR.MINOR.PATCH)", pyproject_path, pkg_ver ? pkg_ver : "");
            free(pkg_name);
            free(pkg_ver);
            cfpkg_toml_free(root);
            return 1;
        }
    }

    char *pkg_dir = ip_dirname(pyproject_path);
    *out_dir = pkg_dir;
    char *mod_name = ip_normalize_mod(pkg_name);

    /* Discover library root */
    char *lib_path = NULL;
    char cand[1024];
    snprintf(cand, sizeof(cand), "src/%s/__init__.py", mod_name);
    char *abs = ip_join(pkg_dir, cand);
    if (abs && cfpkg_is_regular_file(abs)) lib_path = ip_dup(cand, strlen(cand));
    free(abs);
    if (!lib_path) {
        abs = ip_join(pkg_dir, "src/lib.py");
        if (abs && cfpkg_is_regular_file(abs)) lib_path = ip_dup("src/lib.py", 10);
        free(abs);
    }
    if (!lib_path) {
        snprintf(cand, sizeof(cand), "%s/__init__.py", mod_name);
        abs = ip_join(pkg_dir, cand);
        if (abs && cfpkg_is_regular_file(abs)) lib_path = ip_dup(cand, strlen(cand));
        free(abs);
    }

    /* Discover binaries */
    BinItem *bins = NULL;
    size_t bin_count = 0;
    const CfPkgTomlEntry *scripts_e = ip_find(proj, "scripts");
    if (scripts_e && scripts_e->value->kind == CFPKG_TOML_TABLE) {
        for (size_t i = 0; i < scripts_e->value->as.table.count; i++) {
            const CfPkgTomlEntry *se = &scripts_e->value->as.table.entries[i];
            if (se->value->kind != CFPKG_TOML_STRING) continue;
            char *sname = ip_dup(se->key, se->key_len);
            char *bpath = NULL;
            char rel[512];
            snprintf(rel, sizeof(rel), "src/bin/%s.py", sname);
            char *test_abs = ip_join(pkg_dir, rel);
            if (test_abs && cfpkg_is_regular_file(test_abs)) {
                bpath = ip_dup(rel, strlen(rel));
            } else {
                free(test_abs);
                test_abs = ip_join(pkg_dir, "src/main.py");
                if (test_abs && cfpkg_is_regular_file(test_abs))
                    bpath = ip_dup("src/main.py", 11);
                else
                    bpath = ip_dup(rel, strlen(rel));
            }
            free(test_abs);
            BinItem *grown = (BinItem *)realloc(bins, (bin_count + 1) * sizeof(*grown));
            if (grown) {
                bins = grown;
                bins[bin_count].name = sname;
                bins[bin_count].path = bpath;
                bin_count++;
            } else {
                free(sname);
                free(bpath);
            }
        }
    }
    if (bin_count == 0) {
        char *main_abs = ip_join(pkg_dir, "src/main.py");
        if (main_abs && cfpkg_is_regular_file(main_abs)) {
            bins = (BinItem *)malloc(sizeof(*bins));
            if (bins) {
                bins[0].name = ip_dup(pkg_name, strlen(pkg_name));
                bins[0].path = ip_dup("src/main.py", 11);
                bin_count = 1;
            }
        }
        free(main_abs);
    }

    /* Collect path dependencies */
    DepItem *deps = NULL;
    size_t dep_count = 0;
    const CfPkgTomlEntry *deps_e = ip_find(proj, "dependencies");
    int fail = 0;
    if (deps_e && deps_e->value->kind == CFPKG_TOML_ARRAY) {
        for (size_t i = 0; i < deps_e->value->as.array.count; i++) {
            const CfPkgTomlValue *item = deps_e->value->as.array.items[i];
            if (item->kind != CFPKG_TOML_STRING) continue;
            char *spec = ip_dup(item->as.string.data, item->as.string.length);
            char *dname = NULL, *dpath = NULL;
            if (spec && parse_pep508(spec, &dname, &dpath)) {
                if (dpath) {
                    DepItem *grown = (DepItem *)realloc(deps, (dep_count + 1) * sizeof(*grown));
                    if (grown) {
                        deps = grown;
                        deps[dep_count].name = dname;
                        deps[dep_count].path = dpath;
                        dep_count++;
                        dname = NULL;
                        dpath = NULL;
                    }
                } else if (best_effort) {
                    ip_warn("%s: skipping unsupported non-path dependency '%s'", pyproject_path, spec);
                } else {
                    ip_error("%s: unsupported non-path dependency '%s' (use --best-effort to skip)",
                             pyproject_path, spec);
                    fail = 1;
                }
            }
            free(dname);
            free(dpath);
            free(spec);
            if (fail) break;
        }
    }

    /* Also check [tool.cfpkg.dependencies] for path entries */
    const CfPkgTomlEntry *tool_e = ip_find(root, "tool");
    if (!fail && tool_e && tool_e->value->kind == CFPKG_TOML_TABLE) {
        const CfPkgTomlEntry *cf_e = ip_find(tool_e->value, "cfpkg");
        if (cf_e && cf_e->value->kind == CFPKG_TOML_TABLE) {
            const CfPkgTomlEntry *td_e = ip_find(cf_e->value, "dependencies");
            if (td_e && td_e->value->kind == CFPKG_TOML_TABLE) {
                for (size_t i = 0; i < td_e->value->as.table.count; i++) {
                    const CfPkgTomlEntry *de = &td_e->value->as.table.entries[i];
                    if (de->value->kind != CFPKG_TOML_TABLE) continue;
                    const CfPkgTomlEntry *pe = ip_find(de->value, "path");
                    if (!pe || pe->value->kind != CFPKG_TOML_STRING) continue;
                    DepItem *grown = (DepItem *)realloc(deps, (dep_count + 1) * sizeof(*grown));
                    if (grown) {
                        deps = grown;
                        deps[dep_count].name = ip_dup(de->key, de->key_len);
                        deps[dep_count].path = ip_dup(pe->value->as.string.data, pe->value->as.string.length);
                        dep_count++;
                    }
                }
            }
        }
    }

    if (!fail) {
        const char *kind = bin_count > 0 ? "bin" : "lib";
        buf_appendf(out,
                    "[package]\n"
                    "name = \"%s\"\n"
                    "version = \"%s\"\n"
                    "language = \"python\"\n"
                    "kind = \"%s\"\n",
                    pkg_name, pkg_ver, kind);
        if (lib_path) {
            buf_appendf(out,
                        "\n[lib]\n"
                        "name = \"%s\"\n"
                        "path = \"%s\"\n",
                        mod_name, lib_path);
        }
        for (size_t i = 0; i < bin_count; i++) {
            buf_appendf(out,
                        "\n[[bin]]\n"
                        "name = \"%s\"\n"
                        "path = \"%s\"\n",
                        bins[i].name, bins[i].path);
        }
        if (dep_count > 0) {
            buf_appendf(out, "\n[dependencies]\n");
            for (size_t i = 0; i < dep_count; i++) {
                buf_appendf(out, "%s = { path = \"%s\" }\n", deps[i].name, deps[i].path);
            }
        }
        if (out->failed) fail = 1;
    }

    for (size_t i = 0; i < bin_count; i++) { free(bins[i].name); free(bins[i].path); }
    free(bins);
    for (size_t i = 0; i < dep_count; i++) { free(deps[i].name); free(deps[i].path); }
    free(deps);
    free(lib_path);
    free(mod_name);
    free(pkg_name);
    free(pkg_ver);
    cfpkg_toml_free(root);
    return fail ? 1 : 0;
}

int cfpkg_cmd_import_pyproject(int argc, char **argv) {
    int dry_run = 0;
    int force = 0;
    int best_effort = 0;
    const char *input = NULL;
    for (int i = 2; i < argc; i++) {
        const char *arg = argv[i];
        if (!strcmp(arg, "-h") || !strcmp(arg, "--help")) {
            fputs(import_pyproject_help, stdout);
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
        if (!strcmp(arg, "--best-effort")) {
            best_effort = 1;
            continue;
        }
        if (arg[0] == '-') {
            ip_error("unknown option '%s'", arg);
            return 2;
        }
        if (input) {
            ip_error("unexpected argument '%s'", arg);
            return 2;
        }
        input = arg;
    }
    if (!input) input = "pyproject.toml";

    Buf out;
    memset(&out, 0, sizeof(out));
    char *pkg_dir = NULL;
    int rc = generate_from_pyproject(input, best_effort, &out, &pkg_dir);
    if (rc != 0) {
        free(out.data);
        free(pkg_dir);
        return rc;
    }
    if (dry_run) {
        fwrite(out.data, 1, out.len, stdout);
        free(out.data);
        free(pkg_dir);
        return 0;
    }
    char *target = ip_join(pkg_dir, cfpkg_manifest_name(pkg_dir));
    if (!target) {
        ip_error("out of memory");
        free(out.data);
        free(pkg_dir);
        return 1;
    }
    if (!force && cfpkg_path_exists(target)) {
        ip_error("'%s' already exists (use --force to overwrite)", target);
        free(target);
        free(out.data);
        free(pkg_dir);
        return 1;
    }
    char error[512];
    if (cfpkg_write_file(target, out.data, out.len, error, sizeof(error)) != 0) {
        ip_error("%s", error);
        free(target);
        free(out.data);
        free(pkg_dir);
        return 1;
    }
    printf("Generated %s\n", target);
    free(target);
    free(out.data);
    free(pkg_dir);
    return 0;
}
