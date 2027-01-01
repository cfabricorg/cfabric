#include "cbridge.h"
#include "cf_str.h"
#include "policy.h"
#include "cf_vec.h"
#include "cf_names.h"
#include "cfabric_ir.h"
#include "module.h"
#include "frontend.h"
#include "pkgconfig/pkgconfig.h"
#include "util.h"

#include <unistd.h>

typedef enum { V_QUOTED_HEADER, V_SYSTEM_HEADER, V_DEFINE, V_INSERT } VDirectiveKind;

typedef struct {
    char *text;
    uint32_t next;
    uint16_t file;
    uint8_t kind;
} VDirective;

typedef struct {
    char name[CF_IDENT_SIZE];
    char initializer[CF_IDENT_SIZE];
    char (*arguments)[CF_IDENT_SIZE + 16]; /* Callback name or ((typedef *)aN). */
    uint32_t next;
    uint16_t external, file;
    bool constant, address, c_typedef;
} VBridge;

static CF_VEC(VDirective) directives;
static CfNames directive_names;
/* One-based links, first by file for layout probes, then by module. */
static struct { uint32_t head, tail; } directive_lists[V_MAX_FILES], bridge_lists[V_BUILTIN_NAMESPACE + 1];
static CF_VEC(VBridge) bridges;
static uint16_t units[V_MAX_FILES];
static size_t unit_count;
static uint16_t file_modules[V_MAX_FILES];
static char library_hooks[2][CF_IDENT_SIZE];

void v_reset_header_bridges(void) {
    for (size_t i = 0; i < directives.count; i++) free(directives.data[i].text);
    for (size_t i = 0; i < bridges.count; i++) free(bridges.data[i].arguments);
    cf_names_free(&directive_names);
    memset(directive_lists, 0, sizeof(directive_lists));
    directives.count = bridges.count = unit_count = 0;
    library_hooks[0][0] = library_hooks[1][0] = 0;
}

static void link_directive(uint16_t id, uint32_t i) {
    uint32_t tail = directive_lists[id].tail;
    if (tail) directives.data[tail - 1].next = i + 1;
    else directive_lists[id].head = i + 1;
    directive_lists[id].tail = i + 1;
    directives.data[i].next = 0;
}

static void add_directive(uint16_t file, VDirectiveKind kind, CfStr text, int line) {
    uint32_t scope = (uint32_t)kind << 16 | file;
    if (cf_names_find(&directive_names, scope, text) != UINT32_MAX) return;
    if (directives.count >= UINT32_MAX) cf_die(line, "V: too many C directives");
    VDirective *data = cf_vec_reserve(directives.data, &directives.capacity, directives.count + 1, sizeof(*data));
    if (!data) cf_die(line, "V: cannot allocate C directives");
    directives.data = data;
    char *copy = malloc(text.len + 1);
    if (!copy) cf_die(line, "V: cannot allocate C directive");
    cf_str_terminate(copy, text);
    uint32_t i = (uint32_t)directives.count++;
    data[i] = (VDirective){.text = copy, .file = file, .kind = kind};
    cf_names_add(&directive_names, scope, copy, i);
    link_directive(file, i);
}

void v_add_bridge_header(uint16_t file, const char *path, bool system, int line) {
    add_directive(file, system ? V_SYSTEM_HEADER : V_QUOTED_HEADER, cf_str_cstr(path), line);
}

void v_add_bridge_insert(uint16_t file, const char *path, int line) {
    add_directive(file, V_INSERT, cf_str_cstr(path), line);
}

void v_add_bridge_define(uint16_t file, CfStr definition, int line) {
    add_directive(file, V_DEFINE, definition, line);
}

static VBridge *add_bridge(uint16_t file, uint16_t external, CfStr name, int line) {
    VBridge *data = cf_vec_reserve(bridges.data, &bridges.capacity, bridges.count + 1, sizeof(*data));
    if (!data) cf_die(line, "V: cannot allocate C header bridges");
    bridges.data = data;
    VBridge *bridge = &data[bridges.count++];
    *bridge = (VBridge){.external = external, .file = file};
    cf_str_terminate(bridge->name, name);
    return bridge;
}

/* Collect after the layout probes, which need file-local directives. A
 * declaration in one V file may use a static function included by another
 * file in that module. Compile their wrappers in a single translation unit. */
void v_group_header_bridges(const VProgram *program) {
    memset(bridge_lists, 0, sizeof(bridge_lists));
    unit_count = 0;
    bool test[V_MAX_FILES];
    for (uint16_t i = 0; i < program->file_count; i++) {
        file_modules[i] = program->files[i].module;
        test[i] = v_is_test_file(program->files[i].path);
    }
    /* A test entry is loaded first, but its headers can use the module's declarations. */
    memset(directive_lists, 0, sizeof(directive_lists));
    cf_names_free(&directive_names);
    for (int pass = 0; pass < 2; pass++) {
        for (uint32_t i = 0; i < directives.count; i++) {
            VDirective *d = &directives.data[i];
            if (test[d->file] != pass) continue;
            uint16_t module = file_modules[d->file];
            uint32_t scope = (uint32_t)d->kind << 16 | module;
            if (cf_names_add(&directive_names, scope, d->text, i) == i) link_directive(module, i);
        }
    }
    cf_names_free(&directive_names);
    for (size_t i = 0; i < bridges.count; i++) {
        uint16_t module = file_modules[bridges.data[i].file];
        uint32_t tail = bridge_lists[module].tail;
        if (tail) bridges.data[tail - 1].next = i + 1;
        else {
            units[unit_count++] = module;
            bridge_lists[module].head = i + 1;
        }
        bridge_lists[module].tail = i + 1;
        bridges.data[i].next = 0;
    }
}

void v_use_header_bridge(uint16_t file, uint16_t external, CfStr name, bool constant, bool address,
                         const VBridgeArgument *arguments, int line) {
    VBridge *bridge = add_bridge(file, external, name, line);
    bridge->constant = constant;
    bridge->address = address;
    uint8_t count = g_cf.externs[external].num_params;
    for (uint8_t i = 0; i < count; i++) {
        if (!arguments[i].name.len) continue;
        if (!bridge->arguments) bridge->arguments = calloc(count, sizeof(*bridge->arguments));
        if (!bridge->arguments) cf_die(line, "V: cannot allocate C bridge arguments");
        if (arguments[i].typedef_pointer)
            snprintf(bridge->arguments[i], sizeof(*bridge->arguments), "((%.*s *)a%u)",
                     CF_STR_FMT(arguments[i].name), i);
        else cf_str_terminate(bridge->arguments[i], arguments[i].name);
    }
}

void v_use_c_global(uint16_t file, uint16_t external, CfStr type, CfStr initializer, bool c_typedef, int line) {
    VBridge *bridge = add_bridge(file, external, type, line);
    cf_str_terminate(bridge->initializer, initializer);
    bridge->c_typedef = c_typedef;
}

void v_add_library_hook(const char *name, bool startup) {
    strcpy(library_hooks[startup ? 0 : 1], name);
}

size_t v_header_bridge_units(void) {
    return unit_count + (library_hooks[0][0] || library_hooks[1][0]);
}

const char *v_c_compiler;

static size_t c_driver_args(char **args, bool generated) {
    size_t argc = 0;
    if (v_c_compiler) {
        if (g_cf.target_arch != ARCH_X64 && g_cf.target_arch != ARCH_ARM64)
            cf_die(0, "V: native C helpers require x64 or arm64");
        args[argc++] = (char *)v_c_compiler;
        args[argc++] = g_cf.target_arch == ARCH_X64 ? "--arch=x64" : "--arch=arm64";
        if (generated) args[argc++] = "-fPIC";
        return argc;
    }
    args[argc++] = "cc";
    if (generated) {
        args[argc++] = "-std=gnu99";
        args[argc++] = "-Werror=implicit-function-declaration";
        /* Bridge wrappers pass V callbacks as ABI-compatible void pointers. */
        args[argc++] = "-Wno-incompatible-pointer-types";
        args[argc++] = "-fPIC";
    }
#ifdef __APPLE__
    if (g_cf.target_arch == ARCH_X64) {
        args[argc++] = "-arch";
        args[argc++] = "x86_64";
    }
#endif
    return argc;
}

bool v_spawn_native_c(const char *source, const char *object, VCCJob *job) {
    size_t includes = g_cf.inc_dir_count, defines = g_cf.cli_def_count;
    size_t flag_count, pkg_count;
    char *const *flags = v_source_cflags(&flag_count);
    char *const *pkg_flags = cf_pkg_config_cflags(g_cf.packages, &pkg_count);
    char **args = calloc(20 + includes * 2 + defines + flag_count + pkg_count, sizeof(*args));
    if (!args) cf_die(0, "cannot allocate V C header compiler arguments");
    size_t argc = c_driver_args(args, true);
#ifdef __APPLE__
    /* Generated probes have a .c extension even when the imported headers
     * depend on Objective-C declarations from Apple frameworks. */
    if (!v_c_compiler) {
        for (size_t i = 0; i < flag_count; i++) {
            if (strcmp(flags[i], "-fobjc-arc")) continue;
            args[argc++] = "-x";
            args[argc++] = "objective-c";
            break;
        }
    }
#endif
    for (size_t i = 0; i < includes; i++) {
        args[argc++] = "-I";
        args[argc++] = g_cf.inc_dirs[i];
    }
    char definitions[sizeof(g_cf.cli_defs_name) / sizeof(*g_cf.cli_defs_name)]
                    [sizeof(*g_cf.cli_defs_name) + sizeof(*g_cf.cli_defs_val) + 4];
    for (size_t i = 0; i < defines; i++) {
        snprintf(definitions[i], sizeof(definitions[i]), "-D%s=%s", g_cf.cli_defs_name[i], g_cf.cli_defs_val[i]);
        args[argc++] = definitions[i];
    }
    if (pkg_count) memcpy(args + argc, pkg_flags, pkg_count * sizeof(*args));
    argc += pkg_count;
    if (flag_count) memcpy(args + argc, flags, flag_count * sizeof(*args));
    argc += flag_count;
    bool started = v_start_cc(job, args, argc, source, object, true);
    free(args);
    return started;
}

bool v_compile_native_c(const char *source, const char *object) {
    VCCJob job;
    return v_spawn_native_c(source, object, &job) && v_finish_cc(&job);
}

typedef struct {
    char *source, *object;
    VCCJob job;
    uint64_t flags;
    bool ok;
} VLinkSourceCompile;

static CF_VEC(VLinkSourceCompile) link_source_compiles;

static uint64_t hash_flags(char *const *flags, size_t count) {
    uint64_t hash = 1469598103934665603ull;
    for (size_t i = 0; i < count; i++)
        for (const char *c = flags[i];; c++) {
            hash = (hash ^ (unsigned char)*c) * 1099511628211ull;
            if (!*c) break;
        }
    return hash;
}

bool v_is_link_source(const char *path) {
    const char *ext = strrchr(path, '.');
    return ext && (!strcmp(ext, ".c") || !strcmp(ext, ".m"));
}

void v_start_link_source_compiles(void) {
    size_t count;
    char *const *artifacts = v_link_artifacts(&count);
    size_t flags;
    char *const *cflags = v_source_cflags(&flags);
    const char *tmp = cf_safe_getenv("TMPDIR");
    if (!tmp || !*tmp) tmp = "/tmp";
    uint64_t flag_hash = hash_flags(cflags, flags);
    for (size_t i = 0; i < count; i++) {
        const char *source = artifacts[i];
        if ((!v_c_compiler && source[0] != '/') || !v_is_link_source(source)) continue;
        bool seen = false;
        for (size_t j = 0; j < link_source_compiles.count; j++)
            if (!strcmp(link_source_compiles.data[j].source, source)) { seen = true; break; }
        if (seen) continue;
        char pattern[PATH_MAX], object[PATH_MAX];
        if (snprintf(pattern, sizeof(pattern), "%s/cfabric-vcs-XXXXXX", tmp) >= (int)sizeof(pattern)) continue;
        int fd = mkstemp(pattern);
        if (fd < 0) continue;
        close(fd);
        snprintf(object, sizeof(object), "%s", pattern);
        char **args = calloc(14 + flags, sizeof(*args));
        if (!args) cf_die(0, "cannot allocate V C link source arguments");
        size_t argc = c_driver_args(args, false);
        if (v_c_compiler && !strcmp(strrchr(source, '.'), ".m"))
            args[argc++] = "--objc-compiler=cfabric";
        for (size_t f = 0; f < flags; f++) args[argc++] = cflags[f];
        VCCJob job;
        bool started = v_start_cc(&job, args, argc, source, object, false);
        free(args);
        if (!started) { unlink(object); continue; }
        VLinkSourceCompile *data = cf_vec_reserve(link_source_compiles.data, &link_source_compiles.capacity,
                                                  link_source_compiles.count + 1, sizeof(*data));
        if (!data) cf_die(0, "V: cannot track compiled C link sources");
        link_source_compiles.data = data;
        data[link_source_compiles.count++] = (VLinkSourceCompile){
            .source = strdup(source), .object = strdup(object), .job = job, .flags = flag_hash,
        };
    }
}

bool v_wait_link_source_compiles(void) {
    size_t flags;
    char *const *cflags = v_source_cflags(&flags);
    uint64_t flag_hash = hash_flags(cflags, flags);
    bool all = true;
    for (size_t i = 0; i < link_source_compiles.count; i++) {
        VLinkSourceCompile *compile = &link_source_compiles.data[i];
        compile->ok = v_finish_cc(&compile->job) && compile->flags == flag_hash;
        if (!compile->ok) all = false;
    }
    return all;
}

const char *v_link_source_object(const char *source) {
    for (size_t i = 0; i < link_source_compiles.count; i++)
        if (link_source_compiles.data[i].ok && !strcmp(link_source_compiles.data[i].source, source))
            return link_source_compiles.data[i].object;
    return NULL;
}

void v_cleanup_link_source_compiles(void) {
    for (size_t i = 0; i < link_source_compiles.count; i++) {
        v_finish_cc(&link_source_compiles.data[i].job);
        unlink(link_source_compiles.data[i].object);
        free(link_source_compiles.data[i].source);
        free(link_source_compiles.data[i].object);
    }
    link_source_compiles.count = 0;
}

enum { V_BRIDGE_TYPE_NAME = 32 };

static const char *bridge_type(CType type, char name[V_BRIDGE_TYPE_NAME]) {
    if (type.fn_sig) {
        snprintf(name, V_BRIDGE_TYPE_NAME, "__cf_v_callback_%u", type.fn_sig);
        return name;
    }
    if (type.ptr_depth) return "void *";
    static const char *const types[] = {
        [TY_VOID] = "void", [TY_BOOL] = "_Bool", [TY_I32] = "int32_t",
        [TY_I8] = "int8_t", [TY_I16] = "int16_t", [TY_U8] = "uint8_t", [TY_U16] = "uint16_t",
        [TY_U32] = "uint32_t", [TY_I64] = "int64_t", [TY_U64] = "uint64_t",
        [TY_F32] = "float", [TY_F64] = "double",
    };
    return type.base < sizeof(types) / sizeof(*types) ? types[type.base] : NULL;
}

static bool write_callback_component(FILE *out, CType type) {
    if (type.fn_sig) return false;
    unsigned depth = type.ptr_depth;
    type.ptr_depth = 0;
    const char *base = depth && type.base == TY_I8 ? "char" : bridge_type(type, NULL);
    if (!base || fputs(base, out) == EOF) return false;
    while (depth--)
        if (fputc('*', out) == EOF) return false;
    return true;
}

static bool write_callback_type(FILE *out, uint16_t id) {
    const FnSig *signature = &g_cf.fn_sigs[id - 1];
    fputs("typedef ", out);
    if (!write_callback_component(out, signature->ret_type)) return false;
    fprintf(out, " (*__cf_v_callback_%u)(", id);
    if (!signature->num_params) fputs("void", out);
    for (uint8_t i = 0; i < signature->num_params; i++) {
        if (i) fputs(", ", out);
        if (!write_callback_component(out, g_cf.param_types[signature->param_offset + i])) return false;
    }
    return fputs(");\n", out) != EOF;
}

static bool next_include(const char **cursor, CfStr *header, bool *system) {
    while (**cursor) {
        const char *p = *cursor;
        const char *end = strchr(p, '\n');
        *cursor = end ? end + 1 : p + strlen(p);
        if (!end) end = *cursor;
        while (p < end && (*p == ' ' || *p == '\t' || *p == '\r')) p++;
        if (end - p < 8 || memcmp(p, "#include", 8)) continue;
        p += 8;
        while (p < end && (*p == ' ' || *p == '\t')) p++;
        if (p == end || (*p != '"' && *p != '<')) continue;
        *system = *p++ == '<';
        const char *close = memchr(p, *system ? '>' : '"', (size_t)(end - p));
        if (!close || close == p || close - p >= PATH_MAX) continue;
        *header = cf_str_between(p, close);
        return true;
    }
    return false;
}

static bool include_candidate(char path[PATH_MAX], const char *dir, size_t index, CfStr header) {
    const char *base = index ? g_cf.inc_dirs[index - 1] : dir;
    int n = snprintf(path, PATH_MAX, "%s%s%.*s", base, index ? "/" : "", CF_STR_FMT(header));
    return n >= 0 && n < PATH_MAX;
}

#include "cbridge_headers.inc"

#define V_HEADER_COUNT (sizeof(bridge_headers) / sizeof(bridge_headers[0]))

/* All names except canonical paths are borrowed from the static table or
 * the completed bridge vector. No symbol lookup opens a file. */
typedef struct {
    CfNames headers, declared, wanted, paths;
    bool active[V_HEADER_COUNT], included[V_HEADER_COUNT];
} VDeclarationIndex;

static const char *scan_skip_ws_comments(const char *p, const char *end);

static void index_name(VDeclarationIndex *index, CfStr name) {
    uint32_t id = cf_names_find(&index->wanted, 0, name);
    if (id != UINT32_MAX) cf_names_add(&index->declared, 0, bridges.data[id].name, 0);
}

static void enable_header(VDeclarationIndex *index, size_t i) {
    if (index->active[i]) return;
    index->active[i] = true;
    for (const char *const *name = bridge_headers[i].names; *name; name++)
        index_name(index, cf_str_cstr(*name));
}

/* Index just the requested identifiers. Comments and string literals must
 * not suppress prototypes for functions declared only on the V side. */
static void index_declarations(VDeclarationIndex *index, const char *text) {
    const char *end = text + strlen(text);
    for (const char *p = text; p < end && index->declared.count < index->wanted.count; ) {
        p = scan_skip_ws_comments(p, end);
        if (p == end) break;
        if (*p == '"' || *p == '\'') {
            char quote = *p++;
            while (p < end && *p != quote) {
                if (*p == '\\' && p + 1 < end) p++;
                p++;
            }
            if (p < end) p++;
        } else if (v_name_char((unsigned char)*p)) {
            const char *start = p++;
            while (p < end && v_name_char((unsigned char)*p)) p++;
            const char *next = scan_skip_ws_comments(p, end);
            if (next < end && *next == '(') index_name(index, cf_str_between(start, p));
            p = next;
        } else if (*p == '#' && CF_STR_PREFIX_GT_LIT(p, (size_t)(end - p), "#define") && isspace((unsigned char)p[7])) {
            p = scan_skip_ws_comments(p + 7, end);
            const char *start = p;
            while (p < end && v_name_char((unsigned char)*p)) p++;
            index_name(index, cf_str_between(start, p));
        } else p++;
    }
}

static void index_include(VDeclarationIndex *index, CfStr header, const char *dir, unsigned depth);
static void index_system_header(VDeclarationIndex *index, CfStr header, unsigned depth);

static bool index_file(VDeclarationIndex *index, const char *path, unsigned depth) {
    char canonical[PATH_MAX];
    if (!realpath(path, canonical)) return false;
    if (cf_names_find(&index->paths, 0, cf_str_cstr(canonical)) != UINT32_MAX) return true;
    char *text = cf_load_source_owned(canonical);
    if (!text) return false;
    char *key = strdup(canonical);
    if (!key) cf_die(0, "V: cannot index C header path");
    cf_names_add(&index->paths, 0, key, 0);
    index_declarations(index, text);
    const char *cursor = text;
    char *slash = strrchr(canonical, '/');
    if (slash) slash[1] = 0;
    CfStr header;
    bool system;
    while (index->declared.count < index->wanted.count && depth < 32 && next_include(&cursor, &header, &system))
        index_include(index, header, system ? NULL : canonical, depth + 1);
    free(text);
    return true;
}

static void index_include(VDeclarationIndex *index, CfStr header, const char *dir, unsigned depth) {
    char path[PATH_MAX];
    if (!header.len || header.len >= sizeof(path)) return;
    if (*header.ptr == '/') {
        cf_str_terminate(path, header);
        index_file(index, path, depth);
        return;
    }
    /* Project headers take precedence over the standard definitions. */
    for (size_t d = dir ? 0 : 1; d <= g_cf.inc_dir_count; d++)
        if (include_candidate(path, dir, d, header) && index_file(index, path, depth)) return;
    /* Match the -I paths passed to the C compiler by V #flag directives. */
    size_t count;
    char *const *flags = v_source_cflags(&count);
    for (size_t i = 0; i < count; i++) {
        if (strncmp(flags[i], "-I", 2)) continue;
        int n = snprintf(path, sizeof(path), "%s/%.*s", flags[i] + 2, CF_STR_FMT(header));
        if (n >= 0 && n < PATH_MAX && index_file(index, path, depth)) return;
    }
    uint32_t known = cf_names_find(&index->headers, 0, header);
    if (known != UINT32_MAX) {
        index->included[known] = true;
        enable_header(index, known);
        return;
    }
    index_system_header(index, header, depth);
}

static void index_system_header(VDeclarationIndex *index, CfStr header, unsigned depth) {
    char path[PATH_MAX];
#ifdef __APPLE__
    const char *sdk = cf_safe_getenv("SDKROOT");
    if (!sdk || !*sdk) sdk = "/Library/Developer/CommandLineTools/SDKs/MacOSX.sdk";
    if (snprintf(path, sizeof(path), "%s/usr/include/%.*s", sdk, CF_STR_FMT(header)) < (int)sizeof(path) &&
        index_file(index, path, depth)) return;
#endif
    static const char *const roots[] = {
        "/usr/include/", "/usr/include/x86_64-linux-gnu/",
        "/usr/include/aarch64-linux-gnu/", "/usr/include/arm-linux-gnueabihf/",
    };
    for (size_t i = 0; i < sizeof(roots) / sizeof(roots[0]); i++)
        if (include_candidate(path, roots[i], 0, header) && index_file(index, path, depth)) return;
}

static void index_module(VDeclarationIndex *index, uint16_t module, bool shadowed) {
    for (uint32_t link = bridge_lists[module].head; link; link = bridges.data[link - 1].next) {
        const VBridge *b = &bridges.data[link - 1];
        if (!b->constant && !*b->initializer) cf_names_add(&index->wanted, 0, b->name, link - 1);
    }
    if (!index->wanted.count) return;
    for (size_t i = 0; i < V_HEADER_COUNT; i++) {
        const VHeaderSpec *header = &bridge_headers[i];
        cf_names_add(&index->headers, 0, header->path, (uint32_t)i);
        if (header->scope == V_BASE_HEADER || (!shadowed && (header->scope == V_HOST_HEADER ||
            (header->scope == V_POSIX_HEADER && !cf_target_windows())))) enable_header(index, i);
    }
    for (uint32_t link = directive_lists[module].head; link; link = directives.data[link - 1].next) {
        if (index->declared.count == index->wanted.count) return;
        const VDirective *d = &directives.data[link - 1];
        if (d->kind == V_DEFINE) {
            const char *p = d->text;
            while (*p == ' ' || *p == '\t') p++;
            const char *start = p;
            while (v_name_char((unsigned char)*p)) p++;
            index_name(index, cf_str_between(start, p));
        } else if (d->kind == V_INSERT) {
            index_file(index, d->text, 0);
        } else {
            index_include(index, cf_str_cstr(d->text), d->kind == V_QUOTED_HEADER ? "" : NULL, 0);
        }
    }
    /* An explicit standard include can also supply platform extensions.
     * Resolve misses once per header, never once per bridge. */
    for (size_t i = 0; i < V_HEADER_COUNT && index->declared.count < index->wanted.count; i++)
        if (index->included[i]) index_system_header(index, cf_str_cstr(bridge_headers[i].path), 0);
}

static void free_index(VDeclarationIndex *index) {
    for (size_t i = 0; i < index->paths.capacity; i++) free((void *)index->paths.slots[i].name);
    cf_names_free(&index->paths);
    cf_names_free(&index->headers);
    cf_names_free(&index->declared);
    cf_names_free(&index->wanted);
}

static bool write_bridge(FILE *out, const VBridge *bridge, const CfNames *declared) {
    const ExternFn *external = &g_cf.externs[bridge->external];
    char result_name[V_BRIDGE_TYPE_NAME];
    const char *result = bridge_type(external->ret_type, result_name);
    if (!result) return false;
    bool environment = !cf_target_windows() && bridge->constant && !bridge->address && external->ret_type.ptr_depth &&
                       !strcmp(bridge->name, "environ");
    if (environment)
        fputs("\n#ifdef __APPLE__\n#include <crt_externs.h>\n#define CFABRIC_V_ENVIRON (*_NSGetEnviron())\n"
              "#else\nextern char **environ;\n#define CFABRIC_V_ENVIRON environ\n#endif\n", out);
    if (*bridge->initializer)
        fprintf(out, "\nstatic %s%s %s_storage = %s;\n", bridge->c_typedef ? "" : "struct ",
                bridge->name, external->name, bridge->initializer);
    if (!bridge->constant && !*bridge->initializer &&
        cf_names_find(declared, 0, cf_str_cstr(bridge->name)) == UINT32_MAX) {
        /* Declared only in V (fn C.name): no header declares it. */
        fprintf(out, "\nextern %s %s(", result, bridge->name);
        if (!external->num_params) fputs("void", out);
        for (uint8_t i = 0; i < external->num_params; i++) {
            char name[V_BRIDGE_TYPE_NAME];
            const char *type = bridge_type(g_cf.param_types[external->param_offset + i], name);
            if (!type) return false;
            fprintf(out, "%s%s", i ? ", " : "", type);
        }
        fputs(");\n", out);
    }
    fprintf(out, "\n__attribute__((visibility(\"hidden\")))\n%s %s(", result, external->name);
    if (!external->num_params) fputs("void", out);
    for (uint8_t i = 0; i < external->num_params; i++) {
        char name[V_BRIDGE_TYPE_NAME];
        const char *type = bridge_type(g_cf.param_types[external->param_offset + i], name);
        if (!type) return false;
        fprintf(out, "%s%s a%u", i ? ", " : "", type, i);
    }
    fputs(") {\n    ", out);
    if (external->ret_type.base != TY_VOID || external->ret_type.ptr_depth)
        fprintf(out, "return (%s)", result);
    if (*bridge->initializer) return fprintf(out, "&%s_storage;\n}\n", external->name) >= 0;
    if (environment) return fputs("CFABRIC_V_ENVIRON;\n}\n#undef CFABRIC_V_ENVIRON\n", out) != EOF;
    if (bridge->address) return fprintf(out, "&(%s);\n}\n", bridge->name) >= 0;
    if (bridge->constant) return fprintf(out, "(%s);\n}\n", bridge->name) >= 0;
    fprintf(out, "%s(", bridge->name);
    for (uint8_t i = 0; i < external->num_params; i++) {
        if (i) fputs(", ", out);
        if (bridge->arguments && bridge->arguments[i][0]) fputs(bridge->arguments[i], out);
        else fprintf(out, "a%u", i);
    }
    return fputs(");\n}\n", out) != EOF;
}

static bool write_insert(FILE *out, const char *path) {
    char *source = cf_load_source_owned(path);
    if (!source) return false;
    bool ok = fputs(source, out) != EOF && fputc('\n', out) != EOF;
    free(source);
    return ok;
}

/* AUDIT[ORANGE] V-17 (source): Vinix heuristic detects freestanding SDK solely via access(pthread.h) */
static bool hosted_headers_shadowed(void) {
    for (size_t i = 0; i < g_cf.inc_dir_count; i++) {
        char path[PATH_MAX];
        if (snprintf(path, sizeof(path), "%s/pthread.h", g_cf.inc_dirs[i]) < (int)sizeof(path) &&
            access(path, F_OK) == 0)
            return true;
    }
    return false;
}

static bool standard_headers(FILE *out) {
    bool shadowed = hosted_headers_shadowed();
    fputs("#include <stdint.h>\n", out);
    for (size_t i = 0; i < V_HEADER_COUNT; i++) {
        VHeaderScope scope = bridge_headers[i].scope;
        if (scope == V_BASE_HEADER || (!shadowed && scope == V_HOST_HEADER))
            fprintf(out, "#include <%s>\n", bridge_headers[i].path);
    }
    fputs("typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32; typedef uint64_t u64;\n"
          "typedef int8_t i8; typedef int16_t i16; typedef int32_t i32; typedef int64_t i64;\n", out);
    if (!shadowed) {
        fputs("#ifndef _WIN32\n", out);
        for (size_t i = 0; i < V_HEADER_COUNT; i++)
            if (bridge_headers[i].scope == V_POSIX_HEADER)
                fprintf(out, "#include <%s>\n", bridge_headers[i].path);
        fputs("#endif\n", out);
    }
    return shadowed;
}

static bool write_directives(FILE *out, uint16_t id) {
    for (uint32_t link = directive_lists[id].head; link; ) {
        const VDirective *directive = &directives.data[link - 1];
        link = directive->next;
        switch (directive->kind) {
        case V_DEFINE: fprintf(out, "#define %s\n", directive->text); break;
        case V_SYSTEM_HEADER: fprintf(out, "#include <%s>\n", directive->text); break;
        case V_QUOTED_HEADER: fprintf(out, "#include \"%s\"\n", directive->text); break;
        case V_INSERT:
            if (!write_insert(out, directive->text)) return false;
            break;
        }
    }
    return !ferror(out);
}

bool v_write_header_bridges(FILE *out, size_t unit) {
    if (unit == unit_count) {
        for (unsigned i = 0; i < 2; i++) {
            const char *name = library_hooks[i];
            if (!*name) continue;
            fprintf(out, "__attribute__((visibility(\"hidden\"))) extern void %s(void);\n"
                         "__attribute__((%s)) static void hook_%u(void) { %s(); }\n",
                    name, i ? "destructor" : "constructor", i, name);
        }
        return !ferror(out);
    }
    uint16_t module = units[unit];
    bool shadowed = standard_headers(out);
    uint32_t first = bridge_lists[module].head;
    for (uint32_t link = first; link; link = bridges.data[link - 1].next) {
        if (!bridges.data[link - 1].initializer[0]) continue;
        fputs("#ifdef _WIN32\n#include <windows.h>\n#endif\n", out);
        break;
    }
    if (!write_directives(out, module)) return false;
    if (g_cf.fn_sig_count) {
        bool *used = calloc(g_cf.fn_sig_count + 1, sizeof(*used));
        if (!used) return false;
        for (uint32_t link = first; link; link = bridges.data[link - 1].next) {
            const ExternFn *external = &g_cf.externs[bridges.data[link - 1].external];
            used[external->ret_type.fn_sig] = true;
            for (uint8_t j = 0; j < external->num_params; j++)
                used[g_cf.param_types[external->param_offset + j].fn_sig] = true;
        }
        bool ok = true;
        for (uint32_t i = 1; ok && i <= g_cf.fn_sig_count; i++)
            if (used[i]) ok = write_callback_type(out, (uint16_t)i);
        free(used);
        if (!ok) return false;
    }
    VDeclarationIndex index = {0};
    index_module(&index, module, shadowed);
    bool ok = true;
    for (uint32_t link = first; ok && link; link = bridges.data[link - 1].next)
        ok = write_bridge(out, &bridges.data[link - 1], &index.declared);
    free_index(&index);
    return ok && !ferror(out);
}

typedef struct {
    const uint16_t *files;
    size_t file_count;
    CfStr name;
    const char *prefix;
    VCLayoutField *fields;
    size_t count;
    uint32_t *size, *alignment;
} VCRecordProbe;

static bool write_c_layout(FILE *out, void *data) {
    const VCRecordProbe *probe = data;
    standard_headers(out);
    for (size_t i = 0; i < probe->file_count; i++)
        if (!write_directives(out, probe->files[i])) return false;
    if (fputs("#include <stddef.h>\n"
              "#define CF_U32(x) ((x)&255), (((x)>>8)&255), (((x)>>16)&255), (((x)>>24)&255)\n", out) == EOF ||
        !cf_c_probe_begin(out)) return false;
    fprintf(out, "\nCF_U32(sizeof(%s%.*s)),CF_U32(_Alignof(%s%.*s)),\n",
            probe->prefix, CF_STR_FMT(probe->name), probe->prefix, CF_STR_FMT(probe->name));
    for (size_t i = 0; i < probe->count; i++) {
        CfStr field = probe->fields[i].name;
        const char *prefix = probe->prefix;
        fprintf(out, "CF_U32(offsetof(%s%.*s,%.*s)),CF_U32(sizeof(((%s%.*s*)0)->%.*s)),\n",
                prefix, CF_STR_FMT(probe->name), CF_STR_FMT(field),
                prefix, CF_STR_FMT(probe->name), CF_STR_FMT(field));
    }
    return fputs("};\n", out) != EOF;
}

static bool read_c_layout(FILE *in, void *data) {
    VCRecordProbe *probe = data;
    if (!cf_c_probe_u32(in, probe->size) || !cf_c_probe_u32(in, probe->alignment) ||
        !*probe->size || *probe->size > INT32_MAX || !*probe->alignment ||
        (*probe->alignment & (*probe->alignment - 1))) return false;
    for (size_t i = 0; i < probe->count; i++) {
        VCLayoutField *field = &probe->fields[i];
        uint32_t size;
        if (!cf_c_probe_u32(in, &field->offset) || !cf_c_probe_u32(in, &size) ||
            size != field->size || size > *probe->size || field->offset > *probe->size - size) return false;
    }
    return true;
}

bool v_probe_c_record(const uint16_t *files, size_t file_count, CfStr name, bool c_typedef, bool is_union, VCLayoutField *fields, size_t count,
                      uint32_t *size, uint32_t *alignment) {
    const char *prefix = c_typedef ? "" : is_union ? "union " : "struct ";
    VCRecordProbe probe = {files, file_count, name, prefix, fields, count, size, alignment};
    return cf_c_probe(&probe, write_c_layout, read_c_layout, v_compile_native_c);
}

typedef struct {
    const uint16_t *files;
    size_t count;
    VCInteger *values;
    size_t length;
} VCIntegerProbe;

static bool write_c_integer(FILE *out, void *data) {
    const VCIntegerProbe *probe = data;
    standard_headers(out);
    for (size_t i = 0; i < probe->count; i++)
        if (!write_directives(out, probe->files[i])) return false;
    if (!cf_c_probe_begin(out)) return false;
    for (size_t i = 0; i < probe->length; i++) {
        fprintf(out, "\n#define CFABRIC_V_PROBE_VALUE ((%.*s) | 0)\n", CF_STR_FMT(probe->values[i].name));
        for (unsigned shift = 0; shift < 64; shift += 8)
            fprintf(out, "(((uint64_t)CFABRIC_V_PROBE_VALUE >> %u) & 255),\n", shift);
        fputs("((__typeof__(CFABRIC_V_PROBE_VALUE))-1 > (__typeof__(CFABRIC_V_PROBE_VALUE))0),\n"
              "0,0,0,\n#undef CFABRIC_V_PROBE_VALUE\n", out);
    }
    return fputs("};\n", out) != EOF;
}

static bool read_c_integer(FILE *in, void *data) {
    VCIntegerProbe *probe = data;
    for (size_t i = 0; i < probe->length; i++) {
        uint32_t low, high, sign;
        if (!cf_c_probe_u32(in, &low) || !cf_c_probe_u32(in, &high) || !cf_c_probe_u32(in, &sign)) return false;
        probe->values[i].bits = (uint64_t)high << 32 | low;
        probe->values[i].is_unsigned = sign != 0;
    }
    return true;
}

bool v_probe_c_integers(const uint16_t *files, size_t count, VCInteger *values, size_t length) {
    for (size_t i = 0; i < count; i++) {
        if (!directive_lists[files[i]].head) continue;
        VCIntegerProbe probe = {files, count, values, length};
        return cf_c_probe(&probe, write_c_integer, read_c_integer, v_compile_native_c);
    }
    return false;
}

/* Textual fallback for C integer constants when the host-cc probe cannot
 * compile the headers (freestanding headers conflicting with the host C
 * library): scan the included headers for `#define NAME <int>` and enum
 * entries with plain integer values. */
static const char *scan_skip_ws_comments(const char *p, const char *end) {
    for (;;) {
        while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) p++;
        if (p + 1 < end && p[0] == '/' && p[1] == '/') {
            while (p < end && *p != '\n') p++;
            continue;
        }
        if (p + 1 < end && p[0] == '/' && p[1] == '*') {
            p += 2;
            while (p + 1 < end && !(p[0] == '*' && p[1] == '/')) p++;
            if (p + 1 < end) p += 2;
            continue;
        }
        return p;
    }
}

/* Earlier entries of the enum currently being scanned, for RHS references. */
static struct { CfStr name; int64_t value; bool uns; } scan_enum_seen[64];
static size_t scan_enum_seen_count;
/* #define NAME <expr> entries of the header being scanned, evaluated on
 * demand (TCP_WND expands to (4 * TCP_MSS) in lwIP's opt.h). */
typedef struct { CfStr name; const char *expr, *expr_end; } ScanDefine;
static ScanDefine scan_defines[256];
static size_t scan_define_count;

static bool scan_expr(const char **pp, const char *end, int64_t *out, bool *uns, int depth);

static bool scan_atom(const char **pp, const char *end, int64_t *out, bool *uns, int depth) {
    const char *p = scan_skip_ws_comments(*pp, end);
    if (depth > 16 || p >= end) return false;
    if (*p == '(') {
        p++;
        if (!scan_expr(&p, end, out, uns, depth + 1)) return false;
        p = scan_skip_ws_comments(p, end);
        if (p >= end || *p != ')') return false;
        *pp = p + 1;
        return true;
    }
    if (*p == '-' || *p == '+' || *p == '~') {
        char op = *p++;
        int64_t v; bool u;
        if (!scan_atom(&p, end, &v, &u, depth + 1)) return false;
        *out = op == '-' ? -v : op == '~' ? ~v : v;
        *uns = u && op != '-';
        *pp = p;
        return true;
    }
    if (isdigit((unsigned char)*p)) {
        uint64_t value = 0;
        bool any_u = false;
        if (p + 1 < end && p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
            p += 2;
            if (p >= end || !isxdigit((unsigned char)*p)) return false;
            while (p < end && isxdigit((unsigned char)*p)) {
                unsigned d = isdigit((unsigned char)*p) ? (unsigned)(*p - '0')
                             : (unsigned)((*p | 32) - 'a' + 10);
                value = value * 16 + d;
                p++;
            }
        } else {
            while (p < end && isdigit((unsigned char)*p)) { value = value * 10 + (unsigned)(*p - '0'); p++; }
        }
        while (p < end && (*p == 'u' || *p == 'U' || *p == 'l' || *p == 'L')) { if (*p == 'u' || *p == 'U') any_u = true; p++; }
        if (p < end && (isalnum((unsigned char)*p) || *p == '_')) return false;
        *out = (int64_t)value;
        *uns = any_u;
        *pp = p;
        return true;
    }
    if (isalpha((unsigned char)*p) || *p == '_') {
        const char *id = p;
        while (p < end && (isalnum((unsigned char)*p) || *p == '_')) p++;
        CfStr name = cf_str(id, (size_t)(p - id));
        /* INT32_C(x) / UINT64_C(x) style macro casts. */
        if (name.len > 2 && name.ptr[name.len - 1] == 'C' && name.ptr[name.len - 2] == '_' &&
            (name.ptr[0] == 'U' || name.ptr[0] == 'I')) {
            const char *lp = scan_skip_ws_comments(p, end);
            if (lp < end && *lp == '(') {
                lp++;
                if (!scan_expr(&lp, end, out, uns, depth + 1)) return false;
                lp = scan_skip_ws_comments(lp, end);
                if (lp >= end || *lp != ')') return false;
                *uns = name.ptr[0] == 'U';
                *pp = lp + 1;
                return true;
            }
        }
        for (size_t i = 0; i < scan_enum_seen_count; i++)
            if (cf_str_eq(scan_enum_seen[i].name, name)) {
                *out = scan_enum_seen[i].value; *uns = scan_enum_seen[i].uns; *pp = p; return true;
            }
        for (size_t i = 0; i < scan_define_count; i++) {
            if (!cf_str_eq(scan_defines[i].name, name)) continue;
            const char *dp = scan_defines[i].expr;
            int64_t dv; bool du;
            if (!scan_expr(&dp, scan_defines[i].expr_end, &dv, &du, depth + 1)) return false;
            *out = dv; *uns = du; *pp = p;
            return true;
        }
        static const struct { const char *name; uint64_t value; } limits[] = {
            {"UINT8_MAX", 0xff}, {"UINT16_MAX", 0xffff}, {"UINT32_MAX", 0xffffffffULL},
            {"UINT64_MAX", ~0ULL}, {"INT8_MAX", 127}, {"INT16_MAX", 32767},
            {"INT32_MAX", 2147483647}, {"INT64_MAX", 9223372036854775807ULL},
            {"INT8_MIN", (uint64_t)-128}, {"INT16_MIN", (uint64_t)-32768},
            {"INT32_MIN", (uint64_t)-2147483647LL - 1}, {"INT64_MIN", (uint64_t)INT64_MIN},
            {"INT_MAX", 2147483647}, {"INT_MIN", (uint64_t)-2147483647LL - 1},
            {"CHAR_BIT", 8}, {"SIZE_MAX", ~0ULL},
        };
        for (size_t i = 0; i < sizeof(limits) / sizeof(limits[0]); i++)
            if (cf_str_eq(name, cf_str_cstr(limits[i].name))) {
                *out = (int64_t)limits[i].value; *uns = limits[i].value > (uint64_t)INT64_MAX; *pp = p; return true;
            }
        return false;
    }
    return false;
}

/* AUDIT[RED] V-06 (source): textual C macro fallback has no operator precedence and ignores #if */
static bool scan_expr(const char **pp, const char *end, int64_t *out, bool *uns, int depth) {
    const char *p = *pp;
    int64_t left; bool lu;
    if (!scan_atom(&p, end, &left, &lu, depth)) return false;
    bool any_u = lu;
    for (;;) {
        const char *save = p;
        p = scan_skip_ws_comments(p, end);
        char op = 0;
        int oplen = 1;
        if (p < end && p[0] == '<' && p + 1 < end && p[1] == '<') { op = '<'; oplen = 2; }
        else if (p < end && p[0] == '>' && p + 1 < end && p[1] == '>') { op = '>'; oplen = 2; }
        else if (p < end && strchr("+-*/%|&^", *p)) {
            if ((*p == '|' || *p == '&') && p + 1 < end && p[1] == *p) break; /* || && */
            op = *p;
        }
        if (!op) { p = save; break; }
        if (op == '<' || op == '>') {
            /* Only shifts continue at this level; others stop the expr. */
            if (oplen != 2) { p = save; break; }
        }
        p += oplen;
        int64_t right; bool ru;
        if (!scan_atom(&p, end, &right, &ru, depth + 1)) return false;
        any_u = any_u || ru;
        switch (op) {
        case '+': left = (int64_t)((uint64_t)left + (uint64_t)right); break;
        case '-': left = (int64_t)((uint64_t)left - (uint64_t)right); break;
        case '*': left = (int64_t)((uint64_t)left * (uint64_t)right); break;
        case '/': if (!right) return false; left = left / right; break;
        case '%': if (!right) return false; left = left % right; break;
        case '|': left = left | right; break;
        case '&': left = left & right; break;
        case '^': left = left ^ right; break;
        case '<': left = (int64_t)((uint64_t)left << (right & 63)); break;
        case '>': left = left >> (right & 63); break;
        default: return false;
        }
    }
    *out = left;
    *uns = any_u;
    *pp = p;
    return true;
}

static bool scan_int_literal(const char **pp, const char *end, int64_t *out, bool *uns) {
    return scan_expr(pp, end, out, uns, 0);
}

static bool scan_header_integer(const char *text, CfStr name, uint64_t *bits, bool *is_unsigned) {
    const char *p = text, *end = text + strlen(text);
    /* Collect object-like #defines for evaluator lookups. */
    scan_define_count = 0;
    for (const char *line = p; line < end; ) {
        const char *eol = memchr(line, '\n', (size_t)(end - line));
        const char *le = eol ? eol : end;
        const char *q = line;
        while (q < le && (*q == ' ' || *q == '\t' || *q == '\r')) q++;
        if (CF_STR_PREFIX_LIT(q, (size_t)(le - q), "#define") && (q[7] == ' ' || q[7] == '\t')) {
            q += 7;
            while (q < le && (*q == ' ' || *q == '\t')) q++;
            const char *id = q;
            while (q < le && (isalnum((unsigned char)*q) || *q == '_')) q++;
            if (q > id && q < le && *q != '(' && scan_define_count < sizeof(scan_defines) / sizeof(scan_defines[0])) {
                size_t name_len = (size_t)(q - id);
                while (q < le && (*q == ' ' || *q == '\t')) q++;
                scan_defines[scan_define_count++] = (ScanDefine){cf_str(id, name_len), q, le};
            }
        }
        line = eol ? eol + 1 : end;
    }
    /* #define NAME <int> at line starts. */
    for (const char *line = p; line < end; ) {
        const char *eol = memchr(line, '\n', (size_t)(end - line));
        const char *le = eol ? eol : end;
        const char *q = line;
        while (q < le && (*q == ' ' || *q == '\t' || *q == '\r')) q++;
        if (CF_STR_PREFIX_LIT(q, (size_t)(le - q), "#define") && (q[7] == ' ' || q[7] == '\t')) {
            q += 7;
            while (q < le && (*q == ' ' || *q == '\t')) q++;
            const char *id = q;
            while (q < le && (isalnum((unsigned char)*q) || *q == '_')) q++;
            if (cf_str_eq(cf_str(id, (size_t)(q - id)), name) && q < le && *q != '(') {
                int64_t value; bool uns;
                const char *vp = q;
                if (scan_int_literal(&vp, le, &value, &uns)) {
                    vp = scan_skip_ws_comments(vp, le);
                    if (vp >= le) {
                        *bits = (uint64_t)value;
                        *is_unsigned = uns || value > INT32_MAX;
                        return true;
                    }
                }
            }
        }
        line = eol ? eol + 1 : end;
    }
    /* Enum entries with plain integer values. */
    p = text;
    while (p < end) {
        if (!(isalpha((unsigned char)*p) || *p == '_')) { p++; continue; }
        const char *id = p;
        while (p < end && (isalnum((unsigned char)*p) || *p == '_')) p++;
        if (!cf_str_eq(cf_str(id, (size_t)(p - id)), CF_STR_LIT("enum"))) continue;
        const char *q = scan_skip_ws_comments(p, end);
        if (q < end && (isalpha((unsigned char)*q) || *q == '_')) {
            while (q < end && (isalnum((unsigned char)*q) || *q == '_')) q++;
            q = scan_skip_ws_comments(q, end);
        }
        if (q >= end || *q != '{') continue;
        q++;
        scan_enum_seen_count = 0;
        int64_t next_value = 0;
        bool first = true;
        for (;;) {
            q = scan_skip_ws_comments(q, end);
            if (q >= end) break;
            if (*q == '#') { while (q < end && *q != '\n') q++; continue; } /* #if-guarded entries */
            if (*q == '}') { q++; break; }
            if (*q == ',') { q++; continue; }
            if (!(isalpha((unsigned char)*q) || *q == '_')) break;
            const char *eid = q;
            while (q < end && (isalnum((unsigned char)*q) || *q == '_')) q++;
            CfStr entry = cf_str(eid, (size_t)(q - eid));
            q = scan_skip_ws_comments(q, end);
            int64_t value;
            bool uns = false, known = true;
            if (q < end && *q == '=') {
                q++;
                known = scan_int_literal(&q, end, &value, &uns);
                if (!known && cf_str_eq(entry, name)) return false;
            } else value = first ? 0 : next_value;
            if (known && scan_enum_seen_count < sizeof(scan_enum_seen) / sizeof(scan_enum_seen[0])) {
                scan_enum_seen[scan_enum_seen_count].name = entry;
                scan_enum_seen[scan_enum_seen_count].value = value;
                scan_enum_seen[scan_enum_seen_count].uns = uns;
                scan_enum_seen_count++;
            }
            if (known && cf_str_eq(entry, name)) {
                *bits = (uint64_t)value;
                *is_unsigned = uns || value > INT32_MAX || value < INT32_MIN;
                if (value < 0) *is_unsigned = uns;
                return true;
            }
            if (known) next_value = value + 1;
            first = false;
            q = scan_skip_ws_comments(q, end);
            if (q < end && *q == ',') q++;
        }
        p = q;
    }
    return false;
}

static bool scan_header_file_depth(const char *path, CfStr name, uint64_t *bits, bool *is_unsigned, unsigned depth);

static bool scan_included_headers(const char *text, const char *dir, CfStr name,
                                  uint64_t *bits, bool *is_unsigned, unsigned depth) {
    if (depth > 8) return false;
    CfStr header;
    bool system;
    while (next_include(&text, &header, &system)) {
        char cand[PATH_MAX];
        for (size_t d = 0; d <= g_cf.inc_dir_count; d++) {
            if (include_candidate(cand, dir, d, header) &&
                scan_header_file_depth(cand, name, bits, is_unsigned, depth + 1)) return true;
        }
    }
    return false;
}

static bool scan_header_file_depth(const char *path, CfStr name, uint64_t *bits, bool *is_unsigned, unsigned depth) {
    /* AUDIT[RED] V-07 (source): raw fopen() bypasses --safe read-path policy when scanning C headers */
    FILE *in = fopen(path, "rb");
    if (!in) return false;
    size_t cap = 1 << 16, len = 0;
    char *text = malloc(cap);
    if (!text) { fclose(in); return false; }
    for (;;) {
        if (len + 4096 + 1 > cap) {
            cap *= 2;
            char *grown = realloc(text, cap);
            if (!grown) { free(text); fclose(in); return false; }
            text = grown;
        }
        size_t got = fread(text + len, 1, 4096, in);
        len += got;
        if (got < 4096) break;
    }
    fclose(in);
    text[len] = 0;
    bool found = scan_header_integer(text, name, bits, is_unsigned);
    if (!found) {
        char dir[PATH_MAX];
        const char *slash = strrchr(path, '/');
        if (slash && (size_t)(slash - path) + 2 < sizeof(dir)) {
            size_t dlen = (size_t)(slash - path) + 1;
            memcpy(dir, path, dlen);
            dir[dlen] = 0;
            found = scan_included_headers(text, dir, name, bits, is_unsigned, depth);
        }
    }
    free(text);
    return found;
}

static bool scan_header_file(const char *path, CfStr name, uint64_t *bits, bool *is_unsigned) {
    return scan_header_file_depth(path, name, bits, is_unsigned, 0);
}

bool v_probe_c_integer(const VProgram *program, const uint16_t *files, size_t count, CfStr name, uint64_t *bits, bool *is_unsigned) {
    VCInteger value = {.name = name};
    if (v_probe_c_integers(files, count, &value, 1)) {
        *bits = value.bits;
        *is_unsigned = value.is_unsigned;
        return true;
    }
    /* Probe failed (e.g. freestanding headers clash with the host C
     * library): scan the included headers textually for the constant. */
    for (size_t i = 0; i < count; i++) {
        for (uint32_t link = directive_lists[files[i]].head; link; ) {
            const VDirective *directive = &directives.data[link - 1];
            link = directive->next;
            if (directive->kind != V_QUOTED_HEADER && directive->kind != V_SYSTEM_HEADER &&
                directive->kind != V_INSERT)
                continue;
            char path[PATH_MAX];
            bool quoted = directive->kind != V_SYSTEM_HEADER;
            const char *vpath = program ? program->files[files[i]].path : NULL;
            if (quoted && vpath) {
                const char *slash = strrchr(vpath, '/');
                size_t dirlen = slash ? (size_t)(slash - vpath) : 0;
                if (dirlen && dirlen + 1 + strlen(directive->text) < sizeof(path)) {
                    memcpy(path, vpath, dirlen);
                    path[dirlen] = '/';
                    strcpy(path + dirlen + 1, directive->text);
                    if (scan_header_file(path, name, bits, is_unsigned)) return true;
                }
            }
            for (size_t d = 0; d < g_cf.inc_dir_count; d++) {
                if (snprintf(path, sizeof(path), "%s/%s", g_cf.inc_dirs[d], directive->text) >= (int)sizeof(path)) continue;
                if (scan_header_file(path, name, bits, is_unsigned)) return true;
            }
            if (!quoted && snprintf(path, sizeof(path), "/usr/include/%s", directive->text) < (int)sizeof(path) &&
                scan_header_file(path, name, bits, is_unsigned))
                return true;
        }
    }
    return false;
}
