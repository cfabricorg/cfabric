/* Microkernel test-OS target for cfpkg: `cfpkg kernel microkernel ...`.
 *
 * Drives the bare-metal microkernel under examples/microkernel:
 *   build  compile the single-TU kernel once per architecture with cfabric
 *          (fingerprint-cached, parallel across arches)
 *   test   build stale arches, boot each ELF under QEMU, validate the UART
 *          transcript and exit status
 *   run    build one arch and attach QEMU to the terminal
 *   list   show configured arches, QEMU availability and built images
 *
 * The manifest (microkernel.toml) owns the source list, include roots,
 * per-arch cfabric target/define and the QEMU/expect metadata.
 */
#define _POSIX_C_SOURCE 200809L

#include "kernel.h"
#include "util.h"
#include "toml.h"
#include "sha256.h"

#include <errno.h>
#include <dirent.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#ifdef _WIN32
#include <io.h>
#include <process.h>
#include <direct.h>
typedef intptr_t mk_pid_t;
#define mk_mkdir_one(path) _mkdir(path)
#define access(path, mode) _access(path, mode)
#else
#include <sys/wait.h>
#include <unistd.h>
#include <poll.h>
#include <signal.h>
typedef pid_t mk_pid_t;
#define mk_mkdir_one(path) mkdir(path, 0777)
#endif

#define MK_DEFAULT_SRCDIR "examples/microkernel"
#define MK_MANIFEST "microkernel.toml"

static const char *g_mk_argv0 = NULL;

/* ------------------------------------------------------------------ */
/* small helpers                                                       */

static void mk_err(char *err, size_t errsz, const char *fmt, ...) {
    if (!err || !errsz) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(err, errsz, fmt, ap);
    va_end(ap);
}

static char *mk_strdup(const char *s) {
    size_t n = strlen(s);
    char *copy = (char *)malloc(n + 1);
    if (!copy) return NULL;
    memcpy(copy, s, n + 1);
    return copy;
}

static char *mk_dup_len(const char *s, size_t n) {
    char *copy = (char *)malloc(n + 1);
    if (!copy) return NULL;
    memcpy(copy, s, n);
    copy[n] = '\0';
    return copy;
}

static char *mk_join2(const char *a, const char *b) {
    size_t la = strlen(a), lb = strlen(b);
    int slash = la > 0 && a[la - 1] != '/' && a[la - 1] != '\\';
    char *out = (char *)malloc(la + (size_t)slash + lb + 1);
    if (!out) return NULL;
    memcpy(out, a, la);
    size_t p = la;
    if (slash) out[p++] = '/';
    memcpy(out + p, b, lb + 1);
    return out;
}

static char *mk_join3(const char *a, const char *b, const char *c) {
    char *ab = mk_join2(a, b);
    if (!ab) return NULL;
    char *abc = mk_join2(ab, c);
    free(ab);
    return abc;
}

static char *mk_concat(const char *a, const char *b) {
    size_t la = strlen(a), lb = strlen(b);
    char *out = (char *)malloc(la + lb + 1);
    if (!out) return NULL;
    memcpy(out, a, la);
    memcpy(out + la, b, lb + 1);
    return out;
}

static void mk_upper_ident(const char *name, char *out, size_t cap) {
    size_t p = 0;
    const char *prefix = "CF_MK_ARCH_";
    while (*prefix && p + 1 < cap) out[p++] = *prefix++;
    for (const char *s = name; *s && p + 1 < cap; s++) {
        char c = *s;
        if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
        else if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9'))) c = '_';
        out[p++] = c;
    }
    out[p] = '\0';
}

/* ------------------------------------------------------------------ */
/* growable string list                                                */

typedef struct {
    char **items;
    size_t count;
    size_t cap;
} MkList;

static int mk_list_push(MkList *list, const char *item) {
    if (list->count == list->cap) {
        size_t next = list->cap ? list->cap * 2 : 8;
        char **grown = (char **)realloc(list->items, next * sizeof(*grown));
        if (!grown) return -1;
        list->items = grown;
        list->cap = next;
    }
    char *copy = mk_strdup(item);
    if (!copy) return -1;
    list->items[list->count++] = copy;
    return 0;
}

static void mk_list_free(MkList *list) {
    for (size_t i = 0; i < list->count; i++) free(list->items[i]);
    free(list->items);
    list->items = NULL;
    list->count = 0;
    list->cap = 0;
}

static int mk_cmp_str(const void *a, const void *b) {
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static void mk_list_sort_unique(MkList *list) {
    if (list->count < 2) return;
    qsort(list->items, list->count, sizeof(*list->items), mk_cmp_str);
    size_t w = 1;
    for (size_t r = 1; r < list->count; r++) {
        if (strcmp(list->items[r], list->items[w - 1]) != 0) {
            list->items[w++] = list->items[r];
        } else {
            free(list->items[r]);
        }
    }
    list->count = w;
}

/* ------------------------------------------------------------------ */
/* manifest                                                            */

typedef struct {
    char *name;
    char *cfabric_arch;
    char *define;
    MkList qemu;
    MkList expect;
    int timeout;
} MkArch;

typedef struct {
    char *srcdir;
    char *manifest_path;
    char *manifest_text;
    size_t manifest_len;
    MkList sources;
    MkList include_dirs;
    MkList flags;
    MkList release_flags;
    char *image;
    MkArch *archs;
    size_t narchs;
    MkList input_files;
} MkConfig;

static void mk_config_free(MkConfig *cfg) {
    free(cfg->srcdir);
    free(cfg->manifest_path);
    free(cfg->manifest_text);
    mk_list_free(&cfg->sources);
    mk_list_free(&cfg->include_dirs);
    mk_list_free(&cfg->flags);
    mk_list_free(&cfg->release_flags);
    free(cfg->image);
    for (size_t i = 0; i < cfg->narchs; i++) {
        free(cfg->archs[i].name);
        free(cfg->archs[i].cfabric_arch);
        free(cfg->archs[i].define);
        mk_list_free(&cfg->archs[i].qemu);
        mk_list_free(&cfg->archs[i].expect);
    }
    free(cfg->archs);
    mk_list_free(&cfg->input_files);
    memset(cfg, 0, sizeof(*cfg));
}

static void mk_check_keys(const CfPkgTomlValue *table, const char *const *allowed,
                          const char *label, char *err, size_t errsz) {
    for (size_t i = 0; i < table->as.table.count; i++) {
        CfPkgTomlEntry *e = &table->as.table.entries[i];
        int ok = 0;
        for (const char *const *a = allowed; *a; a++) {
            if (e->key_len == strlen(*a) && memcmp(e->key, *a, e->key_len) == 0) {
                ok = 1;
                break;
            }
        }
        if (!ok) {
            mk_err(err, errsz, "%s: unknown key '%.*s'", label, (int)e->key_len, e->key);
            return;
        }
    }
}

static int mk_value_string(const CfPkgTomlValue *v, const char *label,
                           char **out, char *err, size_t errsz) {
    if (v->kind != CFPKG_TOML_STRING) {
        mk_err(err, errsz, "%s must be a string", label);
        return -1;
    }
    if (memchr(v->as.string.data, '\0', v->as.string.length)) {
        mk_err(err, errsz, "%s must not contain NUL bytes", label);
        return -1;
    }
    *out = mk_dup_len(v->as.string.data, v->as.string.length);
    if (!*out) {
        mk_err(err, errsz, "out of memory");
        return -1;
    }
    return 0;
}

static int mk_value_string_array(const CfPkgTomlValue *v, const char *label,
                                 MkList *out, char *err, size_t errsz) {
    if (v->kind != CFPKG_TOML_ARRAY) {
        mk_err(err, errsz, "%s must be an array of strings", label);
        return -1;
    }
    for (size_t i = 0; i < v->as.array.count; i++) {
        const CfPkgTomlValue *item = v->as.array.items[i];
        if (item->kind != CFPKG_TOML_STRING) {
            mk_err(err, errsz, "%s[%zu] must be a string", label, i);
            return -1;
        }
        if (memchr(item->as.string.data, '\0', item->as.string.length)) {
            mk_err(err, errsz, "%s[%zu] must not contain NUL bytes", label, i);
            return -1;
        }
        char *copy = mk_dup_len(item->as.string.data, item->as.string.length);
        if (!copy) {
            mk_err(err, errsz, "out of memory");
            return -1;
        }
        if (mk_list_push(out, copy) != 0) {
            free(copy);
            mk_err(err, errsz, "out of memory");
            return -1;
        }
        free(copy);
    }
    return 0;
}

static int mk_parse_arch(const char *srcdir_manifest, const char *name, size_t name_len,
                         const CfPkgTomlValue *table, MkArch *arch,
                         char *err, size_t errsz) {
    memset(arch, 0, sizeof(*arch));
    arch->timeout = 30;
    arch->name = mk_dup_len(name, name_len);
    if (!arch->name) {
        mk_err(err, errsz, "out of memory");
        return -1;
    }
    char label[256];
    snprintf(label, sizeof(label), "%.*s.archs.%.*s", (int)strlen(srcdir_manifest),
             srcdir_manifest, (int)name_len, name);
    if (table->kind != CFPKG_TOML_TABLE) {
        mk_err(err, errsz, "%s must be a table", label);
        return -1;
    }
    static const char *const allowed[] = {
        "cfabric_arch", "define", "qemu", "timeout", "expect", NULL
    };
    char keylabel[300];
    snprintf(keylabel, sizeof(keylabel), "%.*s", (int)name_len, name);
    char kerr[240] = {0};
    mk_check_keys(table, allowed, keylabel, kerr, sizeof(kerr));
    if (kerr[0]) {
        mk_err(err, errsz, "%s: %s", label, kerr);
        return -1;
    }
    const CfPkgTomlValue *v;
    if ((v = cfpkg_toml_table_get(table, "cfabric_arch")) != NULL) {
        char *s = NULL;
        if (mk_value_string(v, "cfabric_arch", &s, err, errsz) != 0) return -1;
        arch->cfabric_arch = s;
    } else {
        arch->cfabric_arch = mk_dup_len(name, name_len);
        if (!arch->cfabric_arch) {
            mk_err(err, errsz, "out of memory");
            return -1;
        }
    }
    if ((v = cfpkg_toml_table_get(table, "define")) != NULL) {
        if (mk_value_string(v, "define", &arch->define, err, errsz) != 0) return -1;
    } else {
        char ident[128];
        mk_upper_ident(arch->name, ident, sizeof(ident));
        arch->define = mk_strdup(ident);
        if (!arch->define) {
            mk_err(err, errsz, "out of memory");
            return -1;
        }
    }
    v = cfpkg_toml_table_get(table, "qemu");
    if (!v) {
        mk_err(err, errsz, "%s.qemu is required", label);
        return -1;
    }
    char qlabel[300];
    snprintf(qlabel, sizeof(qlabel), "%.*s.qemu", (int)name_len, name);
    if (mk_value_string_array(v, qlabel, &arch->qemu, err, errsz) != 0) return -1;
    if (arch->qemu.count == 0) {
        mk_err(err, errsz, "%s.qemu must not be empty", label);
        return -1;
    }
    if ((v = cfpkg_toml_table_get(table, "timeout")) != NULL) {
        if (v->kind != CFPKG_TOML_INTEGER || v->as.integer < 1 || v->as.integer > 3600) {
            mk_err(err, errsz, "%s.timeout must be an integer in 1..3600", label);
            return -1;
        }
        arch->timeout = (int)v->as.integer;
    }
    if ((v = cfpkg_toml_table_get(table, "expect")) != NULL) {
        char elabel[300];
        snprintf(elabel, sizeof(elabel), "%.*s.expect", (int)name_len, name);
        if (mk_value_string_array(v, elabel, &arch->expect, err, errsz) != 0) return -1;
    }
    return 0;
}

static int mk_load_config(const char *srcdir, MkConfig *cfg,
                          char *err, size_t errsz) {
    memset(cfg, 0, sizeof(*cfg));
    cfg->srcdir = mk_strdup(srcdir);
    cfg->manifest_path = mk_join2(srcdir, MK_MANIFEST);
    if (!cfg->srcdir || !cfg->manifest_path) {
        mk_err(err, errsz, "out of memory");
        goto fail;
    }
    cfg->manifest_text = NULL;
    if (cfpkg_read_file(cfg->manifest_path, &cfg->manifest_text, &cfg->manifest_len,
                        err, errsz) != 0) {
        return -1;
    }
    CfPkgTomlValue *root = NULL;
    CfPkgTomlError perr;
    memset(&perr, 0, sizeof(perr));
    if (cfpkg_toml_parse(cfg->manifest_text, cfg->manifest_len, &root, &perr) != 0) {
        mk_err(err, errsz, "%s:%d:%d: %s", cfg->manifest_path, perr.line,
               perr.column, perr.message);
        return -1;
    }
    if (root->kind != CFPKG_TOML_TABLE) {
        mk_err(err, errsz, "%s: manifest root must be a table", cfg->manifest_path);
        cfpkg_toml_free(root);
        goto fail;
    }
    static const char *const root_keys[] = { "build", "archs", NULL };
    mk_check_keys(root, root_keys, "manifest", err, errsz);
    if (err[0]) {
        cfpkg_toml_free(root);
        goto fail;
    }
    const CfPkgTomlValue *build = cfpkg_toml_table_get(root, "build");
    const CfPkgTomlValue *archs = cfpkg_toml_table_get(root, "archs");
    if (!build || build->kind != CFPKG_TOML_TABLE) {
        mk_err(err, errsz, "%s: missing [build] table", cfg->manifest_path);
        cfpkg_toml_free(root);
        goto fail;
    }
    if (!archs || archs->kind != CFPKG_TOML_TABLE || archs->as.table.count == 0) {
        mk_err(err, errsz, "%s: missing or empty [archs] table", cfg->manifest_path);
        cfpkg_toml_free(root);
        goto fail;
    }
    static const char *const build_keys[] = {
        "sources", "include_dirs", "flags", "release_flags", "image", NULL
    };
    mk_check_keys(build, build_keys, "build", err, errsz);
    if (err[0]) {
        cfpkg_toml_free(root);
        goto fail;
    }
    const CfPkgTomlValue *v;
    v = cfpkg_toml_table_get(build, "sources");
    if (!v) {
        mk_err(err, errsz, "%s: [build].sources is required", cfg->manifest_path);
        cfpkg_toml_free(root);
        goto fail;
    }
    if (mk_value_string_array(v, "build.sources", &cfg->sources, err, errsz) != 0) {
        cfpkg_toml_free(root);
        goto fail;
    }
    if (cfg->sources.count == 0) {
        mk_err(err, errsz, "%s: [build].sources must not be empty", cfg->manifest_path);
        cfpkg_toml_free(root);
        goto fail;
    }
    if ((v = cfpkg_toml_table_get(build, "include_dirs")) != NULL) {
        if (mk_value_string_array(v, "build.include_dirs", &cfg->include_dirs,
                                  err, errsz) != 0) {
            cfpkg_toml_free(root);
            goto fail;
        }
    }
    if ((v = cfpkg_toml_table_get(build, "flags")) != NULL) {
        if (mk_value_string_array(v, "build.flags", &cfg->flags, err, errsz) != 0) {
            cfpkg_toml_free(root);
            goto fail;
        }
    }
    if ((v = cfpkg_toml_table_get(build, "release_flags")) != NULL) {
        if (mk_value_string_array(v, "build.release_flags", &cfg->release_flags,
                                  err, errsz) != 0) {
            cfpkg_toml_free(root);
            goto fail;
        }
    }
    if ((v = cfpkg_toml_table_get(build, "image")) != NULL) {
        if (mk_value_string(v, "build.image", &cfg->image, err, errsz) != 0) {
            cfpkg_toml_free(root);
            goto fail;
        }
    } else {
        cfg->image = mk_strdup("microkernel.elf");
        if (!cfg->image) {
            mk_err(err, errsz, "out of memory");
            cfpkg_toml_free(root);
            goto fail;
        }
    }
    cfg->archs = (MkArch *)calloc(archs->as.table.count, sizeof(*cfg->archs));
    if (!cfg->archs) {
        mk_err(err, errsz, "out of memory");
        cfpkg_toml_free(root);
        goto fail;
    }
    for (size_t i = 0; i < archs->as.table.count; i++) {
        CfPkgTomlEntry *e = &archs->as.table.entries[i];
        if (mk_parse_arch(cfg->manifest_path, e->key, e->key_len, e->value,
                          &cfg->archs[cfg->narchs], err, errsz) != 0) {
            cfpkg_toml_free(root);
            cfg->narchs++;
            goto fail;
        }
        cfg->narchs++;
    }
    cfpkg_toml_free(root);
    return 0;
fail:
    mk_config_free(cfg);
    return -1;
}

/* ------------------------------------------------------------------ */
/* input collection and fingerprints                                   */

static int mk_collect_dir(MkList *out, const char *root, char *err, size_t errsz) {
    DIR *dir = opendir(root);
    if (!dir) {
        mk_err(err, errsz, "cannot open directory '%s': %s", root, strerror(errno));
        return -1;
    }
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        if (strcmp(entry->d_name, ".") == 0 || strcmp(entry->d_name, "..") == 0) continue;
        char *child = mk_join2(root, entry->d_name);
        if (!child) {
            closedir(dir);
            mk_err(err, errsz, "out of memory");
            return -1;
        }
        struct stat st;
        if (stat(child, &st) != 0) {
            mk_err(err, errsz, "cannot stat '%s': %s", child, strerror(errno));
            free(child);
            closedir(dir);
            return -1;
        }
        if (S_ISDIR(st.st_mode)) {
            int rc = mk_collect_dir(out, child, err, errsz);
            free(child);
            if (rc != 0) {
                closedir(dir);
                return -1;
            }
        } else if (S_ISREG(st.st_mode)) {
            if (mk_list_push(out, child) != 0) {
                free(child);
                closedir(dir);
                mk_err(err, errsz, "out of memory");
                return -1;
            }
            free(child);
        } else {
            free(child);
        }
    }
    closedir(dir);
    return 0;
}

static int mk_collect_inputs(MkConfig *cfg, char *err, size_t errsz) {
    for (size_t i = 0; i < cfg->sources.count; i++) {
        char *path = mk_join2(cfg->srcdir, cfg->sources.items[i]);
        if (!path || mk_list_push(&cfg->input_files, path) != 0) {
            free(path);
            mk_err(err, errsz, "out of memory");
            return -1;
        }
        free(path);
    }
    for (size_t i = 0; i < cfg->include_dirs.count; i++) {
        char *dir = mk_join2(cfg->srcdir, cfg->include_dirs.items[i]);
        if (!dir) {
            mk_err(err, errsz, "out of memory");
            return -1;
        }
        int rc = mk_collect_dir(&cfg->input_files, dir, err, errsz);
        free(dir);
        if (rc != 0) return -1;
    }
    mk_list_sort_unique(&cfg->input_files);
    return 0;
}

static int mk_hash_file(CfPkgSha256 *sha, const char *path, char *err, size_t errsz) {
    char *data = NULL;
    size_t len = 0;
    if (cfpkg_read_file(path, &data, &len, err, errsz) != 0) return -1;
    cfpkg_sha256_update(sha, path, strlen(path));
    cfpkg_sha256_update(sha, "\0", 1);
    uint64_t l = (uint64_t)len;
    unsigned char le[8];
    for (int i = 0; i < 8; i++) le[i] = (unsigned char)(l >> (8 * i));
    cfpkg_sha256_update(sha, le, sizeof(le));
    cfpkg_sha256_update(sha, data, len);
    free(data);
    return 0;
}

static int mk_fingerprint(const MkConfig *cfg, const MkArch *arch, int release,
                          const char *version, char out_hex[65],
                          char *err, size_t errsz) {
    CfPkgSha256 sha;
    cfpkg_sha256_init(&sha);
    cfpkg_sha256_update(&sha, "microkernel-fp-v1", 18);
    cfpkg_sha256_update(&sha, version, strlen(version));
    cfpkg_sha256_update(&sha, "\0", 1);
    cfpkg_sha256_update(&sha, cfg->manifest_text, cfg->manifest_len);
    cfpkg_sha256_update(&sha, arch->name, strlen(arch->name));
    cfpkg_sha256_update(&sha, arch->cfabric_arch, strlen(arch->cfabric_arch));
    cfpkg_sha256_update(&sha, arch->define, strlen(arch->define));
    const char *profile = release ? "release" : "dev";
    cfpkg_sha256_update(&sha, profile, strlen(profile));
    cfpkg_sha256_update(&sha, "\0", 1);
    for (size_t i = 0; i < cfg->flags.count; i++)
        cfpkg_sha256_update(&sha, cfg->flags.items[i], strlen(cfg->flags.items[i]));
    if (release) {
        for (size_t i = 0; i < cfg->release_flags.count; i++)
            cfpkg_sha256_update(&sha, cfg->release_flags.items[i],
                                strlen(cfg->release_flags.items[i]));
    }
    for (size_t i = 0; i < cfg->input_files.count; i++) {
        if (mk_hash_file(&sha, cfg->input_files.items[i], err, errsz) != 0) return -1;
    }
    unsigned char digest[32];
    cfpkg_sha256_final(&sha, digest);
    cfpkg_sha256_hex(digest, out_hex);
    return 0;
}

/* ------------------------------------------------------------------ */
/* options                                                             */

typedef struct {
    const char *subcommand;
    const char *srcdir;
    const char *cfabric_override;
    MkList arch_names;
    int release;
    int dry_run;
    int jobs;
    int timeout_override;
    int require_all;
    int help;
} MkOpts;

static void mk_opts_free(MkOpts *o) {
    mk_list_free(&o->arch_names);
}

static void mk_usage(FILE *out) {
    fputs("Usage: cfpkg kernel microkernel <command> [options]\n"
          "  list  [srcdir]\n"
          "  build [--arch=NAME ...|--all] [--release] [--dry-run] [-jN] [--cfabric PATH] [srcdir]\n"
          "  test  [--arch=NAME ...|--all] [--release] [--dry-run] [-jN] [--timeout=S] [--require-all] [--cfabric PATH] [srcdir]\n"
          "  run   <arch> [--release] [--cfabric PATH] [srcdir]\n"
          "Default srcdir: " MK_DEFAULT_SRCDIR "\n",
          out);
}

static int mk_take_value(int argc, char **argv, int *i, const char *arg,
                         const char *name, const char **out) {
    size_t n = strlen(name);
    if (!strncmp(arg, name, n) && arg[n] == '=') {
        *out = arg + n + 1;
        return 1;
    }
    if (!strcmp(arg, name)) {
        if (*i + 1 >= argc) return -1;
        *out = argv[++(*i)];
        return 1;
    }
    return 0;
}

static int mk_parse_opts(int argc, char **argv, int first, MkOpts *opts,
                         char *err, size_t errsz) {
    memset(opts, 0, sizeof(*opts));
    opts->jobs = 1;
    if (first >= argc) {
        mk_err(err, errsz, "missing microkernel subcommand");
        return -1;
    }
    opts->subcommand = argv[first];
    if (!strcmp(opts->subcommand, "help") || !strcmp(opts->subcommand, "-h") ||
        !strcmp(opts->subcommand, "--help")) {
        opts->help = 1;
        return 0;
    }
    if (strcmp(opts->subcommand, "build") != 0 &&
        strcmp(opts->subcommand, "test") != 0 &&
        strcmp(opts->subcommand, "run") != 0 &&
        strcmp(opts->subcommand, "list") != 0) {
        mk_err(err, errsz, "unknown microkernel command '%s'", opts->subcommand);
        return -1;
    }
    const char *positional[2] = { NULL, NULL };
    int npos = 0;
    for (int i = first + 1; i < argc; i++) {
        const char *a = argv[i];
        const char *val = NULL;
        int r;
        if (!strcmp(a, "-h") || !strcmp(a, "--help")) {
            opts->help = 1;
            return 0;
        }
        if (!strcmp(a, "--all")) continue;
        if (!strcmp(a, "--release")) { opts->release = 1; continue; }
        if (!strcmp(a, "--dry-run")) { opts->dry_run = 1; continue; }
        if (!strcmp(a, "--require-all")) { opts->require_all = 1; continue; }
        if (!strncmp(a, "-j", 2) && a[2]) {
            int n = atoi(a + 2);
            if (n < 1) { mk_err(err, errsz, "invalid -j value '%s'", a); return -1; }
            opts->jobs = n;
            continue;
        }
        if (!strcmp(a, "-j")) {
            if (i + 1 >= argc) { mk_err(err, errsz, "-j requires a value"); return -1; }
            int n = atoi(argv[++i]);
            if (n < 1) { mk_err(err, errsz, "invalid -j value"); return -1; }
            opts->jobs = n;
            continue;
        }
        if ((r = mk_take_value(argc, argv, &i, a, "--arch", &val)) != 0) {
            if (r < 0) { mk_err(err, errsz, "--arch requires a value"); return -1; }
            if (mk_list_push(&opts->arch_names, val) != 0) {
                mk_err(err, errsz, "out of memory");
                return -1;
            }
            continue;
        }
        if ((r = mk_take_value(argc, argv, &i, a, "--timeout", &val)) != 0) {
            if (r < 0) { mk_err(err, errsz, "--timeout requires a value"); return -1; }
            int n = atoi(val);
            if (n < 1) { mk_err(err, errsz, "invalid --timeout value '%s'", val); return -1; }
            opts->timeout_override = n;
            continue;
        }
        if ((r = mk_take_value(argc, argv, &i, a, "--cfabric", &val)) != 0) {
            if (r < 0) { mk_err(err, errsz, "--cfabric requires a value"); return -1; }
            opts->cfabric_override = val;
            continue;
        }
        if (a[0] == '-' && a[1] != '\0') {
            mk_err(err, errsz, "unknown option '%s'", a);
            return -1;
        }
        if (npos >= 2) {
            mk_err(err, errsz, "too many positional arguments");
            return -1;
        }
        positional[npos++] = a;
    }
    int used_pos = 0;
    if (!strcmp(opts->subcommand, "run")) {
        if (opts->arch_names.count == 0) {
            if (npos < 1) {
                mk_err(err, errsz, "run requires an architecture name");
                return -1;
            }
            if (mk_list_push(&opts->arch_names, positional[0]) != 0) {
                mk_err(err, errsz, "out of memory");
                return -1;
            }
            used_pos = 1;
        } else if (opts->arch_names.count > 1) {
            mk_err(err, errsz, "run takes exactly one architecture");
            return -1;
        }
    }
    if (!strcmp(opts->subcommand, "list")) {
        opts->srcdir = npos > 0 ? positional[0] : MK_DEFAULT_SRCDIR;
        return 0;
    }
    opts->srcdir = npos > used_pos ? positional[used_pos] : MK_DEFAULT_SRCDIR;
    return 0;
}

/* ------------------------------------------------------------------ */
/* build                                                               */

static char **mk_compile_argv(const char *cfabric_path, const MkConfig *cfg,
                              const MkArch *arch, const MkOpts *opts,
                              const char *image_path, size_t *out_argc) {
    size_t cap = 16 + cfg->include_dirs.count + cfg->flags.count +
                 cfg->release_flags.count + cfg->sources.count;
    char **argv = (char **)calloc(cap, sizeof(*argv));
    if (!argv) return NULL;
    size_t n = 0;
    argv[n++] = mk_strdup(cfabric_path);
    argv[n++] = mk_strdup("--bare-metal");
    argv[n++] = mk_concat("--arch=", arch->cfabric_arch);
    argv[n++] = mk_concat("-D", arch->define);
    for (size_t i = 0; i < cfg->include_dirs.count; i++) {
        char *dir = mk_join2(cfg->srcdir, cfg->include_dirs.items[i]);
        argv[n++] = dir ? mk_concat("-I", dir) : NULL;
        free(dir);
    }
    for (size_t i = 0; i < cfg->flags.count; i++) argv[n++] = mk_strdup(cfg->flags.items[i]);
    if (opts->release) {
        for (size_t i = 0; i < cfg->release_flags.count; i++)
            argv[n++] = mk_strdup(cfg->release_flags.items[i]);
    }
    argv[n++] = mk_strdup("-o");
    argv[n++] = mk_strdup(image_path);
    for (size_t i = 0; i < cfg->sources.count; i++) {
        char *src = mk_join2(cfg->srcdir, cfg->sources.items[i]);
        argv[n++] = src;
    }
    for (size_t i = 0; i < n; i++) {
        if (!argv[i]) {
            for (size_t j = 0; j < n; j++) free(argv[j]);
            free(argv);
            return NULL;
        }
    }
    argv[n] = NULL;
    if (out_argc) *out_argc = n;
    return argv;
}

static void mk_free_argv(char **argv) {
    if (!argv) return;
    for (size_t i = 0; argv[i]; i++) free(argv[i]);
    free(argv);
}

static void mk_print_argv(const char *prefix, char *const argv[]) {
    fputs(prefix, stderr);
    for (size_t i = 0; argv[i]; i++) {
        fputc(' ', stderr);
        const char *a = argv[i];
        int needs_quote = 0;
        for (const char *s = a; *s; s++) {
            if (*s == ' ' || *s == '\t' || *s == '\'') { needs_quote = 1; break; }
        }
        if (!needs_quote) {
            fputs(a, stderr);
        } else {
            fputc('\'', stderr);
            for (const char *s = a; *s; s++) {
                if (*s == '\'') fputs("'\\''", stderr);
                else fputc(*s, stderr);
            }
            fputc('\'', stderr);
        }
    }
    fputc('\n', stderr);
}

static int mk_cfabric_version(const char *cfabric_path, char **out,
                              char *err, size_t errsz) {
    char *argv[3];
    argv[0] = (char *)cfabric_path;
    argv[1] = (char *)"--version";
    argv[2] = NULL;
    char *out_text = NULL;
    size_t out_len = 0;
    int rc = cfpkg_run_capture(argv, &out_text, &out_len);
    if (rc != 0 || !out_text) {
        mk_err(err, errsz, "'%s --version' failed (status %d)", cfabric_path, rc);
        free(out_text);
        return -1;
    }
    char *trimmed = mk_strdup(out_text);
    free(out_text);
    if (!trimmed) {
        mk_err(err, errsz, "out of memory");
        return -1;
    }
    size_t n = strlen(trimmed);
    while (n > 0 && (trimmed[n - 1] == '\n' || trimmed[n - 1] == '\r')) trimmed[--n] = '\0';
    if (!trimmed[0]) {
        mk_err(err, errsz, "'%s --version' produced no output", cfabric_path);
        free(trimmed);
        return -1;
    }
    /* Include the compiler binary's own hash so a rebuilt cfabric invalidates
     * cached kernel images even when --version text is unchanged. */
    char *bin = NULL;
    size_t bin_len = 0;
    if (cfpkg_read_file(cfabric_path, &bin, &bin_len, err, errsz) != 0) {
        free(trimmed);
        return -1;
    }
    CfPkgSha256 sha;
    cfpkg_sha256_init(&sha);
    cfpkg_sha256_update(&sha, bin, bin_len);
    free(bin);
    unsigned char digest[32];
    char hex[65];
    cfpkg_sha256_final(&sha, digest);
    cfpkg_sha256_hex(digest, hex);
    char *combined = (char *)malloc(n + 1u + 64u + 1u);
    if (!combined) {
        free(trimmed);
        mk_err(err, errsz, "out of memory");
        return -1;
    }
    memcpy(combined, trimmed, n);
    combined[n] = ':';
    memcpy(combined + n + 1u, hex, 64u);
    combined[n + 65u] = '\0';
    free(trimmed);
    *out = combined;
    return 0;
}

static char *mk_image_path(const MkConfig *cfg, const MkArch *arch, int release) {
    const char *profile = release ? "release" : "dev";
    char *dir = mk_join3(cfg->srcdir, "build", profile);
    if (!dir) return NULL;
    char *adir = mk_join2(dir, arch->name);
    free(dir);
    if (!adir) return NULL;
    char *image = mk_join2(adir, cfg->image);
    free(adir);
    return image;
}

static char *mk_out_dir(const MkConfig *cfg, const MkArch *arch, int release) {
    const char *profile = release ? "release" : "dev";
    char *dir = mk_join3(cfg->srcdir, "build", profile);
    if (!dir) return NULL;
    char *adir = mk_join2(dir, arch->name);
    free(dir);
    return adir;
}

static int mk_is_fresh(const char *stamp_path, const char *image_path,
                       const char *digest) {
    if (!cfpkg_is_regular_file(image_path)) return 0;
    char *data = NULL;
    size_t len = 0;
    char err[240];
    if (cfpkg_read_file(stamp_path, &data, &len, err, sizeof(err)) != 0) return 0;
    int fresh = (len >= 64 && !memcmp(data, digest, 64));
    free(data);
    return fresh;
}

typedef struct {
    MkConfig *cfg;
    const MkArch *arch;
    char *outdir;
    char *image_path;
    char *stamp_path;
    char *digest;
    char **argv;
    mk_pid_t pid;
    int running;
} MkBuildJob;

static void mk_build_job_free(MkBuildJob *job) {
    free(job->outdir);
    free(job->image_path);
    free(job->stamp_path);
    free(job->digest);
    mk_free_argv(job->argv);
}

static int mk_build_launch(MkBuildJob *job) {
    char err[240];
    if (cfpkg_mkdir_p(job->outdir, err, sizeof(err)) != 0) {
        fprintf(stderr, "cfpkg kernel microkernel: %s\n", err);
        return -1;
    }
#ifdef _WIN32
    int rc = cfpkg_run_process(job->argv);
    job->running = 0;
    job->pid = 0;
    if (rc != 0) {
        fprintf(stderr, "cfpkg kernel microkernel: [FAIL] %s (compiler exit %d)\n",
                job->arch->name, rc);
        return -1;
    }
    {
        char werr[240];
        if (cfpkg_write_file_atomic(job->stamp_path, job->digest, strlen(job->digest),
                                    werr, sizeof(werr)) != 0) {
            fprintf(stderr, "cfpkg kernel microkernel: %s\n", werr);
            return -1;
        }
    }
    return 0;
#else
    mk_pid_t pid = fork();
    if (pid < 0) {
        fprintf(stderr, "cfpkg kernel microkernel: fork failed: %s\n", strerror(errno));
        return -1;
    }
    if (pid == 0) {
        execvp(job->argv[0], job->argv);
        fprintf(stderr, "cfpkg kernel microkernel: cannot execute '%s': %s\n",
                job->argv[0], strerror(errno));
        _exit(127);
    }
    job->pid = pid;
    job->running = 1;
    return 0;
#endif
}

static int mk_build_selected(MkConfig *cfg, MkArch **selected, size_t nsel,
                             const MkOpts *opts, const char *cfabric_path,
                             const char *version, char *err, size_t errsz) {
    MkBuildJob *jobs = (MkBuildJob *)calloc(nsel, sizeof(*jobs));
    if (!jobs) {
        mk_err(err, errsz, "out of memory");
        return -1;
    }
    size_t njobs = 0;
    int failed = 0;
    for (size_t i = 0; i < nsel; i++) {
        const MkArch *arch = selected[i];
        char digest[65];
        if (mk_fingerprint(cfg, arch, opts->release, version, digest, err, errsz) != 0) {
            failed = 1;
            continue;
        }
        MkBuildJob *job = &jobs[njobs];
        job->cfg = cfg;
        job->arch = arch;
        job->outdir = mk_out_dir(cfg, arch, opts->release);
        job->image_path = mk_image_path(cfg, arch, opts->release);
        job->stamp_path = job->image_path ? mk_concat(job->image_path, ".stamp") : NULL;
        job->digest = mk_strdup(digest);
        if (!job->outdir || !job->image_path || !job->stamp_path || !job->digest) {
            mk_err(err, errsz, "out of memory");
            mk_build_job_free(job);
            failed = 1;
            continue;
        }
        job->argv = mk_compile_argv(cfabric_path, cfg, arch, opts,
                                    job->image_path, NULL);
        if (!job->argv) {
            mk_err(err, errsz, "out of memory");
            mk_build_job_free(job);
            failed = 1;
            continue;
        }
        if (!opts->dry_run && mk_is_fresh(job->stamp_path, job->image_path, digest)) {
            fprintf(stderr, "cfpkg kernel microkernel: [up-to-date] %s\n", arch->name);
            mk_build_job_free(job);
            continue;
        }
        njobs++;
    }
    if (opts->dry_run) {
        for (size_t i = 0; i < njobs; i++) {
            char prefix[64];
            snprintf(prefix, sizeof(prefix), "cfpkg kernel microkernel: [dry-run] %s:",
                     jobs[i].arch->name);
            mk_print_argv(prefix, jobs[i].argv);
        }
        for (size_t i = 0; i < njobs; i++) mk_build_job_free(&jobs[i]);
        free(jobs);
        return failed ? -1 : 0;
    }
#ifndef _WIN32
    size_t jobs_limit = opts->jobs > 0 ? (size_t)opts->jobs : 1;
    size_t next = 0, running = 0;
    while (next < njobs || running > 0) {
        while (next < njobs && running < jobs_limit) {
            MkBuildJob *job = &jobs[next++];
            fprintf(stderr, "cfpkg kernel microkernel: [build] %s\n", job->arch->name);
            if (mk_build_launch(job) != 0) {
                failed = 1;
                continue;
            }
            running++;
        }
        if (running == 0) break;
        int status = 0;
        mk_pid_t w = -1;
        for (;;) {
            w = waitpid(-1, &status, 0);
            if (w >= 0 || errno != EINTR) break;
        }
        if (w < 0) {
            fprintf(stderr, "cfpkg kernel microkernel: waitpid failed: %s\n",
                    strerror(errno));
            failed = 1;
            break;
        }
        for (size_t i = 0; i < njobs; i++) {
            if (!jobs[i].running || jobs[i].pid != w) continue;
            jobs[i].running = 0;
            running--;
            int result = 0;
            if (WIFEXITED(status)) result = WEXITSTATUS(status);
            else if (WIFSIGNALED(status)) result = 128 + WTERMSIG(status);
            else result = 1;
            if (result != 0) {
                fprintf(stderr, "cfpkg kernel microkernel: [FAIL] %s (compiler exit %d)\n",
                        jobs[i].arch->name, result);
                failed = 1;
            } else {
                char werr[240];
                if (cfpkg_write_file_atomic(jobs[i].stamp_path, jobs[i].digest,
                                            strlen(jobs[i].digest), werr, sizeof(werr)) != 0) {
                    fprintf(stderr, "cfpkg kernel microkernel: %s\n", werr);
                    failed = 1;
                }
            }
            break;
        }
    }
#else
    for (size_t i = 0; i < njobs; i++) {
        MkBuildJob *job = &jobs[i];
        fprintf(stderr, "cfpkg kernel microkernel: [build] %s\n", job->arch->name);
        if (mk_build_launch(job) != 0) failed = 1;
    }
#endif
    for (size_t i = 0; i < njobs; i++) mk_build_job_free(&jobs[i]);
    free(jobs);
    return failed ? -1 : 0;
}

/* ------------------------------------------------------------------ */
/* QEMU execution                                                      */

static int mk_program_available(const char *prog) {
    if (strchr(prog, '/') || strchr(prog, '\\')) return access(prog, X_OK) == 0;
    const char *path = getenv("PATH");
    if (!path) return 0;
    const char *p = path;
    while (*p) {
        const char *end = strchr(p, ':');
#ifdef _WIN32
        const char *semi = strchr(p, ';');
        if (!end || (semi && semi < end)) end = semi;
#endif
        size_t len = end ? (size_t)(end - p) : strlen(p);
        if (len > 0) {
            char *dir = mk_dup_len(p, len);
            if (!dir) return 0;
            char *cand = mk_join2(dir, prog);
            free(dir);
            if (cand) {
                int ok = access(cand, X_OK) == 0;
#ifdef _WIN32
                if (!ok) {
                    char *exe = mk_concat(cand, ".exe");
                    if (exe) {
                        ok = access(exe, 0) == 0;
                        free(exe);
                    }
                }
#endif
                free(cand);
                if (ok) return 1;
            }
        }
        if (!end) break;
        p = end + 1;
    }
    return 0;
}

static char *mk_replace_token(const char *arg, const char *token, const char *value) {
    size_t tlen = strlen(token), vlen = strlen(value);
    const char *at = strstr(arg, token);
    if (!at) return mk_strdup(arg);
    size_t prefix = (size_t)(at - arg);
    size_t rest = strlen(at + tlen);
    char *out = (char *)malloc(prefix + vlen + rest + 1);
    if (!out) return NULL;
    memcpy(out, arg, prefix);
    memcpy(out + prefix, value, vlen);
    memcpy(out + prefix + vlen, at + tlen, rest + 1);
    return out;
}

static char **mk_qemu_argv(const MkArch *arch, const char *image_path) {
    char **argv = (char **)calloc(arch->qemu.count + 1, sizeof(*argv));
    if (!argv) return NULL;
    for (size_t i = 0; i < arch->qemu.count; i++) {
        argv[i] = mk_replace_token(arch->qemu.items[i], "{image}", image_path);
        if (!argv[i]) {
            mk_free_argv(argv);
            return NULL;
        }
    }
    argv[arch->qemu.count] = NULL;
    return argv;
}

/* Captures stdout+stderr of argv into *out. Returns exit status (128+sig on
 * signal), -1 on spawn failure; sets *timed_out when the timeout fired. */
static int mk_capture_timeout(char *const argv[], int timeout_sec,
                              char **out, size_t *out_len, int *timed_out) {
    *out = NULL;
    *out_len = 0;
    *timed_out = 0;
#ifdef _WIN32
    (void)timeout_sec;
    int rc = cfpkg_run_capture(argv, out, out_len);
    return rc;
#else
    int fds[2];
    if (pipe(fds) != 0) return -1;
    mk_pid_t pid = fork();
    if (pid < 0) {
        close(fds[0]);
        close(fds[1]);
        return -1;
    }
    if (pid == 0) {
        close(fds[0]);
        if (dup2(fds[1], STDOUT_FILENO) < 0) _exit(127);
        if (dup2(fds[1], STDERR_FILENO) < 0) _exit(127);
        if (fds[1] > STDERR_FILENO) close(fds[1]);
        execvp(argv[0], argv);
        fprintf(stderr, "cfpkg kernel microkernel: cannot execute '%s': %s\n",
                argv[0], strerror(errno));
        _exit(127);
    }
    close(fds[1]);
    size_t cap = 1024, used = 0;
    char *buf = (char *)malloc(cap);
    if (!buf) {
        close(fds[0]);
        kill(pid, SIGKILL);
        int st;
        while (waitpid(pid, &st, 0) < 0 && errno == EINTR) { }
        return -1;
    }
    time_t deadline = time(NULL) + (timeout_sec > 0 ? timeout_sec : 0);
    int killed = 0;
    for (;;) {
        int remain = -1;
        if (timeout_sec > 0) {
            time_t now = time(NULL);
            if (now >= deadline) { remain = 0; }
            else remain = (int)(deadline - now) * 1000;
        }
        if (remain == 0) {
            *timed_out = 1;
            killed = 1;
            kill(pid, SIGKILL);
            break;
        }
        struct pollfd pfd;
        pfd.fd = fds[0];
        pfd.events = POLLIN;
        pfd.revents = 0;
        int pr = poll(&pfd, 1, remain);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr == 0) {
            *timed_out = 1;
            killed = 1;
            kill(pid, SIGKILL);
            break;
        }
        if (used + 512 + 1 > cap) {
            size_t next = cap * 2;
            char *grown = (char *)realloc(buf, next);
            if (!grown) break;
            buf = grown;
            cap = next;
        }
        ssize_t n = read(fds[0], buf + used, cap - used - 1);
        if (n > 0) {
            used += (size_t)n;
        } else if (n == 0) {
            break;
        } else if (errno != EINTR) {
            break;
        }
    }
    close(fds[0]);
    int status = 0;
    for (;;) {
        mk_pid_t w = waitpid(pid, &status, 0);
        if (w == pid) break;
        if (w < 0 && errno == EINTR) continue;
        break;
    }
    buf[used] = '\0';
    *out = buf;
    *out_len = used;
    if (killed) return 128 + SIGKILL;
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    if (WIFSIGNALED(status)) return 128 + WTERMSIG(status);
    return 1;
#endif
}

static size_t mk_count_substr(const char *haystack, const char *needle) {
    size_t n = 0, len = strlen(needle);
    const char *p = haystack;
    while ((p = strstr(p, needle)) != NULL) {
        n++;
        p += len;
    }
    return n;
}

static void mk_print_transcript(const char *out) {
    const char *p = out;
    while (*p) {
        const char *nl = strchr(p, '\n');
        size_t len = nl ? (size_t)(nl - p) : strlen(p);
        fprintf(stderr, "    | %.*s\n", (int)len, p);
        if (!nl) break;
        p = nl + 1;
    }
}

static int mk_test_one(const MkConfig *cfg, const MkArch *arch, const MkOpts *opts,
                       const char *cfabric_path, const char *version) {
    (void)cfabric_path;
    (void)version;
    const char *prog = arch->qemu.items[0];
    if (!mk_program_available(prog)) {
        if (opts->require_all) {
            fprintf(stderr, "cfpkg kernel microkernel: [FAIL] %s: '%s' not found\n",
                    arch->name, prog);
            return 1;
        }
        fprintf(stderr, "cfpkg kernel microkernel: [SKIP] %s: '%s' not found\n",
                arch->name, prog);
        return 2;
    }
    char *image_path = mk_image_path(cfg, arch, opts->release);
    if (!image_path) {
        fprintf(stderr, "cfpkg kernel microkernel: out of memory\n");
        return 1;
    }
    char **qargv = mk_qemu_argv(arch, image_path);
    free(image_path);
    if (!qargv) {
        fprintf(stderr, "cfpkg kernel microkernel: out of memory\n");
        return 1;
    }
    if (opts->dry_run) {
        char prefix[64];
        snprintf(prefix, sizeof(prefix), "cfpkg kernel microkernel: [dry-run] %s qemu:",
                 arch->name);
        mk_print_argv(prefix, qargv);
        mk_free_argv(qargv);
        return 0;
    }
    int timeout = opts->timeout_override > 0 ? opts->timeout_override : arch->timeout;
    char *out = NULL;
    size_t out_len = 0;
    int timed_out = 0;
    int rc = mk_capture_timeout(qargv, timeout, &out, &out_len, &timed_out);
    mk_free_argv(qargv);
    if (rc < 0 || !out) {
        fprintf(stderr, "cfpkg kernel microkernel: [FAIL] %s: could not run QEMU\n",
                arch->name);
        free(out);
        return 1;
    }
    int ok = 1;
    const char *why = NULL;
    if (timed_out) { ok = 0; why = "timed out"; }
    else if (rc != 0) { ok = 0; why = "QEMU exited non-zero"; }
    else if (strstr(out, "KTEST FAIL") || strstr(out, "MICROKERNEL FAIL")) {
        ok = 0;
        why = "kernel reported a failed check";
    }
    for (size_t i = 0; ok && i < arch->expect.count; i++) {
        if (!strstr(out, arch->expect.items[i])) {
            ok = 0;
            why = "missing expected transcript line";
        }
    }
    if (ok) {
        size_t checks = mk_count_substr(out, "KTEST PASS ");
        fprintf(stderr, "cfpkg kernel microkernel: [PASS] %s: %zu checks\n",
                arch->name, checks);
    } else {
        fprintf(stderr, "cfpkg kernel microkernel: [FAIL] %s: %s (qemu exit %d)\n",
                arch->name, why ? why : "unknown", rc);
        if (out_len) mk_print_transcript(out);
        if (ok == 0 && arch->expect.count) {
            for (size_t i = 0; i < arch->expect.count; i++) {
                if (!strstr(out, arch->expect.items[i]))
                    fprintf(stderr, "    | missing expect: %s\n", arch->expect.items[i]);
            }
        }
    }
    free(out);
    return ok ? 0 : 1;
}

/* ------------------------------------------------------------------ */
/* command entry                                                       */

static MkArch **mk_select_arches(MkConfig *cfg, const MkOpts *opts,
                                       size_t *out_n, char *err, size_t errsz) {
    if (opts->arch_names.count == 0) {
        MkArch **all = (MkArch **)calloc(cfg->narchs ? cfg->narchs : 1, sizeof(*all));
        if (!all) {
            mk_err(err, errsz, "out of memory");
            return NULL;
        }
        for (size_t i = 0; i < cfg->narchs; i++) all[i] = &cfg->archs[i];
        *out_n = cfg->narchs;
        return all;
    }
    MkArch **sel = (MkArch **)calloc(opts->arch_names.count, sizeof(*sel));
    if (!sel) {
        mk_err(err, errsz, "out of memory");
        return NULL;
    }
    size_t n = 0;
    for (size_t i = 0; i < opts->arch_names.count; i++) {
        const char *want = opts->arch_names.items[i];
        MkArch *found = NULL;
        for (size_t j = 0; j < cfg->narchs; j++) {
            if (!strcmp(cfg->archs[j].name, want)) { found = &cfg->archs[j]; break; }
        }
        if (!found) {
            mk_err(err, errsz, "unknown architecture '%s'", want);
            free(sel);
            return NULL;
        }
        int dup = 0;
        for (size_t k = 0; k < n; k++) if (sel[k] == found) dup = 1;
        if (!dup) sel[n++] = found;
    }
    *out_n = n;
    return sel;
}

static int mk_cmd_list(const MkOpts *opts, char *err, size_t errsz) {
    MkConfig cfg;
    if (mk_load_config(opts->srcdir, &cfg, err, errsz) != 0) return 1;
    printf("%-8s %-8s %-10s %-10s %s\n", "ARCH", "CFABRIC", "QEMU", "IMAGE", "DEFINE");
    for (size_t i = 0; i < cfg.narchs; i++) {
        MkArch *a = &cfg.archs[i];
        int qemu_ok = mk_program_available(a->qemu.items[0]);
        char *image = mk_image_path(&cfg, a, opts->release);
        int built = image && cfpkg_is_regular_file(image);
        printf("%-8s %-8s %-10s %-10s %s\n", a->name, a->cfabric_arch,
               qemu_ok ? "found" : "missing", built ? "built" : "missing", a->define);
        free(image);
    }
    mk_config_free(&cfg);
    return 0;
}

static int mk_cmd_build(const MkOpts *opts, char *err, size_t errsz) {
    MkConfig cfg;
    if (mk_load_config(opts->srcdir, &cfg, err, errsz) != 0) return 1;
    if (mk_collect_inputs(&cfg, err, errsz) != 0) {
        mk_config_free(&cfg);
        return 1;
    }
    size_t nsel = 0;
    MkArch **sel = mk_select_arches(&cfg, opts, &nsel, err, errsz);
    if (!sel) {
        mk_config_free(&cfg);
        return 1;
    }
    char *cfabric = cfpkg_find_cfabric(opts->cfabric_override, g_mk_argv0, err, errsz);
    if (!cfabric) {
        /* argv0 is not threaded here; retry with the process argv[0] via the
         * environment/PATH fallback already covered. */
        free(sel);
        mk_config_free(&cfg);
        return 1;
    }
    char *version = NULL;
    if (mk_cfabric_version(cfabric, &version, err, errsz) != 0) {
        free(cfabric);
        free(sel);
        mk_config_free(&cfg);
        return 1;
    }
    int rc = mk_build_selected(&cfg, sel, nsel, opts, cfabric, version, err, errsz);
    if (rc != 0 && err[0]) {
        fprintf(stderr, "cfpkg kernel microkernel: %s\n", err);
    }
    free(version);
    free(cfabric);
    free(sel);
    mk_config_free(&cfg);
    return rc == 0 ? 0 : 1;
}

static int mk_cmd_test(const MkOpts *opts, char *err, size_t errsz) {
    MkConfig cfg;
    if (mk_load_config(opts->srcdir, &cfg, err, errsz) != 0) return 1;
    if (mk_collect_inputs(&cfg, err, errsz) != 0) {
        mk_config_free(&cfg);
        return 1;
    }
    size_t nsel = 0;
    MkArch **sel = mk_select_arches(&cfg, opts, &nsel, err, errsz);
    if (!sel) {
        mk_config_free(&cfg);
        return 1;
    }
    char *cfabric = cfpkg_find_cfabric(opts->cfabric_override, g_mk_argv0, err, errsz);
    if (!cfabric) {
        free(sel);
        mk_config_free(&cfg);
        return 1;
    }
    char *version = NULL;
    if (mk_cfabric_version(cfabric, &version, err, errsz) != 0) {
        free(cfabric);
        free(sel);
        mk_config_free(&cfg);
        return 1;
    }
    if (mk_build_selected(&cfg, sel, nsel, opts, cfabric, version, err, errsz) != 0) {
        if (err[0]) fprintf(stderr, "cfpkg kernel microkernel: %s\n", err);
        free(version);
        free(cfabric);
        free(sel);
        mk_config_free(&cfg);
        return 1;
    }
    int failed = 0, passed = 0, skipped = 0;
    for (size_t i = 0; i < nsel; i++) {
        int r = mk_test_one(&cfg, sel[i], opts, cfabric, version);
        if (r == 0) passed++;
        else if (r == 2) skipped++;
        else failed++;
    }
    if (!opts->dry_run)
        fprintf(stderr, "cfpkg kernel microkernel: %d passed, %d failed, %d skipped\n",
                passed, failed, skipped);
    free(version);
    free(cfabric);
    free(sel);
    mk_config_free(&cfg);
    return failed ? 1 : 0;
}

static int mk_cmd_run(const MkOpts *opts, char *err, size_t errsz) {
    MkConfig cfg;
    if (mk_load_config(opts->srcdir, &cfg, err, errsz) != 0) return 1;
    if (mk_collect_inputs(&cfg, err, errsz) != 0) {
        mk_config_free(&cfg);
        return 1;
    }
    size_t nsel = 0;
    MkArch **sel = mk_select_arches(&cfg, opts, &nsel, err, errsz);
    if (!sel) {
        mk_config_free(&cfg);
        return 1;
    }
    if (nsel != 1) {
        fprintf(stderr, "cfpkg kernel microkernel: run requires exactly one architecture\n");
        free(sel);
        mk_config_free(&cfg);
        return 1;
    }
    char *cfabric = cfpkg_find_cfabric(opts->cfabric_override, g_mk_argv0, err, errsz);
    if (!cfabric) {
        free(sel);
        mk_config_free(&cfg);
        return 1;
    }
    char *version = NULL;
    if (mk_cfabric_version(cfabric, &version, err, errsz) != 0) {
        free(cfabric);
        free(sel);
        mk_config_free(&cfg);
        return 1;
    }
    int brc = mk_build_selected(&cfg, sel, 1, opts, cfabric, version, err, errsz);
    free(version);
    free(cfabric);
    if (brc != 0) {
        if (err[0]) fprintf(stderr, "cfpkg kernel microkernel: %s\n", err);
        free(sel);
        mk_config_free(&cfg);
        return 1;
    }
    char *image = mk_image_path(&cfg, sel[0], opts->release);
    char **qargv = image ? mk_qemu_argv(sel[0], image) : NULL;
    free(image);
    if (!qargv) {
        fprintf(stderr, "cfpkg kernel microkernel: out of memory\n");
        free(sel);
        mk_config_free(&cfg);
        return 1;
    }
    if (opts->dry_run) {
        char prefix[64];
        snprintf(prefix, sizeof(prefix), "cfpkg kernel microkernel: [dry-run] %s qemu:",
                 sel[0]->name);
        mk_print_argv(prefix, qargv);
        mk_free_argv(qargv);
        free(sel);
        mk_config_free(&cfg);
        return 0;
    }
    if (!mk_program_available(qargv[0])) {
        fprintf(stderr, "cfpkg kernel microkernel: '%s' not found\n", qargv[0]);
        mk_free_argv(qargv);
        free(sel);
        mk_config_free(&cfg);
        return 1;
    }
    int rc = cfpkg_run_process(qargv);
    mk_free_argv(qargv);
    free(sel);
    mk_config_free(&cfg);
    return rc == 0 ? 0 : 1;
}

int cfpkg_cmd_kernel_microkernel(int argc, char **argv) {
    g_mk_argv0 = argc > 0 ? argv[0] : NULL;
    MkOpts opts;
    char err[512] = {0};
    if (mk_parse_opts(argc, argv, 3, &opts, err, sizeof(err)) != 0) {
        fprintf(stderr, "cfpkg kernel microkernel: %s\n", err);
        mk_opts_free(&opts);
        return 2;
    }
    if (opts.help) {
        mk_usage(stdout);
        mk_opts_free(&opts);
        return 0;
    }
    int rc;
    if (!strcmp(opts.subcommand, "list")) rc = mk_cmd_list(&opts, err, sizeof(err));
    else if (!strcmp(opts.subcommand, "build")) rc = mk_cmd_build(&opts, err, sizeof(err));
    else if (!strcmp(opts.subcommand, "test")) rc = mk_cmd_test(&opts, err, sizeof(err));
    else rc = mk_cmd_run(&opts, err, sizeof(err));
    if (rc != 0 && err[0]) fprintf(stderr, "cfpkg kernel microkernel: %s\n", err);
    mk_opts_free(&opts);
    return rc;
}
