#define _DARWIN_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#include "native.h"
#include "commands.h"
#include "feature_query.h"
#include "manifest.h"
#include "graph.h"
#include "toml.h"
#include "util.h"
#include "sha256.h"
#include <ctype.h>
#include <errno.h>
#include <glob.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <process.h>
#define unlink _unlink
#define rmdir _rmdir
#define chdir _chdir
extern int _putenv_s(const char *, const char *);
#define setenv(name, value, overwrite) _putenv_s(name, value)
#define unsetenv(name) _putenv_s(name, "")

static char *win_mkdtemp(char *tmpl) {
    static unsigned int counter = 0;
    char *x = strstr(tmpl, "XXXXXX");
    if (!x) return NULL;
    for (int attempt = 0; attempt < 64; attempt++) {
        snprintf(x, 7, "%06u",
                 (unsigned int)((unsigned int)_getpid() * 2654435761u +
                                (unsigned int)rand() * 40503u + (++counter) * 99991u) %
                     1000000u);
        if (_mkdir(tmpl) == 0) return tmpl;
    }
    return NULL;
}
#define mkdtemp win_mkdtemp
#define fchmod(fd, mode) 0

static int win_mkstemp(char *tmpl) {
    static unsigned int counter = 0;
    char *x = strstr(tmpl, "XXXXXX");
    if (!x) return -1;
    for (int attempt = 0; attempt < 64; attempt++) {
        snprintf(x, 7, "%06u",
                 (unsigned int)((unsigned int)_getpid() * 2654435761u +
                                (unsigned int)rand() * 40503u + (++counter) * 99991u) %
                     1000000u);
        int fd = _open(tmpl, 0x201 | 0x8000, 0600); /* O_WRONLY|O_CREAT|O_EXCL|O_BINARY */
        if (fd >= 0) return fd;
    }
    return -1;
}
#define mkstemp win_mkstemp
extern long readlink(const char *, char *, unsigned long);

extern void GetSystemInfo(void *);
static long win_sysconf(int name) {
    char buf[64];
    unsigned long n;
    (void)name;
    memset(buf, 0, sizeof(buf));
    GetSystemInfo(buf);
    n = *(unsigned long *)(buf + 32); /* dwNumberOfProcessors offset */
    return n ? (long)n : 1;
}
#define _SC_NPROCESSORS_ONLN 1
#define sysconf win_sysconf
#else
#include <sys/utsname.h>
#include <unistd.h>
#endif

typedef CfPkgTomlValue Table;
#define get cfpkg_toml_table_get
#define each(i, list) for (size_t i = 0; i < (list).n; i++)
#define same(a, b) (!strcmp((a), (b)))

static Plan plan = {.jobs = 1};
static Table *root, *package, *build, *profile;
static char *out, *cc, *ar, *bin, *profile_name = "dev", *target = "host";
static int only_lib, check;
static char *suffix;

static void keys(Table *table, const char *allowed) {
    if (!table) return;
    if (table->kind != CFPKG_TOML_TABLE) die("expected a table at line %d", table->line);
    for (size_t i = 0; i < table->as.table.count; i++) {
        CfPkgTomlEntry e = table->as.table.entries[i];
        if (strlen(e.key) != e.key_len || strchr(e.key, ' ') ||
            !strstr(allowed, fmt(" %s ", e.key)))
            die("unknown key '%s' at line %d", e.key, e.line);
    }
}

static char *string(Table *v) {
    if (!v || v->kind != CFPKG_TOML_STRING || strlen(v->as.string.data) != v->as.string.length)
        die("expected a string at line %d", v ? v->line : 0);
    return v->as.string.data;
}

static char *value(Table *t, char *key, char *fallback) {
    return get(t, key) ? string(get(t, key)) : fallback;
}

static Words list(Table *t, char *key) {
    Table *v = get(t, key);
    Words w = {0};
    if (!v) return w;
    if (v->kind != CFPKG_TOML_ARRAY) die("%s must be an array", key);
    for (size_t i = 0; i < v->as.array.count; i++)
        push(&w, string(v->as.array.items[i]));
    return w;
}

static char *env(char *key, char *fallback) { return getenv(key) ? getenv(key) : fallback; }

static char *label(char *s) {
    if (!s || !*s || *s == '.' || *s == '-' ||
        strspn(s, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_.+") !=
            strlen(s))
        die("invalid target name '%s'", s ? s : "");
    return s;
}

static char *relative(char *s) {
    if (!*s || *s == '/' || *s == '-' || strstr(fmt("/%s/", s), "/../"))
        die("expected a package-relative path, got '%s'", s);
    return s;
}

static void expand(Words *paths, char *pattern) {
    relative(pattern);
    char *star = strstr(pattern, "**/");
    if (!star && !strpbrk(pattern, "*?[")) {
        if (!contains(*paths, pattern)) push(paths, pattern);
        return;
    }
    char *match = pattern;
    if (star) {
        char *base = fmt("%.*s", (int)(star - pattern), pattern);
        expand(paths, fmt("%s%s", base, star + 3));
        match = fmt("%s*", base);
    }
    glob_t files = {0};
    int rc = glob(match, 0, NULL, &files);
    if (rc && rc != GLOB_NOMATCH) die("cannot expand %s", pattern);
    for (size_t i = 0; i < files.gl_pathc; i++) {
        char *path = files.gl_pathv[i];
        struct stat st;
        if (star) {
            if (!lstat(path, &st) && S_ISDIR(st.st_mode)) expand(paths, fmt("%s/%s", path, star));
        } else if (cfpkg_is_regular_file(path) && !contains(*paths, path)) {
            push(paths, fmt("%s", path));
        }
    }
    globfree(&files);
}

static Words paths(Table *t, char *key) {
    Words patterns = list(t, key), result = {0};
    each (i, patterns)
        expand(&result, patterns.v[i]);
    return result;
}

/* Split compiler environment variables and pkg-config output without shell
 * expansion or command substitution. */
static void split(Words *args, char *text) {
    char *p = fmt("%s", text);
    while (*p) {
        if (isspace((unsigned char)*p)) {
            p++;
            continue;
        }
        char *start = p, *dst = p;
        int quote = 0;
        while (*p && (quote || !isspace((unsigned char)*p))) {
            if (quote && *p == quote) {
                quote = 0;
                p++;
                continue;
            }
            if (!quote && (*p == 39 || *p == '"')) {
                quote = *p++;
                continue;
            }
            if (*p == 92 && quote != 39 && p[1]) p++;
            *dst++ = *p++;
        }
        if (quote) die("unclosed quote in flags");
        if (*p) p++;
        *dst = 0;
        push(args, start);
    }
}

static void pkg_flags(Words *flags, Words packages, char *mode) {
    if (!packages.n) return;
    Words cmd = {0};
    push(&cmd, env("PKG_CONFIG", "pkg-config"));
    push(&cmd, mode);
    each (i, packages) {
        if (!*packages.v[i] || *packages.v[i] == '-') die("invalid pkg-config request");
        push(&cmd, packages.v[i]);
    }
    char *result = NULL;
    size_t length;
    if (cfpkg_run_capture(cmd.v, &result, &length)) die("pkg-config %s failed", mode);
    split(flags, result);
    free(result);
}

static void options(Table *t, Words *flags, Words *ld, Words *packages) {
    extend(flags, list(t, "flags"));
    Words inc = list(t, "includes"), defs = list(t, "defines"), libs = list(t, "libs");
    each (i, inc)
        push(flags, fmt("-I%s", inc.v[i]));
    each (i, defs)
        push(flags, fmt("-D%s", defs.v[i]));
    extend(ld, list(t, "ldflags"));
    each (i, libs)
        push(ld, fmt("-l%s", libs.v[i]));
    extend(packages, list(t, "pkg-config"));
}

static Words enabled, feature_flags, feature_ld, feature_packages;

static void require_feature(char *name) {
    if (!get(get(root, "features"), name)) die("unknown feature '%s'", name);
}

static Words resolve_native_features(Words requested, Words disabled, int defaults, int all) {
    Words enabled = {0};
    Table *features = get(root, "features");
    if (features && features->kind != CFPKG_TOML_TABLE) die("expected [features]");
    each (i, disabled) require_feature(disabled.v[i]);
    each (i, requested) {
        char *name = requested.v[i];
        require_feature(name);
        if (contains(disabled, name)) die("feature '%s' both enabled and disabled", name);
        push(&enabled, name);
    }
    if (!features) return enabled;
    size_t count = features->as.table.count;
    for (size_t i = 0; i < count; i++) {
        CfPkgTomlEntry e = features->as.table.entries[i];
        char *name = e.key;
        if (strlen(name) != e.key_len || !*name || *name == '-' ||
            strspn(name, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-") !=
                e.key_len)
            die("invalid feature name '%s'", name);
        Words members;
        if (e.value->kind == CFPKG_TOML_TABLE) {
            keys(e.value, " enables requires conflicts description category macro flags "
                          "ldflags libs includes defines pkg-config ");
            value(e.value, "description", NULL);
            value(e.value, "category", NULL);
            Words conflicts = list(e.value, "conflicts");
            each (j, conflicts) require_feature(conflicts.v[j]);
            free(conflicts.v);
            Words required = list(e.value, "requires");
            each (j, required) require_feature(required.v[j]);
            free(required.v);
            members = list(e.value, "enables");
        } else {
            members = list(features, name);
        }
        each (j, members) require_feature(members.v[j]);
        free(members.v);
        if ((all || (defaults && same(name, "default"))) &&
            !contains(disabled, name) && !contains(enabled, name))
            push(&enabled, name);
    }
    // The growing work list visits each feature once, including cycles.
    each (i, enabled) {
        Table *entry = get(features, enabled.v[i]);
        Words members = entry->kind == CFPKG_TOML_TABLE ? list(entry, "enables")
                                                        : list(features, enabled.v[i]);
        Words required = list(entry, "requires");
        each (j, required) {
            if (contains(disabled, required.v[j]))
                die("feature '%s' requires '%s'", enabled.v[i], required.v[j]);
            if (!contains(enabled, required.v[j])) push(&enabled, required.v[j]);
        }
        free(required.v);
        each (j, members) {
            char *name = members.v[j];
            if (!contains(disabled, name) && !contains(enabled, name)) push(&enabled, name);
        }
        free(members.v);
    }
    return enabled;
}

static char *feature_macro(char *name) {
    char *macro = fmt("CFPKG_FEATURE_%s", name);
    for (char *p = macro; *p; p++)
        *p = *p == '-' ? '_' : toupper((unsigned char)*p);
    return macro;
}

static void select_features(Words requested, Words disabled, int defaults, int all) {
    enabled = resolve_native_features(requested, disabled, defaults, all);
    Table *features = get(root, "features");
    if (!features) return;
    size_t count = features->as.table.count;
    // Keep compiler and linker argument order independent of CLI order.
    Words macros = {0};
    for (size_t i = 0; i < count; i++) {
        CfPkgTomlEntry e = features->as.table.entries[i];
        char *macro = feature_macro(e.key);
        if (contains(macros, macro)) die("ambiguous feature macro %s", macro);
        push(&macros, macro);
        int active = contains(enabled, e.key);
        char *toggle = value(e.value, "macro", NULL);
        if (toggle) {
            if (!*toggle || isdigit((unsigned char)*toggle) ||
                strspn(toggle, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_") !=
                    strlen(toggle))
                die("invalid feature macro '%s'", toggle);
            if (contains(macros, toggle)) die("ambiguous feature macro %s", toggle);
            push(&macros, toggle);
            push(&feature_flags, fmt("-D%s=%d", toggle, active));
        }
        if (!active) continue;
        Words conflicts = list(e.value, "conflicts");
        each (j, conflicts)
            if (contains(enabled, conflicts.v[j]))
                die("feature '%s' conflicts with '%s'", e.key, conflicts.v[j]);
        free(conflicts.v);
        push(&feature_flags, fmt("-D%s=1", macro));
        if (e.value->kind == CFPKG_TOML_TABLE)
            options(e.value, &feature_flags, &feature_ld, &feature_packages);
    }
    free(macros.v);
}

void native_feature_query(FeatureQuery *q) {
    select_features(q->requested, q->disabled, q->use_defaults, q->all);
    q->active = enabled;
    q->defaults = resolve_native_features((Words){0}, (Words){0}, 1, 0);
    q->package = value(package, "name", NULL);
    Table *features = get(root, "features"), *groups = get(root, "group");
    if (!features) return;
    if (groups && groups->kind != CFPKG_TOML_TABLE) die("expected [group]");
    q->count = features->as.table.count;
    q->items = calloc(q->count, sizeof(*q->items));
    if (q->count && !q->items) die("out of memory");
    for (size_t i = 0; i < q->count; i++) {
        CfPkgTomlEntry e = features->as.table.entries[i];
        FeatureInfo *f = &q->items[i];
        f->name = e.key;
        f->description = value(e.value, "description", "");
        f->category = value(e.value, "category", "");
        f->enables = e.value->kind == CFPKG_TOML_TABLE ? list(e.value, "enables")
                                                       : list(features, e.key);
        f->requires = list(e.value, "requires");
        f->conflicts = list(e.value, "conflicts");
        f->packages = list(e.value, "pkg-config");
        char *toggle = value(e.value, "macro", NULL);
        if (toggle) push(&f->defines, fmt("%s=1", toggle));
        push(&f->defines, fmt("%s=1", feature_macro(e.key)));
        extend(&f->defines, list(e.value, "defines"));
        for (size_t j = 0; groups && j < groups->as.table.count; j++) {
            Table *group = groups->as.table.entries[j].value;
            if (same(value(group, "feature", ""), e.key))
                extend(&f->sources, list(group, "sources"));
            extend(&f->sources, list(get(group, "feature-sources"), e.key));
        }
    }
}

static char *replace(char *text, char *key, char *replacement) {
    char *result = "", *hit;
    while ((hit = strstr(text, key))) {
        result = fmt("%s%.*s%s", result, (int)(hit - text), text, replacement);
        text = hit + strlen(key);
    }
    return fmt("%s%s", result, text);
}

/* Fragments contribute disjoint tables or append to arrays. Scalar
 * conflicts are errors, so configuration does not depend on hidden overrides. */
static void merge(Table *dst, Table *src) {
    if (src->kind != CFPKG_TOML_TABLE) die("expected a manifest table");
    for (size_t i = 0; i < src->as.table.count; i++) {
        CfPkgTomlEntry e = src->as.table.entries[i];
        Table *old = get(dst, e.key);
        if (!old) {
            if (cfpkg_toml_table_set(dst, e.key, e.value)) die("cannot merge %s", e.key);
        } else if (old->kind == CFPKG_TOML_TABLE)
            merge(old, e.value);
        else if (old->kind == CFPKG_TOML_ARRAY && e.value->kind == CFPKG_TOML_ARRAY) {
            for (size_t j = 0; j < e.value->as.array.count; j++)
                if (cfpkg_toml_array_append(old, e.value->as.array.items[j]))
                    die("cannot append %s", e.key);
        } else
            die("duplicate fragment key '%s'", e.key);
    }
}

static void fragments(void) {
    Words includes = list(root, "include");
    each (i, includes) {
        char *path = relative(includes.v[i]), *text, error[256];
        size_t length;
        Table *part = NULL;
        CfPkgTomlError err;
        if (cfpkg_read_file(path, &text, &length, error, sizeof(error))) die("%s", error);
        if (cfpkg_toml_parse(text, length, &part, &err))
            die("%s:%d: %s", path, err.line, err.message);
        free(text);
        if (get(part, "include") || get(part, "package"))
            die("nested include or package in %s", path);
        merge(root, part);
    }
}

static void variables(Table *t, Table *vars) {
    if (t->kind == CFPKG_TOML_TABLE) {
        for (size_t i = 0; i < t->as.table.count; i++) {
            CfPkgTomlEntry e = t->as.table.entries[i];
            if (e.value != vars && !same(e.key, "command")) variables(e.value, vars);
        }
    } else if (t->kind == CFPKG_TOML_ARRAY) {
        for (size_t i = 0; i < t->as.array.count; i++)
            variables(t->as.array.items[i], vars);
    } else if (t->kind == CFPKG_TOML_STRING && strstr(string(t), "${")) {
        char *s = string(t);
        for (size_t i = 0; i < vars->as.table.count; i++) {
            char *key = vars->as.table.entries[i].key;
            s = replace(s, fmt("${%s}", key), getenv(key));
        }
        t->as.string.data = s;
        t->as.string.length = strlen(s);
    }
}

static Table *platform, *architecture, *toolchain;
static Words probe_flags;

static void configure_vars(void) {
    Table *vars = get(root, "vars");
    if (vars) {
        if (vars->kind != CFPKG_TOML_TABLE) die("expected [vars]");
        for (size_t i = 0; i < vars->as.table.count; i++) {
            CfPkgTomlEntry e = vars->as.table.entries[i];
            if (setenv(e.key, string(e.value), 0)) die("invalid variable '%s'", e.key);
        }
        variables(root, vars);
    }
}

static void configure(void) {
#ifdef _WIN32
    const char *host_sysname = "Windows";
    const char *host_machine = getenv("PROCESSOR_ARCHITECTURE");
    if (!host_machine || !*host_machine) host_machine = "x86_64";
#else
    struct utsname host;
    if (uname(&host)) die("cannot identify host");
    const char *host_sysname = host.sysname;
    const char *host_machine = host.machine;
#endif
    configure_vars();
    toolchain = get(get(root, "toolchain"), target);
    if (!same(target, "host") && !toolchain) die("unknown toolchain '%s'", target);
    char *os = value(toolchain, "os",
                     same(host_sysname, "Darwin") ? "macos"
                     : same(host_sysname, "Windows") ? "windows" : "linux");
    char *arch = value(toolchain, "arch", (char *)host_machine);
    suffix = same(os, "macos") ? "dylib" : same(os, "windows") ? "dll" : "so";
    platform = get(get(root, "platform"), os);
    architecture = get(get(root, "arch"), arch);
    cc = env("CC", value(toolchain, "cc", "cc"));
    ar = env("AR", value(toolchain, "ar", "ar"));
    if (!*cc || !*ar) die("empty compiler or archiver");
}

static void common_options(Words *flags, Words *ld, Words *packages) {
    options(build, flags, ld, packages);
    extend(flags, feature_flags);
    extend(ld, feature_ld);
    extend(packages, feature_packages);
    options(platform, flags, ld, packages);
    options(architecture, flags, ld, packages);
    options(toolchain, flags, ld, packages);
}

static void probes(void) {
    Table *tests = get(root, "probe");
    if (!tests) return;
    if (tests->kind != CFPKG_TOML_TABLE) die("expected [probe.NAME]");
    for (size_t i = 0; i < tests->as.table.count; i++) {
        CfPkgTomlEntry e = tests->as.table.entries[i];
        char *macro = label(e.key);
        if (plan.dry) {
            fprintf(stderr, "Probe %s\n", macro);
            continue;
        }
#ifdef _WIN32
        char tmp[] = "cfpkg-probe-XXXXXX";
#else
        char tmp[] = "/tmp/cfpkg-probe-XXXXXX";
#endif
        if (!mkdtemp(tmp)) die("cannot create probe directory");
        char *src = fmt("%s/test.c", tmp), *exe = fmt("%s/test", tmp);
        FILE *f = fopen(src, "w");
        if (!f) die("cannot create probe source");
        Words headers = list(e.value, "headers");
        each (j, headers)
            fprintf(f, "#include <%s>\n", headers.v[j]);
        char *function = value(e.value, "function", NULL);
        if (function)
            fprintf(f, "void (*volatile symbol)(void) = (void (*)(void)) %s;\n", function);
        fputs("int main(void) { return 0; }\n", f);
        if (fclose(f)) die("cannot write probe");
        Words args = {0}, ld = {0}, pkgs = {0};
        split(&args, cc);
        common_options(&args, &ld, &pkgs);
        options(e.value, &args, &ld, &pkgs);
        split(&args, env("CPPFLAGS", ""));
        split(&args, env("CFLAGS", ""));
        pkg_flags(&args, pkgs, "--cflags");
        push(&args, src);
        push(&args, "-o");
        push(&args, exe);
        extend(&args, ld);
        pkg_flags(&args, pkgs, "--libs");
        split(&args, env("LDFLAGS", ""));
        int ok = !cfpkg_run_process(args.v);
        unlink(src);
        unlink(exe);
        rmdir(tmp);
        fprintf(stderr, "Probe %s: %s\n", macro, ok ? "yes" : "no");
        push(&probe_flags, fmt("-D%s=%d", macro, ok));
    }
}

static char *quoted(Words w, int first) {
    char *result = "";
    each (i, w) {
        result = fmt("%s%s'%s'", result, i ? " " : "", replace(w.v[i], "'", "'\\''"));
        if (first) break;
    }
    return result;
}

static void recipe(Table *t, char *name, int rule) {
    keys(t, " name inputs outputs tracks command depends ");
    Action *a = action(&plan, name);
    a->inputs = paths(t, "inputs");
    a->deps = list(t, "depends");
    Words outputs = list(t, "outputs");
    each (i, outputs) {
        char *path = relative(outputs.v[i]);
        if (producer(&plan, path)) die("duplicate output '%s'", path);
        push(&a->outputs, path);
    }
    char *cmd = value(t, "command", NULL);
    if (rule && (!a->outputs.n || !cmd)) die("%s needs outputs and command", name);
    if (!cmd && a->outputs.n) die("outputs require a command for %s", name);
    if (!cmd) return;
    cmd = replace(cmd, "{inputs}", quoted(a->inputs, 0));
    cmd = replace(cmd, "{input}", quoted(a->inputs, 1));
    cmd = replace(cmd, "{outputs}", quoted(a->outputs, 0));
    cmd = replace(cmd, "{output}", quoted(a->outputs, 1));
    cmd = replace(cmd, "{out}", out);
    extend(&a->inputs, paths(t, "tracks"));
    push(&a->args, "/bin/sh");
    push(&a->args, "-ec");
    push(&a->args, cmd);
}

static void recipes(void) {
    Table *rules = get(root, "rule"), *tasks = get(root, "task");
    if (rules) {
        if (rules->kind != CFPKG_TOML_ARRAY) die("use [[rule]]");
        for (size_t i = 0; i < rules->as.array.count; i++) {
            Table *r = rules->as.array.items[i];
            recipe(r, value(r, "name", fmt("rule:%zu", i)), 1);
        }
    }
    if (tasks) {
        if (tasks->kind != CFPKG_TOML_TABLE) die("use [task.name]");
        for (size_t i = 0; i < tasks->as.table.count; i++) {
            CfPkgTomlEntry e = tasks->as.table.entries[i];
            recipe(e.value, label(e.key), 0);
        }
    }
}

static void database(char *dir) {
    if (plan.dry) return;
    FILE *f = fopen("compile_commands.json", "w");
    if (!f) die("cannot write compile_commands.json");
    int first = 1;
    fputs("[\n", f);
    for (size_t i = 0; i < plan.count; i++) {
        Action *a = plan.nodes[i];
        if (!a->depfile || !a->selected) continue;
        if (!first) fputs(",\n", f);
        first = 0;
        fputs("{\"directory\":", f);
        write_json_string(f, dir);
        fputs(",\"file\":", f);
        write_json_string(f, a->inputs.v[0]);
        fputs(",\"arguments\":[", f);
        each (j, a->args) {
            if (j) fputc(',', f);
            write_json_string(f, a->args.v[j]);
        }
        fputs("]}", f);
    }
    fputs("\n]\n", f);
    if (ferror(f) || fclose(f)) die("cannot write compile_commands.json");
}

static char *object(char *source, Words flags) {
    Words args = {0};
    split(&args, cc);
    if (!args.n) die("empty compiler command");
    extend(&args, flags);
    extend(&args, list(get(get(root, "file"), source), "flags"));
    CfPkgSha256 hash;
    unsigned char digest[32];
    char key[65];
    cfpkg_sha256_init(&hash);
    each (i, args)
        cfpkg_sha256_update(&hash, args.v[i], strlen(args.v[i]) + 1);
    cfpkg_sha256_final(&hash, digest);
    cfpkg_sha256_hex(digest, key);
    char *path = fmt("%s/obj/%.16s/%s.o", out, key, source);
    Action *existing = lookup(&plan, path);
    if (existing && existing->depfile) return path;
    if (producer(&plan, path)) die("duplicate output '%s'", path);
    Action *a = action(&plan, path);
    a->args = args;
    a->depfile = fmt("%s.d", path);
    push(&a->inputs, source);
    extend(&a->inputs, list(build, "generated"));
    extend(&a->inputs, list(get(get(root, "file"), source), "generated"));
    push(&a->outputs, path);
    push(&a->args, "-MMD");
    push(&a->args, "-MF");
    push(&a->args, a->depfile);
    push(&a->args, "-c");
    push(&a->args, source);
    push(&a->args, "-o");
    push(&a->args, path);
    return path;
}

static char *library(char *name, char *kind) {
    return fmt("%s/lib/lib%s.%s", out, label(name), same(kind, "static") ? "a" : suffix);
}

static char *basename_of(char *path) {
    char *slash = strrchr(path, '/');
    return slash ? slash + 1 : path;
}

static char *versioned_path(char *name, char *version) {
    return same(suffix, "dylib") ? fmt("%s/lib/lib%s.%s.dylib", out, name, version)
                                 : fmt("%s/lib/lib%s.so.%s", out, name, version);
}

static void library_versions(Table *t, char **version, char **abi) {
    Table *so = get(t, "soversion");
    if (!so && !get(t, "version")) return;
    char *v = value(t, "version", value(package, "version", NULL));
    if (!get(t, "version")) v = fmt("%.*s", (int)strcspn(v, "-+"), v);
    if (!cfpkg_valid_semver(v) || strspn(v, "0123456789.") != strlen(v))
        die("lib.version must be a numeric MAJOR.MINOR.PATCH");
    *version = v;
    *abi = !so ? fmt("%.*s", (int)strcspn(v, "."), v)
               : so->kind == CFPKG_TOML_INTEGER ? fmt("%lld", (long long)so->as.integer)
                                                 : string(so);
    if (!**abi || strspn(*abi, "0123456789") != strlen(*abi) ||
        ((*abi)[0] == '0' && (*abi)[1]))
        die("lib.soversion must be a nonnegative integer");
    if (same(suffix, "dylib")) {
        const char *minor = strchr(v, '.') + 1;
        const char *patch = strchr(minor, '.') + 1;
        if (strtoul(v, NULL, 10) > 65535 || strtoul(*abi, NULL, 10) > 65535 ||
            strtoul(minor, NULL, 10) > 255 || strtoul(patch, NULL, 10) > 255)
            die("macOS library version exceeds 65535.255.255");
    }
}

static void artifact(Table *t, char *kind) {
    keys(t, " name path groups sources exclude flags ldflags libs includes defines "
            "pkg-config links depends type version soversion ");
    int executable = same(kind, "bin"), archive = same(kind, "static");
    if (!executable && !archive && !same(kind, "shared")) die("unknown library type '%s'", kind);
    char *name = label(value(t, "name", value(package, "name", NULL)));
    char *path = executable ? fmt("%s/bin/%s", out, name) : library(name, kind);
    Action *a = action(&plan, executable ? name : fmt("%s:%s", kind, name));
    char *version = NULL, *abi = NULL;
    a->shared = !executable && !archive;
    if (a->shared) library_versions(t, &version, &abi);
    char *runtime = abi ? versioned_path(name, abi) : path;
    if (version) {
        push(&a->outputs, versioned_path(name, version));
        push(&a->outputs, runtime);
    }
    if (producer(&plan, path)) die("duplicate output '%s'", path);
    push(&a->outputs, path);
    path = a->outputs.v[0];
    extend(&a->deps, list(t, "depends"));
    push(&lookup(&plan, executable ? "build" : "lib")->deps, a->name);
    Words sources = paths(t, "sources"), exclude = paths(t, "exclude");
    Words groups = list(t, "groups");
    each (g, groups) {
        Table *group = get(get(root, "group"), groups.v[g]);
        if (!group) die("unknown source group '%s'", groups.v[g]);
        char *feature = value(group, "feature", NULL);
        if (feature) {
            require_feature(feature);
            if (!contains(enabled, feature)) continue;
        }
        Words extra = paths(group, "sources");
        Table *optional = get(group, "feature-sources");
        if (optional) {
            if (optional->kind != CFPKG_TOML_TABLE) die("expected a feature-sources table");
            int selected = 0;
            for (size_t j = 0; j < optional->as.table.count; j++) {
                char *key = optional->as.table.entries[j].key;
                require_feature(key);
                int active = contains(enabled, key);
                selected |= active;
                // Disabled entries also filter files matched by a broader glob.
                extend(active ? &extra : &exclude, paths(optional, key));
            }
            if (!selected) die("group '%s' requires at least one source feature", groups.v[g]);
        }
        each (j, extra)
            if (!contains(sources, extra.v[j])) push(&sources, extra.v[j]);
        extend(&exclude, paths(group, "exclude"));
    }
    if (!groups.n && !get(t, "sources"))
        expand(&sources, value(t, "path", executable ? "src/main.c" : "src/lib.c"));
    Words flags = {0}, ld = {0}, packages = list(package, "pkg-config");
    common_options(&flags, &ld, &packages);
    extend(&flags, probe_flags);
    options(profile, &flags, &ld, &packages);
    options(t, &flags, &ld, &packages);
    split(&flags, env("CPPFLAGS", ""));
    split(&flags, env("CFLAGS", ""));
    push(&flags, "-fPIC");
    pkg_flags(&flags, packages, "--cflags");
    each (i, sources) {
        char *src = sources.v[i];
        if (!contains(exclude, src)) push(&a->inputs, object(src, flags));
    }
    if (!a->inputs.n) die("no sources for '%s'", name);
    if (check) return; /* Compile objects, skip final link/archive. */
    a->archive = archive;
    if (archive) {
        split(&a->args, ar);
        if (!a->args.n) die("empty archiver command");
        push(&a->args, "rcs");
        push(&a->args, path);
    } else {
        split(&a->args, cc);
        if (!executable) {
            if (same(suffix, "dylib")) {
                push(&a->args, "-dynamiclib");
                push(&a->args, "-install_name");
                push(&a->args, fmt("@rpath/%s", basename_of(runtime)));
                if (version) {
                    push(&a->args, "-current_version");
                    push(&a->args, version);
                    push(&a->args, "-compatibility_version");
                    push(&a->args, abi);
                }
            } else {
                push(&a->args, "-shared");
                push(&a->args, fmt("-Wl,-soname,%s", basename_of(runtime)));
            }
            extend(&a->args, list(platform, "shared-ldflags"));
        }
        push(&a->args, "-o");
        push(&a->args, path);
        Words links = list(t, "links");
        each (i, links) {
            char *lib = library(links.v[i], "static");
            if (executable && !producer(&plan, lib)) {
                lib = library(links.v[i], "shared");
                if (!producer(&plan, lib)) die("unknown library '%s'", links.v[i]);
                push(&a->args, same(suffix, "dylib") ? "-Wl,-rpath,@loader_path/../lib"
                                                     : "-Wl,-rpath,$ORIGIN/../lib");
            }
            push(&a->inputs, lib);
        }
    }
    extend(&a->args, a->inputs);
    if (!archive) {
        extend(&a->args, ld);
        pkg_flags(&a->args, packages, "--libs");
        split(&a->args, env("LDFLAGS", ""));
    }
}

static void targets(Table *t, int lib) {
    if (!t) return;
    if (t->kind == CFPKG_TOML_ARRAY) {
        for (size_t i = 0; i < t->as.array.count; i++)
            targets(t->as.array.items[i], lib);
    } else if (t->kind != CFPKG_TOML_TABLE)
        die("expected target table");
    else if (!lib)
        artifact(t, "bin");
    else {
        Words kinds = list(t, "type");
        if (!kinds.n) push(&kinds, "static");
        each (i, kinds)
            artifact(t, kinds.v[i]);
    }
}

static char *prefix, *destdir;
static Words installed;

static void write_atomic(char *path, char *data, size_t size, int mode) {
    parent_dir(path);
    char *tmp = fmt("%s.XXXXXX", path);
    int fd = mkstemp(tmp);
    if (fd < 0) die("cannot create %s", path);
    FILE *f = fdopen(fd, "wb");
    if (!f || fwrite(data, 1, size, f) != size || fchmod(fd, mode) || fclose(f) ||
        rename(tmp, path)) {
        unlink(tmp);
        die("cannot install %s", path);
    }
}

static char *checksum(char *data, size_t size) {
    CfPkgSha256 hash;
    unsigned char digest[32];
    char *key = calloc(65, 1);
    if (!key) die("out of memory");
    cfpkg_sha256_init(&hash);
    cfpkg_sha256_update(&hash, data, size);
    cfpkg_sha256_final(&hash, digest);
    cfpkg_sha256_hex(digest, key);
    return key;
}

static void install_file(char *src, char *data, char *path, int mode) {
    char *dst = fmt("%s%s/%s", destdir, prefix, path);
    if (contains(installed, path)) die("duplicate install path %s", path);
    push(&installed, path);
    fprintf(stderr, "Install %s\n", dst);
    if (plan.dry) return;
    size_t size;
    char error[256];
    if (src) {
        if (cfpkg_read_file(src, &data, &size, error, sizeof(error))) die("%s", error);
    } else
        size = strlen(data);
    write_atomic(dst, data, size, mode);
    push(&installed, checksum(data, size));
    free(data);
}

static void install_alias(char *target, char *file) {
    char *path = fmt("lib/%s", file);
    char *dst = fmt("%s%s/%s", destdir, prefix, path);
    if (contains(installed, path)) die("duplicate install path %s", path);
    push(&installed, path);
    fprintf(stderr, "Link %s -> %s\n", dst, target);
    if (plan.dry) return;
    if (link_alias(target, dst)) die("cannot create library link %s", dst);
    push(&installed, fmt("@%s", checksum(target, strlen(target))));
}

static char *receipt(char *name) { return fmt("%s%s/share/cfpkg/%s.list", destdir, prefix, name); }

static void uninstall(char *name) {
    char *record = receipt(name), *text, error[256];
    size_t size;
    if (cfpkg_read_file(record, &text, &size, error, sizeof(error))) die("%s", error);
    for (char *line = strtok(text, "\n"); line; line = strtok(NULL, "\n")) {
        int alias = *line == '@';
        if (alias) line++;
        if (strlen(line) < 66 || line[64] != ' ') die("invalid install record");
        line[64] = 0;
        char *path = fmt("%s%s/%s", destdir, prefix, relative(line + 65)), *data;
        struct stat st;
        if (lstat(path, &st)) {
            if (errno == ENOENT) continue;
            die("cannot inspect %s", path);
        }
        if (alias) {
            data = malloc(CFPKG_PATH_MAX);
            if (!data) die("out of memory");
            ssize_t n = readlink(path, data, CFPKG_PATH_MAX);
            if (n < 0) die("refusing to remove changed link %s", path);
            size = (size_t)n;
        } else {
            if (!S_ISREG(st.st_mode)) die("refusing to remove changed file %s", path);
            if (cfpkg_read_file(path, &data, &size, error, sizeof(error))) die("%s", error);
        }
        if (!same(line, checksum(data, size))) die("refusing to remove changed file %s", path);
        free(data);
        push(&installed, path);
    }
    push(&installed, record);
    each (i, installed) {
        fprintf(stderr, "Uninstall %s\n", installed.v[i]);
        if (!plan.dry && unlink(installed.v[i])) die("cannot remove %s", installed.v[i]);
    }
}

static void install(char *name) {
    Table *t = get(root, "install");
    Words bins = list(t, "bins"), libs = list(t, "libs"), headers = paths(t, "headers");
    Words defaults = lookup(&plan, "build")->deps;
    if (!get(t, "bins"))
        each (i, defaults) {
            if (!same(defaults.v[i], "lib")) push(&bins, defaults.v[i]);
        }
    if (!get(t, "libs")) {
        Words targets = lookup(&plan, "lib")->deps;
        each (i, targets) {
            char *lib = strchr(targets.v[i], ':') + 1;
            if (!contains(libs, lib)) push(&libs, lib);
        }
    }
    each (i, bins) {
        char *file = fmt("bin/%s", label(bins.v[i]));
        if (!producer(&plan, fmt("%s/%s", out, file))) die("unknown binary %s", bins.v[i]);
        install_file(fmt("%s/%s", out, file), NULL, file, 0755);
    }
    char *link = "";
    each (i, libs) {
        int found = 0;
        for (int j = 0; j < 2; j++) {
            char *src = library(libs.v[i], j ? "static" : "shared");
            Action *lib = producer(&plan, src);
            if (!lib) continue;
            src = lib->outputs.v[0];
            install_file(src, NULL, fmt("lib/%s", basename_of(src)), 0644);
            for (size_t k = 1; lib->shared && k < lib->outputs.n; k++)
                install_alias(basename_of(lib->outputs.v[k-1]), basename_of(lib->outputs.v[k]));
            found = 1;
        }
        if (!found) die("unknown library %s", libs.v[i]);
        link = fmt("%s -l%s", link, libs.v[i]);
    }
    each (i, headers)
        install_file(headers.v[i], NULL, fmt("include/%s", basename_of(headers.v[i])), 0644);
    Table *pc = get(t, "pkg-config");
    if (pc && pc->kind != CFPKG_TOML_BOOL) die("install.pkg-config must be boolean");
    if (pc && pc->as.boolean) {
        char *data =
            fmt("prefix=%s\nlibdir=${prefix}/lib\nincludedir=${prefix}/include\n\n"
                "Name: %s\nDescription: %s\nVersion: %s\nLibs: -L${libdir}%s\nCflags: "
                "-I${includedir}\n",
                prefix, name, value(t, "description", name), value(package, "version", "0"), link);
        install_file(NULL, data, fmt("lib/pkgconfig/%s.pc", name), 0644);
    }
    if (!plan.dry) {
        char *record = "";
        for (size_t i = 0; i < installed.n; i += 2)
            record = fmt("%s%s %s\n", record, installed.v[i + 1], installed.v[i]);
        write_atomic(receipt(name), record, strlen(record), 0644);
    }
}

int cfpkg_native(int argc, char **argv, const char *command) {
    if (!same(command, "features") && !same(command, "build") && !same(command, "check") && !same(command, "run") &&
        !same(command, "task") && !same(command, "tasks") && !same(command, "test") &&
        !same(command, "install") && !same(command, "uninstall") && !same(command, "clean"))
        return -1;
    char error[256], *dir = cfpkg_find_package_root(error, sizeof(error)), *text;
    size_t len;
    CfPkgTomlError err;
    if (!dir) return -1;
    char *manifest_path = fmt("%s/%s", dir, cfpkg_manifest_name(dir));
    int read_status = cfpkg_read_file(manifest_path, &text, &len, error, sizeof(error));
    free(manifest_path);
    if (read_status) {
        free(dir);
        return -1;
    }
    Table *parsed = NULL;
    int rc = cfpkg_toml_parse(text, len, &parsed, &err);
    free(text);
    Table *pkg = get(parsed, "package");
    const char *tool = cfpkg_toml_table_get_string(pkg, "toolchain", NULL);
    if (rc || !tool || !same(tool, "cc")) {
        cfpkg_toml_free(parsed);
        free(dir);
        return -1;
    }
    root = parsed;
    package = pkg;
    if (argc == 3 && (same(argv[2], "--help") || same(argv[2], "-h"))) return -1;
    if (same(command, "build")) {
        for (int j = 2; j < argc; j++) {
            if (!same(argv[j], "--watch")) continue;
            cfpkg_toml_free(root);
            root = package = NULL;
            free(dir);
            return cfpkg_watch_build(argc, argv);
        }
    }
    if (chdir(dir)) die("cannot enter %s", dir);
    keys(package, " name version language kind toolchain pkg-config ");
    if (!cfpkg_valid_package_name(value(package, "name", ""))) die("invalid package.name");
    if (!cfpkg_valid_semver(value(package, "version", ""))) die("invalid package.version");
    char *kind = value(package, "kind", "bin");
    if (!same(kind, "bin") && !same(kind, "lib")) die("invalid package.kind");
    if (!same(value(package, "language", ""), "c")) die("cc requires language = c");
    fragments();
    keys(root, " package include build group file task rule profile platform arch toolchain "
               "vars probe install bin lib features fmt ");
    keys(get(root, "install"), " prefix bins libs headers pkg-config description ");
    keys(get(root, "build"), " flags ldflags libs includes defines pkg-config generated ");
    char *name = label(value(package, "name", NULL));
    build = get(root, "build");
    if (same(command, "features")) {
        configure_vars();
        return cfpkg_cmd_features(argc, argv, 1);
    }
    check = same(command, "check");
    prefix = env("PREFIX", value(get(root, "install"), "prefix", "/usr/local"));
    destdir = env("DESTDIR", "");
    FeatureQuery selection = {.use_defaults = 1};
    int i = 2, db = 0;
    char *task = same(command, "test") ? "test" : NULL;
    if (same(command, "task")) {
        if (i == argc) die("expected a task name");
        task = argv[i++];
    }
    for (; i < argc; i++) {
        char *s = argv[i];
        if (same(s, "--") && same(command, "run")) {
            i++;
            break;
        }
        if (same(s, "--release") || same(s, "-r"))
            profile_name = "release";
        else if (feature_option(&selection, argc, argv, &i))
            continue;
        else if (same(s, "--profile") && i + 1 < argc)
            profile_name = label(argv[++i]);
        else if (same(s, "--target") && i + 1 < argc)
            target = label(argv[++i]);
        else if (same(s, "--bin") && i + 1 < argc)
            bin = label(argv[++i]);
        else if (same(s, "--prefix") && i + 1 < argc)
            prefix = argv[++i];
        else if (same(s, "--destdir") && i + 1 < argc)
            destdir = argv[++i];
        else if (same(s, "--lib"))
            only_lib = 1;
        else if (same(s, "--compile-commands"))
            db = 1;
        else if (same(s, "--explain"))
            plan.explain = 1;
        else if (same(s, "-j") && (i + 1 == argc || argv[i + 1][0] == '-')) {
            long cpus = sysconf(_SC_NPROCESSORS_ONLN);
            plan.jobs = cpus > 0 && cpus <= 1024 ? (int)cpus : 1;
        } else if (!strncmp(s, "-j", 2) || same(s, "--jobs")) {
            char *n = s[1] == 'j' && s[2] ? s + 2 : i + 1 < argc ? argv[++i] : "";
            char *end;
            long jobs = strtol(n, &end, 10);
            if (*end || jobs < 1 || jobs > 1024) die("expected 1 to 1024 jobs");
            plan.jobs = (int)jobs;
        } else if (same(s, "--dry-run"))
            plan.dry = 1;
        else
            die("unknown or incomplete option '%s'", s);
    }
    if (same(command, "install") || same(command, "uninstall")) {
        if (*prefix != '/' || strstr(fmt("%s/", prefix), "/../"))
            die("expected an absolute prefix");
        if (bin || only_lib) die("select installed targets in [install]");
        if (same(command, "uninstall")) {
            uninstall(name);
            return 0;
        }
    }
    if (bin && only_lib) die("choose either --bin or --lib");
    plan.out = out = fmt("target/%s/%s", target, profile_name);
    if (same(command, "clean")) {
        if (!plan.dry && cfpkg_remove_tree(out, error, sizeof(error))) die("%s", error);
        return 0;
    }
    profile = get(get(root, "profile"), profile_name);
    if (!profile && !same(profile_name, "dev") && !same(profile_name, "release"))
        die("unknown profile '%s'", profile_name);
    configure();
    select_features(selection.requested, selection.disabled, selection.use_defaults, selection.all);
    action(&plan, "build");
    action(&plan, "lib");
    push(&lookup(&plan, "build")->deps, "lib");
    recipes();
    if (same(command, "tasks")) {
        Table *tasks = get(root, "task");
        if (tasks)
            for (size_t j = 0; j < tasks->as.table.count; j++)
                puts(tasks->as.table.entries[j].key);
        return 0;
    }
    probes();
    targets(get(root, "lib"), 1);
    targets(get(root, "bin"), 0);
    if (!get(root, "bin") && !get(root, "lib"))
        artifact(NULL, same(value(package, "kind", "bin"), "lib") ? "static" : "bin");
    int run = same(command, "run");
    if (run && only_lib) die("cannot run a library");
    if (run && !bin) {
        Words defaults = lookup(&plan, "build")->deps;
        bin = defaults.n == 2 ? defaults.v[1] : name;
    }
    if (only_lib && !lookup(&plan, "lib")->deps.n) die("no library target");
    if (bin && !producer(&plan, fmt("%s/bin/%s", out, bin))) die("unknown binary '%s'", bin);
    select_action(&plan, task ? task : bin ? bin : only_lib ? "lib" : "build");
    if (db) database(dir);
    rc = execute(&plan);
    if (!rc && same(command, "install")) install(name);
    if (!rc && run && !plan.dry) {
        Words args = {0};
        push(&args, fmt("%s/bin/%s", out, bin));
        while (i < argc)
            push(&args, argv[i++]);
        rc = cfpkg_run_process(args.v);
    }
    return rc < 0 ? 1 : rc;
}
