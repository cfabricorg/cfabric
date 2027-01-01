#include "vala.h"
#include "cf_str.h"
#include "policy.h"
#include "cli.h"
#include "pkgconfig/pkgconfig.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdlib.h>

typedef struct {
    char *name, *path;
    bool project;
} BindingPackage;

static BindingPackage *packages;
static size_t package_count, package_capacity;
static bool posix_requested;

bool vala_binding_package(const char *name) {
    for (size_t i = 0; i < package_count; i++)
        if (!strcmp(packages[i].name, name)) return true;
    return false;
}

void vala_binding_record(VParser *p, VRecord *record, VAttributes attr) {
    if (!record->cprefix.len && attr.lower_case_csuffix.len) {
        char *prefix = record->native_method_prefix;
        int n = snprintf(prefix, sizeof(record->native_method_prefix), "%.*s%.*s_",
                         CF_STR_FMT(record->native_prefix), CF_STR_FMT(attr.lower_case_csuffix));
        if (n < 0 || (size_t)n >= sizeof(record->native_method_prefix))
            cf_die(vala_line(p), "Vala: native method prefix is too long");
        record->cprefix = cf_str(prefix, (size_t)n);
    }
    bool generic = record->type_param_count || record->parent_type.generic;
    bool object = record->is_class && !record->compact &&
        (record->gobject || generic || attr.type_id.len || cf_str_eq(attr.ref_function, CF_STR_LIT("g_object_ref")));
    bool compact = record->is_class && record->compact && !record->error_type;
    record->gobject = object;
    if (!object && !compact &&
        !((record->enum_kind || record->error_type || record->native_c_layout) && attr.type_id.len)) return;
    CfStr type_id = attr.type_id;
    for (size_t i = 0; i < type_id.len; i++) {
        if (type_id.ptr[i] != '(') continue;
        size_t end = i;
        while (end && isspace((unsigned char)type_id.ptr[end - 1])) end--;
        vala_symbol(p, record->native_type_function, cf_str(type_id.ptr, end));
        record->type_function = record->native_type_function;
        if ((object || compact || record->native_c_layout) && !record->cprefix.len && CF_STR_SUFFIX_LIT(type_id.ptr, end, "_get_type"))
            record->cprefix = cf_str(record->native_type_function, end - 8);
        if (!compact || record->cprefix.len) return;
        break;
    }
    if (!object && (!compact || record->cprefix.len)) return;
    char *symbol = record->native_type_function;
    if (object && !record->cprefix.len && !record->native_prefix.len) {
        vala_api_symbol(p, NULL, record, CF_STR_LIT("get_type"), symbol);
        record->type_function = symbol;
        record->cprefix = cf_str(symbol, strlen(symbol) - strlen("get_type"));
        return;
    }
    CfStr prefix = record->cprefix.len ? record->cprefix : record->native_prefix;
    if (prefix.len + 2 * record->name.len + sizeof("_get_type") >= CF_IDENT_SIZE)
        cf_die(vala_line(p), "Vala: native type name is too long");
    if (prefix.len) memcpy(symbol, prefix.ptr, prefix.len);
    size_t n = prefix.len;
    if (!record->cprefix.len) {
        for (size_t i = 0; i < record->name.len; i++) {
            unsigned char c = record->name.ptr[i];
            if (i && isupper(c) && islower((unsigned char)record->name.ptr[i - 1])) symbol[n++] = '_';
            symbol[n++] = (char)tolower(c);
        }
        symbol[n++] = '_';
        record->cprefix = cf_str(symbol, n);
    }
    if (object) {
        memcpy(symbol + n, "get_type", sizeof("get_type"));
        record->type_function = symbol;
    } else {
        record->type_function = NULL;
    }
}

static char *copy_text(const char *text) {
    size_t size = strlen(text) + 1;
    char *copy = malloc(size);
    if (!copy) cf_die(0, "Vala: cannot allocate package metadata");
    memcpy(copy, text, size);
    return copy;
}

static bool package_char(unsigned char c) {
    return isalnum(c) || c == '_' || c == '-' || c == '+' || c == '.';
}

static FILE *open_optional(const char *path) {
    if (!cf_safe_read_allowed(path)) return NULL;
    FILE *file = cf_safe_fopen(path);
    if (!file && errno != ENOENT && errno != ENOTDIR)
        cf_die(0, "Vala: cannot open '%s': %s", path, strerror(errno));
    return file;
}

static bool binding_at(char path[PATH_MAX], const char *directory, const char *name) {
    int n = snprintf(path, PATH_MAX, "%s/%s.vapi", directory, name);
    if (n < 0 || n >= PATH_MAX) cf_die(0, "Vala: binding path is too long");
    FILE *file = open_optional(path);
    if (!file) return false;
    fclose(file);
    return true;
}

static bool search_data_dirs(char path[PATH_MAX], const char *dirs, const char *name) {
    for (const char *dir = dirs; dir && *dir;) {
        const char *end = strchr(dir, ':');
        size_t length = end ? (size_t)(end - dir) : strlen(dir);
        if (length && length < PATH_MAX - 20) {
            char base[PATH_MAX];
            /* AUDIT[ORANGE] VALA-14 (source): hardcodes vala-0.56/vapi and Thread<void*> */
            snprintf(base, sizeof(base), "%.*s/vala-0.56/vapi", (int)length, dir);
            if (binding_at(path, base, name)) return true;
            snprintf(base, sizeof(base), "%.*s/vala/vapi", (int)length, dir);
            if (binding_at(path, base, name)) return true;
        }
        dir = end ? end + 1 : NULL;
    }
    return false;
}

static bool resolve_binding(const char *name, unsigned depth) {
    bool posix = !strcmp(name, "posix");
    if (posix && depth) posix_requested = true;
    if (vala_binding_package(name)) return true;
    if (depth >= 256) cf_die(0, "Vala: package dependencies are nested too deeply");
    char path[PATH_MAX];
    bool found = false;
    for (uint8_t dir = 0; dir < vala_cli.vapidir_count && !found; dir++)
        found = binding_at(path, vala_cli.vapidir[dir], name);
    bool project = !found;
    if (found) {
        /* Explicitly selecting an installed Vala directory also uses projection. */
        project = strstr(path, "/vala-") != NULL || strstr(path, "/vala/vapi/") != NULL;
    } else {
        const char *dirs = cf_safe_getenv("XDG_DATA_DIRS");
        const char *data = cf_safe_getenv("XDG_DATA_HOME");
        char local[PATH_MAX];
        if (!data || !*data) {
            const char *home = cf_safe_getenv("HOME");
            if (home && strlen(home) < sizeof(local) - sizeof("/.local/share")) {
                snprintf(local, sizeof(local), "%s/.local/share", home);
                data = local;
            }
        }
        found = search_data_dirs(path, data, name) ||
            search_data_dirs(path, dirs && *dirs ? dirs : "/usr/local/share:/usr/share", name);
#ifdef __APPLE__
        if (!found) found = search_data_dirs(path, "/opt/homebrew/share:/opt/local/share", name);
#endif
    }
    if (!found) return false;

    packages = vala_grow(packages, &package_capacity, sizeof(*packages), package_count + 1);
    packages[package_count++] = (BindingPackage){copy_text(name), copy_text(path), project || posix};
    if (!posix) {
        if (!g_cf.packages) g_cf.packages = cf_pkg_config_new();
        cf_pkg_config_allow_missing(g_cf.packages, name);
        /* A package may describe declarations supplied by libc or by its .deps. */
        cf_pkg_config_add(g_cf.packages, name);
    }
    memcpy(path + strlen(path) - 5, ".deps", 6);
    FILE *deps = open_optional(path);
    if (!deps) return true;
    char *line = NULL;
    size_t capacity = 0;
    while (getline(&line, &capacity, deps) >= 0) {
        const char *start = line;
        while (isspace((unsigned char)*start)) start++;
        if (!*start || *start == '#') continue;
        const char *end = start;
        while (package_char((unsigned char)*end)) end++;
        const char *tail = end;
        while (isspace((unsigned char)*tail)) tail++;
        if (start == end || *start == '-' || (*tail && *tail != '#'))
            cf_die(0, "Vala: invalid package dependency in '%s'", path);
        char dependency[CF_IDENT_SIZE];
        if (end - start >= (ptrdiff_t)sizeof(dependency))
            cf_die(0, "Vala: package name in '%s' is too long", path);
        cf_str_terminate(dependency, cf_str_between(start, end));
        if (!resolve_binding(dependency, depth + 1))
            cf_die(0, "Vala: binding '%s' requires package '%s'", name, dependency);
    }
    if (ferror(deps)) cf_die(0, "Vala: cannot read '%s'", path);
    free(line);
    fclose(deps);
    return true;
}

static bool load_posix(void) {
    return (posix_requested || vala_posix_profile()) &&
        g_cf.target_arch == HOST_ARCH && g_cf.target_os == HOST_OS &&
        !(g_cf.cli_flags & (CLI_VERILOG | CLI_BARE_METAL));
}

void vala_prepare_bindings(bool posix) {
    posix_requested |= posix;
    if (load_posix()) resolve_binding("posix", 0);
    size_t count;
    cf_pkg_config_requests(g_cf.packages, &count);
    for (size_t i = 0; i < count; i++) {
        char *const *requests = cf_pkg_config_requests(g_cf.packages, &(size_t){0});
        const char *start = requests[i];
        while (isspace((unsigned char)*start)) start++;
        const char *end = start;
        while (package_char((unsigned char)*end)) end++;
        char name[CF_IDENT_SIZE];
        if (end == start || *start == '-' || end - start >= (ptrdiff_t)sizeof(name)) continue;
        cf_str_terminate(name, cf_str_between(start, end));
        resolve_binding(name, 0);
    }
}

static VBindingSource *binding_source(VUnit *unit, const char *path, bool project, bool posix) {
    unit->sources = vala_grow(unit->sources, &unit->source_capacity,
                              sizeof(*unit->sources), unit->source_count + 1);
    VBindingSource *source = &unit->sources[unit->source_count++];
    *source = (VBindingSource){.first = (uint32_t)unit->token_count, .path = path,
                              .project = project, .posix = posix};
    return source;
}

static void load_binding(VUnit *unit, const BindingPackage *package, bool posix) {
    const char *path = package->path;
    FILE *file = open_optional(path);
    if (!file) cf_die(0, "Vala: binding '%s' disappeared", path);
    long length = fseek(file, 0, SEEK_END) == 0 ? ftell(file) : -1;
    if (length < 0 || length >= INT32_MAX || fseek(file, 0, SEEK_SET) != 0) {
        fclose(file);
        cf_die(0, "Vala: invalid binding size for '%s'", path);
    }
    VBindingSource *source = binding_source(unit, path, package->project, posix);
    source->text = malloc((size_t)length + 1);
    if (!source->text) {
        fclose(file);
        cf_die(0, "Vala: cannot allocate binding '%s'", path);
    }
    size_t read = fread(source->text, 1, (size_t)length, file);
    fclose(file);
    if (read != (size_t)length) cf_die(0, "Vala: cannot read binding '%s'", path);
    source->text[read] = '\0';
    vala_lex(unit, source->text, source->path);
}

static void load_thread_binding(VUnit *unit) {
    /* The native thread callback returns a pointer. CFabric currently
     * supports the Thread<void*> specialization of the GLib binding. */
    static const char text[] =
        "namespace GLib {"
        "  [CCode (scope = \"async\")] internal delegate void* CFabricThreadFunc ();"
        "  [Compact] [CCode (ref_function = \"g_thread_ref\", unref_function = \"g_thread_unref\")]"
        "  public class Thread {"
        "    [CCode (cname = \"g_thread_new\")] public Thread (string? name, owned CFabricThreadFunc func);"
        "  }"
        "}";
    VBindingSource *source = binding_source(unit, "glib-thread.vapi", false, false);
    source->text = copy_text(text);
    vala_lex(unit, source->text, source->path);
}

void vala_load_bindings(VUnit *unit) {
    bool regex = false, thread = false;
    for (size_t i = 0; i < unit->token_count; i++) {
        VToken token = unit->tokens[i];
        regex |= token.kind == V_REGEX;
        thread |= vala_word(token, CF_STR_LIT("Thread")) && i + 1 < unit->token_count &&
                  unit->tokens[i + 1].kind == '<';
    }
    if (regex && vala_has_glib() && resolve_binding("glib-2.0", 0))
        cf_pkg_config_resolve(g_cf.packages);
    for (size_t i = 0; i < unit->source_count; i++) free(unit->sources[i].text);
    unit->source_count = 0;
    bool posix = load_posix();
    if (posix) resolve_binding("posix", 0);
    for (size_t i = 0; i < package_count; i++) {
        bool is_posix = !strcmp(packages[i].name, "posix");
        if (!is_posix || posix) load_binding(unit, &packages[i], is_posix);
    }
    if (thread && vala_has_glib()) load_thread_binding(unit);
}
