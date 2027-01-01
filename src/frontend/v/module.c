#include "frontend/frontend.h"
#include "cf_str.h"
#include "policy.h"
#include "cfabric_ir.h"
#include "cf_vec.h"
#include "module.h"
#include "util.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <spawn.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

extern char **environ;

static bool suffix(const char *text, const char *end) {
    size_t length = strlen(text), tail = strlen(end);
    return length >= tail && !strcmp(text + length - tail, end);
}

static bool directory(const char *path) {
    struct stat status;
    return stat(path, &status) == 0 && S_ISDIR(status.st_mode);
}

static bool regular_file(const char *path) {
    struct stat status;
    return stat(path, &status) == 0 && S_ISREG(status.st_mode);
}

static bool same_file(const char *path, const struct stat *other) {
    struct stat status;
    return path && stat(path, &status) == 0 &&
           status.st_dev == other->st_dev && status.st_ino == other->st_ino;
}

bool v_is_source_directory(const char *path) {
    if (!path || !directory(path)) return false;
    DIR *dir = opendir(path);
    if (!dir) return false;
    bool found = false;
    struct dirent *entry;
    while ((entry = readdir(dir))) {
        if (entry->d_name[0] == '.' || !suffix(entry->d_name, ".v")) continue;
        found = true;
        break;
    }
    closedir(dir);
    return found;
}

const char *v_host_platform(void) {
#if defined(__ANDROID__)
    return "android";
#elif defined(__APPLE__)
    return "macos";
#elif defined(_WIN32)
    return "windows";
#elif defined(__FreeBSD__)
    return "freebsd";
#elif defined(__OpenBSD__)
    return "openbsd";
#elif defined(__NetBSD__)
    return "netbsd";
#elif defined(__DragonFly__)
    return "dragonfly";
#else
    return "linux";
#endif
}

const char *v_target_platform(void) {
    if (g_cf.target_arch == ARCH_WASM) return "wasm32";
    if (g_cf.target_platform) return g_cf.target_platform;
    if (cf_target_dos32()) return "msdos";
    if (cf_target_windows()) return "windows";
    if (g_cf.target_os == HOST_OS) return v_host_platform();
    return g_cf.target_os == CF_OS_DARWIN ? "macos" : "linux";
}

static const char *const platform_names[] = {
    "linux", "macos", "windows", "android", "termux", "ios", "freebsd", "openbsd",
    "netbsd", "dragonfly", "solaris", "qnx", "haiku", "serenity", "vinix", "wasm32_emscripten",
    "msdos",
};

int v_platform_match(CfStr name) {
    for (size_t i = 0; i < sizeof(platform_names) / sizeof(*platform_names); i++)
        if (cf_str_eq(name, cf_str_cstr(platform_names[i]))) return !strcmp(v_target_platform(), platform_names[i]);
    return -1;
}

bool v_target_bsd(void) {
    const char *target = v_target_platform();
    return !strcmp(target, "macos") || !strcmp(target, "freebsd") || !strcmp(target, "openbsd") ||
           !strcmp(target, "netbsd") || !strcmp(target, "dragonfly");
}

bool v_is_c_file(const char *path) {
    return path && suffix(path, ".c.v");
}

static CfStr source_stem(const char *name) {
    return cf_str(name, strlen(name) - (v_is_c_file(name) ? 4 : 2));
}

static size_t arch_suffix(CfStr stem, int *arch) {
    static const struct { CfStr name; int arch; } names[] = {
        {CF_STR_INIT("arm64"), ARCH_ARM64}, {CF_STR_INIT("aarch64"), ARCH_ARM64},
        {CF_STR_INIT("amd64"), ARCH_X64}, {CF_STR_INIT("x64"), ARCH_X64}, {CF_STR_INIT("x86_64"), ARCH_X64},
        {CF_STR_INIT("x86"), -1}, {CF_STR_INIT("i386"), -1}, {CF_STR_INIT("i486"), -1},
        {CF_STR_INIT("i586"), -1}, {CF_STR_INIT("i686"), -1}, {CF_STR_INIT("x32"), -1},
        {CF_STR_INIT("x86_32"), -1}, {CF_STR_INIT("ia-32"), -1}, {CF_STR_INIT("ia32"), -1},
        {CF_STR_INIT("arm32"), -1}, {CF_STR_INIT("rv32"), ARCH_RV32}, {CF_STR_INIT("riscv32"), ARCH_RV32},
        {CF_STR_INIT("rv64"), ARCH_RV64}, {CF_STR_INIT("riscv64"), ARCH_RV64}, {CF_STR_INIT("ppc"), -1},
        {CF_STR_INIT("ppc64"), -1}, {CF_STR_INIT("ppc64le"), -1}, {CF_STR_INIT("s390x"), -1},
        {CF_STR_INIT("loongarch64"), -1}, {CF_STR_INIT("sparc64"), -1}, {CF_STR_INIT("wasm32"), ARCH_WASM},
    };
    for (size_t i = 0; i < sizeof(names) / sizeof(*names); i++) {
        size_t len = names[i].name.len;
        if (stem.len <= len) continue;
        const char *marker = stem.ptr + stem.len - len - 1;
        if ((*marker == '.' || *marker == '_') && cf_str_eq(cf_str(marker + 1, len), names[i].name)) {
            *arch = names[i].arch;
            return len + 1;
        }
    }
    return 0;
}

bool v_is_test_file(const char *path) {
    if (!path || !suffix(path, ".v")) return false;
    const char *name = strrchr(path, '/');
    CfStr stem = source_stem(name ? name + 1 : path);
    int arch;
    size_t tail = arch_suffix(stem, &arch);
    if (tail && stem.ptr[stem.len - tail] == '.') stem.len -= tail;
    static const char test[] = "_test";
    return stem.len >= sizeof(test) - 1 &&
           !memcmp(stem.ptr + stem.len - (sizeof(test) - 1), test, sizeof(test) - 1);
}

static int source_rank(const char *path, CfStr *family) {
    *family = source_stem(path);
    int arch;
    size_t tail = arch_suffix(*family, &arch);
    bool specialized = tail && family->ptr[family->len - tail] == '.';
    if (specialized) family->len -= tail;
    return v_is_c_file(path) ? 2 : specialized;
}

bool v_source_override(const char *common, const char *specialized) {
    if (!common || !specialized || !suffix(common, ".v") || !suffix(specialized, ".v")) return false;
    CfStr common_family, specialized_family;
    int common_rank = source_rank(common, &common_family);
    int specialized_rank = source_rank(specialized, &specialized_family);
    return common_rank < specialized_rank && cf_str_eq(common_family, specialized_family);
}

bool v_has_define(CfStr name, bool builtin) {
    /* V selects its V3 implementations only while loading builtin. */
    if (builtin && cf_str_eq(name, CF_STR_LIT("v3_backend"))) return true;
    if (cf_str_eq(name, CF_STR_LIT("new_int"))) return true;
    /* Builtin code uses our native allocation rules without V's thread-local hooks. */
    if (cf_str_eq(name, CF_STR_LIT("no_builtin_arena"))) return true;
    for (uint32_t i = 0; i < g_cf.cli_def_count; i++)
        if (cf_str_eq(name, cf_str_cstr(g_cf.cli_defs_name[i]))) return true;
    return false;
}

static const char *define_marker(const char *name, bool *negated) {
    const char *marker = strstr(name, "_notd_");
    *negated = marker != NULL;
    return marker ? marker : strstr(name, "_d_");
}

static const char *match_platform_suffix(CfStr stem, const char *const *platforms, size_t count) {
    for (size_t i = 0; i < count; i++) {
        size_t length = strlen(platforms[i]);
        if (stem.len > length && stem.ptr[stem.len - length - 1] == '_' &&
            !memcmp(stem.ptr + stem.len - length, platforms[i], length)) return platforms[i];
    }
    return NULL;
}

static const char *platform_suffix(CfStr stem) {
    static const char *const aliases[] = {"android_outside_termux", "darwin", "nix", "bsd"};
    const char *alias = match_platform_suffix(stem, aliases, sizeof(aliases) / sizeof(*aliases));
    return alias ? alias : match_platform_suffix(stem, platform_names, sizeof(platform_names) / sizeof(*platform_names));
}

static bool module_file(const char *name, bool builtin) {
    if (*name == '.' || !suffix(name, ".v") || strstr(name, "_test.") ||
        suffix(name, ".js.v") || suffix(name, ".wasm.v") || suffix(name, ".native.v")) return false;
    CfStr stem = source_stem(name);
    int arch;
    size_t tail = arch_suffix(stem, &arch);
    if (tail) {
        if (arch < 0 || (unsigned)arch != (unsigned)g_cf.target_arch) return false;
        stem.len -= tail;
    }
    bool negated;
    const char *marker = define_marker(name, &negated);
    if (marker) {
        const char *feature = marker + (negated ? sizeof("_notd_") - 1 : sizeof("_d_") - 1);
        const char *end = stem.ptr + stem.len;
        if (feature >= end) return negated;
        return v_has_define(cf_str_between(feature, end), builtin) != negated;
    }
    const char *required = platform_suffix(stem);
    if (!required) return true;
    const char *target = v_target_platform();
    if (!strcmp(required, "nix")) return strcmp(target, "windows") != 0 && g_cf.target_arch != ARCH_WASM;
    if (!strcmp(required, "bsd")) return v_target_bsd();
    if (!strcmp(required, "darwin")) required = "macos";
    if (!strcmp(required, "android_outside_termux")) required = "android";
    return !strcmp(required, target);
}

static char *duplicate(const char *s) {
    char *copy = strdup(s);
    if (!copy) cf_die(0, "V: cannot allocate source text or path");
    return copy;
}

static void join_path(char result[PATH_MAX], const char *base, const char *name) {
    int n = snprintf(result, PATH_MAX, "%s%s%s", base, base[strlen(base) - 1] == '/' ? "" : "/", name);
    if (n < 0 || n >= PATH_MAX) cf_die(0, "V: module path is too long");
}

static void parent(char *path) {
    char *last = strrchr(path, '/');
    if (last == path) path[1] = '\0';
    else *last = '\0';
}

static bool find_project_root(char root[PATH_MAX], const char *entry_directory) {
    strcpy(root, entry_directory);
    char current[PATH_MAX];
    strcpy(current, entry_directory);
    for (;;) {
        char marker[PATH_MAX];
        join_path(marker, current, "v.mod");
        if (regular_file(marker)) {
            strcpy(root, current);
            return true;
        }
        if (!strcmp(current, "/")) return false;
        parent(current);
    }
}

void v_module_root(const VProgram *program, uint16_t file, char root[PATH_MAX]) {
    uint16_t module = program->files[file].module;
    if (module == V_BUILTIN_NAMESPACE) {
        strcpy(root, program->vlib_project_root);
    } else if (!module || !find_project_root(root, program->modules[module].directory)) {
        strcpy(root, program->root);
    }
}

uint32_t v_location_literal(const VFile *file, VToken token) {
    char text[PATH_MAX];
    if (token.kind == V_CT_LINE) {
        snprintf(text, sizeof(text), "%d", token.line);
    } else {
        if (!file->path) cf_die(token.line, "V: @FILE and @DIR require a source file");
        if (!realpath(file->path, text)) cf_die(token.line, "V: cannot locate source file '%s'", file->path);
        if (token.kind == V_CT_DIR) parent(text);
    }
    return v_store_string_text(cf_str_cstr(text), token.line);
}

uint32_t v_manifest_literal(VProgram *program, uint16_t file_id, int line) {
    VFile *file = &program->files[file_id];
    if (file->manifest_literal) return file->manifest_literal - 1;
    char directory[PATH_MAX], root[PATH_MAX], manifest[PATH_MAX];
    if (file->path) {
        if (!realpath(file->path, directory)) cf_die(line, "V: cannot locate source file '%s'", file->path);
        parent(directory);
    } else {
        strcpy(directory, program->root);
    }
    find_project_root(root, directory);
    join_path(manifest, root, "v.mod");
    for (size_t i = 0; i < program->manifest_count; i++) {
        const VManifestLiteral *entry = &program->manifests[i];
        if (strcmp(entry->path, manifest)) continue;
        file->manifest_literal = entry->offset + 1;
        return entry->offset;
    }
    if (!regular_file(manifest)) cf_die(line, "V: @VMOD_FILE requires a v.mod file");
    char *text = cf_load_source_owned(manifest);
    if (!text) cf_die(line, "V: cannot read module manifest '%s'", manifest);
    uint32_t offset = cf_store_literal(text, strlen(text) + 1);
    free(text);
    VManifestLiteral *data = cf_vec_reserve(program->manifests, &program->manifest_capacity,
                                             program->manifest_count + 1, sizeof(*data));
    if (!data) cf_die(line, "V: cannot allocate embedded module manifests");
    program->manifests = data;
    data[program->manifest_count++] = (VManifestLiteral){duplicate(manifest), offset};
    file->manifest_literal = offset + 1;
    return offset;
}

/* A V checkout keeps vlib beside the compiler. Follow installation symlinks,
 * but let launch scripts and nonstandard layouts report their own VROOT. */
static bool installed_vroot(char root[PATH_MAX]) {
    if (!cf_find_executable("v", root)) return false;
    FILE *file = fopen(root, "rb");
    if (!file) return false;
    int first = fgetc(file);
    fclose(file);
    if (first == EOF || first == '#') return false;
    parent(root);
    char builtin[PATH_MAX];
    int n = snprintf(builtin, sizeof(builtin), "%s/vlib/builtin/builtin.v", root);
    return n > 0 && (size_t)n < sizeof(builtin) && regular_file(builtin);
}

static bool query_vroot(char root[PATH_MAX]) {
    int fd[2];
    if (pipe(fd) != 0) return false;
    posix_spawn_file_actions_t actions;
    int error = posix_spawn_file_actions_init(&actions);
    pid_t pid;
    if (!error) {
        error = posix_spawn_file_actions_addclose(&actions, fd[0]);
        if (!error) error = posix_spawn_file_actions_adddup2(&actions, fd[1], STDOUT_FILENO);
        if (!error && fd[1] != STDOUT_FILENO) error = posix_spawn_file_actions_addclose(&actions, fd[1]);
        if (!error) error = posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
        char *const args[] = {"v", "env", "VROOT", NULL};
        if (!error) error = posix_spawnp(&pid, args[0], &actions, NULL, args, environ);
        posix_spawn_file_actions_destroy(&actions);
    }
    close(fd[1]);
    if (error) {
        close(fd[0]);
        return false;
    }

    size_t length = 0;
    ssize_t n = 0;
    while (length < PATH_MAX) {
        n = read(fd[0], root + length, PATH_MAX - length);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        length += (size_t)n;
    }
    close(fd[0]);
    if (!cf_wait_child(pid) || n < 0 || length == PATH_MAX) return false;
    while (length && (root[length - 1] == '\n' || root[length - 1] == '\r')) length--;
    if (!length || memchr(root, '\n', length) || memchr(root, '\r', length) || memchr(root, '\0', length))
        return false;
    root[length] = '\0';
    return true;
}

static void discover_vlib(VProgram *program) {
    if (program->vlib_checked) return;
    program->vlib_checked = true;
    if (cf_safe_enabled()) return;   /* no env/PATH probing for a vlib root */
    const char *vlib = cf_safe_getenv("VLIBROOT");
    if (vlib && *vlib) {
        if (strlen(vlib) >= sizeof(program->vlib)) cf_die(0, "V: VLIBROOT path is too long");
        strcpy(program->vlib, vlib);
        char absolute[PATH_MAX];
        if (realpath(vlib, absolute)) {
            parent(absolute);
            find_project_root(program->vlib_project_root, absolute);
        }
        return;
    }
    const char *vroot = cf_safe_getenv("VROOT");
    char detected[PATH_MAX];
    if (!vroot || !*vroot) {
        if (!installed_vroot(detected) && !query_vroot(detected)) return;
        vroot = detected;
    }
    join_path(program->vlib, vroot, "vlib");
    strcpy(program->vlib_project_root, vroot);
}

const char *v_library_root(VProgram *program) {
    discover_vlib(program);
    return program->vlib_project_root;
}

static bool take(VLexer *lex, int kind) {
    if (lex->token.kind != kind) return false;
    v_advance(lex);
    return true;
}

static VToken expect(VLexer *lex, int kind, const char *what) {
    VToken token = lex->token;
    if (!take(lex, kind)) cf_die(token.line, "V: expected %s", what);
    return token;
}

/* A module can point at its implementation beneath v.mod's directory. Resolve
 * each prefix separately so importing alias.child also follows the alias. */
static void resolve_alias(const char *root_directory, char path[PATH_MAX]) {
    for (unsigned depth = 0; depth < V_MAX_MODULES; depth++) {
        char alias_file[PATH_MAX];
        join_path(alias_file, path, "alias.v");
        if (!regular_file(alias_file)) return;
        const char *source = cf_load_source(alias_file);
        if (!source) cf_die(0, "V: cannot read module alias '%s'", alias_file);
        const char *previous = g_cf.diagnostic_file;
        g_cf.diagnostic_file = alias_file;
        VLexer lex = {.next = source, .token.line = 1};
        v_advance(&lex);
        if (lex.token.kind == V_MODULE) {
            g_cf.diagnostic_file = previous;
            return;
        }
        expect(&lex, '@', "'@' in module alias");
        expect(&lex, '[', "'[' in module alias");
        VToken attribute = expect(&lex, V_NAME, "'alias'");
        if (!cf_str_eq(attribute.text, CF_STR_LIT("alias"))) cf_die(attribute.line, "V: expected an alias attribute");
        expect(&lex, ':', "':' in module alias");
        VToken string = expect(&lex, V_STRING, "a module alias path");
        CfStr target = cf_str(string.text.ptr + 1, string.text.len - 2);
        static const char root[] = "@VMODROOT/";
        if (target.len < sizeof(root) || memcmp(target.ptr, root, sizeof(root) - 1) != 0 || target.len >= PATH_MAX)
            cf_die(string.line, "V: module aliases require a path below @VMODROOT");
        char relative[PATH_MAX];
        cf_str_terminate(relative, cf_str(target.ptr + sizeof(root) - 1, target.len - (sizeof(root) - 1)));
        join_path(path, root_directory, relative);
        expect(&lex, ']', "']' in module alias");
        expect(&lex, V_MODULE, "'module' after alias");
        expect(&lex, V_NAME, "a module name");
        expect(&lex, 0, "end of module alias file");
        g_cf.diagnostic_file = previous;
        if (!directory(path)) cf_die(0, "V: alias '%s' points to missing directory '%s'", alias_file, path);
    }
    cf_die(0, "V: module alias chain is too deep or cyclic");
}

static void resolve_components(const char *root_directory, const char *name, char path[PATH_MAX]) {
    for (const char *start = name; *start;) {
        const char *end = strchr(start, '.');
        if (!end) end = start + strlen(start);
        char part[CF_IDENT_SIZE], joined[PATH_MAX];
        cf_str_terminate(part, cf_str_between(start, end));
        join_path(joined, path, part);
        strcpy(path, joined);
        if (!directory(path)) return;
        resolve_alias(root_directory, path);
        start = *end ? end + 1 : end;
    }
}

static void read_project_manifest(VProgram *program) {
    if (program->manifest_read) return;
    program->manifest_read = true;
    char manifest[PATH_MAX];
    join_path(manifest, program->root, "v.mod");
    if (!regular_file(manifest)) return;
    const char *source = cf_load_source(manifest);
    if (!source) cf_die(0, "V: cannot read module manifest '%s'", manifest);
    const char *previous = g_cf.diagnostic_file;
    g_cf.diagnostic_file = manifest;
    if (CF_CSTR_PREFIX(source, "#V Project#")) source += 11;
    VLexer lex = {.next = source, .token.line = 1};
    v_advance(&lex);
    /* A project can mark its root without declaring package metadata. */
    if (!lex.token.kind) {
        g_cf.diagnostic_file = previous;
        return;
    }
    VToken module = expect(&lex, V_NAME, "'Module' in module manifest");
    if (!cf_str_eq(module.text, CF_STR_LIT("Module"))) cf_die(module.line, "V: expected a Module manifest");
    expect(&lex, '{', "'{' in module manifest");
    unsigned depth = 1;
    while (depth) {
        VToken field = lex.token;
        if (!field.kind) cf_die(field.line, "V: unterminated module manifest");
        v_advance(&lex);
        if (depth == 1 && field.kind == V_NAME && lex.token.kind == ':') {
            bool name = cf_str_eq(field.text, CF_STR_LIT("name"));
            if (name || cf_str_eq(field.text, CF_STR_LIT("base_url"))) {
                v_advance(&lex);
                VToken string = expect(&lex, V_STRING, "a manifest string value");
                CfStr value = cf_str(string.text.ptr + 1, string.text.len - 2);
                if (value.len >= (name ? sizeof(program->project_name) : sizeof(program->base_url)))
                    cf_die(string.line, "V: module manifest value is too long");
                cf_str_terminate(name ? program->project_name : program->base_url, value);
            }
        } else if (field.kind == '{' || field.kind == '[' || field.kind == '(') {
            depth++;
        } else if (field.kind == '}' || field.kind == ']' || field.kind == ')') {
            depth--;
        }
    }
    g_cf.diagnostic_file = previous;
}

static void resolve_local_module(VProgram *program, const char *name, char path[PATH_MAX]) {
    strcpy(path, program->root);
    resolve_components(program->root, name, path);
    if (directory(path)) return;

    read_project_manifest(program);
    size_t prefix = strlen(program->project_name);
    if (!prefix || strncmp(name, program->project_name, prefix) ||
        (name[prefix] && name[prefix] != '.')) return;
    if (name[prefix] == '.') {
        /* A package-qualified submodule starts at the checkout root. */
        strcpy(path, program->root);
        resolve_components(program->root, name + prefix + 1, path);
    } else if (program->base_url[0]) {
        join_path(path, program->root, program->base_url);
    } else {
        strcpy(path, program->root);
    }
}

static bool resolve_module_at(const char *root, const char *dir, const char *name, char path[PATH_MAX]) {
    strcpy(path, dir);
    resolve_components(root, name, path);
    DIR *sources = opendir(path);
    if (!sources) return false;
    bool found = false;
    struct dirent *entry;
    while ((entry = readdir(sources))) {
        if (!module_file(entry->d_name, false)) continue;
        char source[PATH_MAX];
        join_path(source, path, entry->d_name);
        if (regular_file(source)) {
            found = true;
            break;
        }
    }
    closedir(sources);
    return found;
}

static bool resolve_ancestor_module(const VProgram *program, const char *importer,
                                    const char *name, char path[PATH_MAX]) {
    char root[PATH_MAX], dir[PATH_MAX];
    find_project_root(root, importer);
    strcpy(dir, importer);
    /* A v.mod anchors @VMODROOT, but sibling checkouts can live above it. */
    while (strcmp(dir, "/")) {
        char stop[PATH_MAX];
        join_path(stop, dir, ".v.mod.stop");
        if (access(stop, F_OK) == 0) break;
        parent(dir);
        if (strcmp(dir, program->root) && resolve_module_at(root, dir, name, path)) return true;
    }
    return false;
}

int v_find_import(const VFile *file, CfStr name, bool member) {
    if (cf_str_eq(name, CF_STR_LIT("_"))) return -1;
    for (size_t i = 0; i < file->import_count; i++)
        if (file->imports[i].member == member && cf_str_eq(name, file->imports[i].name))
            return file->imports[i].module;
    return -1;
}

static void load_directory(VProgram *program, uint16_t id, bool portable_bits, bool same_module_only);

static int loaded_module(const VProgram *program, const char *canonical) {
    /* A standalone test is a separate main module even when it imports
     * the package in its own directory. */
    bool standalone_test = program->file_count && v_is_test_file(program->files[0].path) &&
                           cf_str_eq(program->modules[0].name, CF_STR_LIT("main"));
    for (uint16_t i = standalone_test ? 1 : 0; i < program->module_count; i++)
        if (!strcmp(program->modules[i].directory, canonical)) return i;
    return -1;
}

static void resolve_vlib_module(VProgram *program, const char *name, char path[PATH_MAX]) {
    const char *root = program->vlib_project_root[0] ? program->vlib_project_root : program->vlib;
    strcpy(path, program->vlib);
    resolve_components(root, name, path);
}

static uint16_t load_import(VProgram *program, const VFile *file, const char *name, int line) {
    char full[PATH_MAX], canonical[PATH_MAX];
    const char *importer = program->modules[file->module].directory;
    bool portable_bits = false;
    resolve_local_module(program, name, full);
    /* Standalone tests may have their own packages next to the entry
     * file, even when the enclosing project is the V library itself. */
    if (!directory(full) && file->module && v_is_test_file(program->files[0].path) &&
        !resolve_module_at(program->root, program->modules[0].directory, name, full))
        full[0] = 0;
    if (!directory(full) &&
        (!strcmp(importer, program->root) || !resolve_module_at(program->root, importer, name, full))) {
        bool math = !strcmp(name, "math");
        discover_vlib(program);
        if (program->vlib[0]) resolve_vlib_module(program, name, full);
        if (program->vlib[0] && directory(full)) {
            portable_bits = !strcmp(name, "math.bits");
        } else if (!resolve_ancestor_module(program, importer, name, full)) {
            if (math) return V_MATH_MODULE;
            if (!program->vlib[0])
                cf_die(line, "V: cannot find module '%s' (set VLIBROOT or VROOT, or put v on PATH)", name);
            cf_die(line, "V: cannot find module '%s' in the project or '%s'", name, program->vlib);
        }
    }
    if (!realpath(full, canonical)) cf_die(line, "V: cannot resolve module directory '%s': %s", full, strerror(errno));
    int loaded = loaded_module(program, canonical);
    if (loaded >= 0) return (uint16_t)loaded;
    if (program->module_count == V_MAX_MODULES) cf_die(line, "V: too many modules");
    uint16_t id = program->module_count++;
    /* Publish the module ID before following imports. All declarations are
     * registered after loading, so a cycle can reuse the same module ID. */
    program->modules[id] = (VModule){.directory = duplicate(canonical)};
    load_directory(program, id, portable_bits, false);
    return id;
}

static int loaded_builtin_import(VProgram *program, const char *name) {
    char full[PATH_MAX], canonical[PATH_MAX];
    resolve_vlib_module(program, name, full);
    return realpath(full, canonical) ? loaded_module(program, canonical) : -1;
}

static void add_import(VFile *file, VToken name, uint16_t module, bool member) {
    if (v_find_import(file, name.text, member) >= 0)
        cf_die(name.line, "V: duplicate import binding '%.*s'", CF_STR_FMT(name.text));
    VImport *imports = cf_vec_reserve(file->imports, &file->import_capacity,
                                     file->import_count + 1, sizeof(*imports));
    if (!imports) cf_die(name.line, "V: cannot allocate imports");
    file->imports = imports;
    file->imports[file->import_count++] = (VImport){name.text, module, member};
}

static void read_imports(VProgram *program, VFile *file, VLexer *lex, bool load) {
    while (take(lex, V_IMPORT)) {
        char name[CF_IDENT_SIZE] = "";
        size_t used = 0;
        VToken first = lex->token, part;
        do {
            part = expect(lex, V_NAME, "a module name");
            if (used + (used != 0) + part.text.len >= sizeof(name)) cf_die(first.line, "V: module name is too long");
            if (used) name[used++] = '.';
            cf_str_terminate(name + used, part.text);
            used += part.text.len;
        } while (take(lex, '.'));
        VToken local = part;
        if (lex->token.kind == V_AS) {
            v_advance(lex);
            local = expect(lex, V_NAME, "an import alias");
        }
        int module = -1;
        if (program) {
            module = load ? load_import(program, file, name, first.line) : loaded_builtin_import(program, name);
            g_cf.diagnostic_file = file->path;
        }
        if (module >= 0) add_import(file, local, (uint16_t)module, false);
        if (take(lex, '{')) {
            do {
                VToken symbol = expect(lex, V_NAME, "an imported member name");
                if (cf_str_eq(symbol.text, CF_STR_LIT("_")))
                    cf_die(symbol.line, "V: expected a named member in the import list");
                if (module >= 0) add_import(file, symbol, (uint16_t)module, true);
            } while (take(lex, ',') && lex->token.kind != '}');
            expect(lex, '}', "'}' after imported members");
        }
    }
}

void v_skip_imports(VLexer *lex) {
    read_imports(NULL, NULL, lex, false);
}

/* AUDIT[ORANGE] V-19 (source): overwrites g_cf.diagnostic_file without restoring on normal return */
static void load_file(VProgram *program, uint16_t module_id, const char *path, const char *source,
                      bool same_module_only) {
    if (program->file_count == V_MAX_FILES) cf_die(0, "V: too many source files");
    VFile *file = &program->files[program->file_count++];
    const char *previous = g_cf.diagnostic_file;
    file->module = module_id;
    file->path = path ? duplicate(path) : NULL;
    if (!source) {
        file->owned_source = cf_load_source_owned(path);
        if (!file->owned_source) {
            char message[sizeof(g_cf.last_err)];
            memcpy(message, g_cf.last_err, sizeof(message));
            cf_die(0, "V: %s", message + sizeof("cfabric: ") - 1);
        }
        source = file->owned_source;
    }
    g_cf.diagnostic_file = file->path;
    VLexer lex = {.next = source, .token.line = 1};
    v_advance(&lex);
    /* Consume attributes only when they belong to the module. */
    VLexer header = lex;
    /* Leading C includes precede the module in translated source. Leave
     * them in the declaration stream for the bridge registration pass. */
    while (header.token.kind == '#') {
        do { v_advance(&header); } while (header.token.kind && !header.newline_before);
    }
    bool translated = false;
    while (take(&header, '@') && take(&header, '[')) {
        do {
            if (header.token.kind != V_NAME) break;
            if (cf_str_eq(header.token.text, CF_STR_LIT("translated"))) translated = true;
            /* Any attribute may precede the module declaration (e.g.
             * @[manualfree], @[has_globals; manualfree]); skip its name
             * and let the ']' / module check below validate the shape. */
            v_advance(&header);
        } while (take(&header, ';'));
        if (!take(&header, ']')) break;
        if (header.token.kind == V_MODULE) {
            if (lex.token.kind != '#') lex = header;
            file->translated = translated;
            break;
        }
    }
    CfStr name = CF_STR_LIT("main");
    file->declares_module = take(&lex, V_MODULE);
    if (file->declares_module) name = expect(&lex, V_NAME, "a module name").text;
    VModule *module = &program->modules[module_id];
    if (module->name.len && !cf_str_eq(name, module->name)) {
        if (same_module_only) {
            free(file->path);
            free(file->owned_source);
            *file = (VFile){0};
            program->file_count--;
            g_cf.diagnostic_file = previous;
            return;
        }
        cf_die(1, "V: directory contains both module '%.*s' and '%.*s'", CF_STR_FMT(module->name), CF_STR_FMT(name));
    }
    module->name = name;
    read_imports(program, file, &lex, true);
    file->declarations = lex;
}

static bool matching_builtin_function(VLexer lex, CfStr name, CfStr receiver) {
    if (!take(&lex, V_FN)) return false;
    if (cf_str_eq(receiver, CF_STR_LIT("C"))) {
        if (!cf_str_eq(lex.token.text, receiver) || !take(&lex, V_NAME) || !take(&lex, '.')) return false;
    } else if (receiver.len) {
        if (!take(&lex, '(')) return false;
        take(&lex, V_MUT);
        if (!take(&lex, V_NAME)) return false;
        take(&lex, '&');
        if (receiver.len > 2 && receiver.ptr[0] == '[' && receiver.ptr[1] == ']') {
            if (!take(&lex, '[') || !take(&lex, ']')) return false;
            receiver.ptr += 2;
            receiver.len -= 2;
        }
        if (!cf_str_eq(lex.token.text, receiver) ||
            !take(&lex, V_NAME) || !take(&lex, ')')) return false;
    }
    return lex.token.kind == V_NAME && cf_str_eq(lex.token.text, name) &&
           take(&lex, V_NAME) && lex.token.kind == '(';
}

typedef struct {
    CfStr name, receiver;
    int kind;
    bool local;
    VCondition test_condition;
    void *context;
} VBuiltinSearch;

static bool search_builtin_scope(VLexer lex, const VBuiltinSearch *search, VLexer *declaration, unsigned depth);

static bool builtin_branch(VLexer *branch, VLexer *body, VLexer *condition) {
    int keyword = branch->token.kind;
    if (keyword != V_CT_IF && keyword != V_CT_ELSE) return false;
    v_advance(branch);
    if (keyword == V_CT_IF || take(branch, V_CT_IF)) {
        *condition = *branch;
        while (branch->token.kind && branch->token.kind != '{') {
            if (branch->token.kind == '(') v_skip_group(branch, '(');
            else v_advance(branch);
        }
    } else {
        *condition = (VLexer){0};
    }
    if (branch->token.kind != '{') return false;
    *body = *branch;
    v_advance(body);
    v_skip_group(branch, '{');
    return true;
}

static void read_header_imports(VProgram *program, VFile *file, VLexer lex, bool load,
                                VCondition test_condition, void *context, unsigned depth) {
    if (depth == 128) cf_die(lex.token.line, "V: conditional import nesting limit exceeded");
    for (;;) {
        read_imports(program, file, &lex, load);
        if (lex.token.kind != V_CT_IF) return;
        VLexer after = lex, body, condition;
        bool imports = false;
        while (builtin_branch(&after, &body, &condition)) {
            imports |= body.token.kind == V_IMPORT || body.token.kind == V_CT_IF;
            if (after.token.kind != V_CT_ELSE) break;
        }
        if (!imports) return;
        while (builtin_branch(&lex, &body, &condition)) {
            if (!condition.token.kind || test_condition(context, condition)) {
                read_header_imports(program, file, body, load, test_condition, context, depth + 1);
                break;
            }
            if (lex.token.kind != V_CT_ELSE) break;
        }
        lex = after;
    }
}

void v_bind_builtin_imports(VProgram *program, uint16_t id, VCondition test_condition, void *context) {
    VFile *file = &program->files[id];
    if (file->builtin_imports_bound) return;
    file->builtin_imports_bound = true;
    VLexer header = {.next = file->owned_source, .token.line = 1};
    v_advance(&header);
    if (take(&header, V_MODULE)) expect(&header, V_NAME, "a builtin module name");
    read_header_imports(program, file, header, false, test_condition, context, 0);
}

static bool search_builtin_conditional(VLexer *lex, const VBuiltinSearch *search, VLexer *declaration,
                                       unsigned depth) {
    if (depth == 128) cf_die(lex->token.line, "V: builtin conditional nesting limit exceeded");
    VLexer start = *lex, scan = start, body, condition;
    /* Avoid evaluating guards on declarations the program never uses. */
    bool possible = false;
    while (builtin_branch(&scan, &body, &condition)) {
        if (!possible) possible = search_builtin_scope(body, search, NULL, depth + 1);
        if (!condition.token.kind || scan.token.kind != V_CT_ELSE) break;
    }
    *lex = scan;
    if (!possible || !declaration) return possible;
    while (builtin_branch(&start, &body, &condition)) {
        if (!condition.token.kind || search->test_condition(search->context, condition))
            return search_builtin_scope(body, search, declaration, depth + 1);
        if (start.token.kind != V_CT_ELSE) break;
    }
    return false;
}

/* Keep the lexer position before attributes, leaving receiver matching,
 * access checks and parsing to the normal declaration reader. */
typedef struct {
    VLexer start;
    size_t next;
} VBuiltinCandidate;

enum { BUILTIN_BUCKETS = 64 };
typedef struct VBuiltinIndex {
    VLexer cursor;
    size_t heads[BUILTIN_BUCKETS];
    CF_VEC(VBuiltinCandidate) candidates;
} VBuiltinIndex;

static void index_builtin(VBuiltinIndex *index, VLexer start, VLexer head) {
    int kind = head.token.kind;
    if (kind != V_FN && kind != V_STRUCT && kind != V_ENUM && kind != V_CONST) return;
    v_advance(&head);
    if (kind == V_FN && head.token.kind == '(') v_skip_group(&head, '(');
    if (head.token.kind != V_NAME) return;
    size_t bucket = cf_str_hash(head.token.text) % BUILTIN_BUCKETS;
    VBuiltinCandidate *items = cf_vec_reserve(index->candidates.data, &index->candidates.capacity,
                                             index->candidates.count + 1, sizeof(*items));
    if (!items) cf_die(start.token.line, "V: cannot index builtin declarations");
    index->candidates.data = items;
    items[index->candidates.count++] = (VBuiltinCandidate){start, index->heads[bucket]};
    index->heads[bucket] = index->candidates.count;
}

static bool builtin_matches(VLexer head, const VBuiltinSearch *search) {
    int kind = search->kind;
    if (kind == V_FN) return matching_builtin_function(head, search->name, search->receiver);
    return take(&head, kind) && head.token.kind == V_NAME && cf_str_eq(head.token.text, search->name) &&
           take(&head, V_NAME) && (kind == V_CONST ? head.token.kind == '=' : head.token.kind == '{' ||
                                   (kind == V_ENUM && head.token.kind == V_AS));
}

static bool builtin_head(VLexer *lex) {
    while (take(lex, '@') && lex->token.kind == '[') v_skip_group(lex, '[');
    return take(lex, V_PUB);
}

static bool scan_builtin_scope(VLexer lex, const VBuiltinSearch *search, VLexer *declaration,
                               unsigned depth, VBuiltinIndex *index) {
    while (lex.token.kind && lex.token.kind != '}') {
        if (lex.token.kind == V_CT_IF && search->test_condition) {
            if (search_builtin_conditional(&lex, search, declaration, depth)) return true;
            continue;
        }
        if (lex.token.kind == '{') {
            v_skip_group(&lex, '{');
            continue;
        }
        VLexer start = lex;
        bool public = builtin_head(&lex);
        if (index) index_builtin(index, start, lex);
        bool match = (public || search->local) && builtin_matches(lex, search);
        if (lex.token.kind && lex.token.text.ptr == start.token.text.ptr) v_advance(&lex);
        if (match) {
            if (declaration) *declaration = start;
            if (index) index->cursor = lex;
            return true;
        }
    }
    if (index) index->cursor = lex;
    return false;
}

static bool search_builtin_scope(VLexer lex, const VBuiltinSearch *search, VLexer *declaration, unsigned depth) {
    return scan_builtin_scope(lex, search, declaration, depth, NULL);
}

static bool search_builtin_index(VBuiltinIndex *index, const VBuiltinSearch *search, VLexer *declaration) {
    size_t bucket = cf_str_hash(search->name) % BUILTIN_BUCKETS;
    const VBuiltinCandidate *first = NULL;
    /* Chains run backwards. Keep the earliest matching declaration. */
    for (size_t i = index->heads[bucket]; i;) {
        const VBuiltinCandidate *candidate = &index->candidates.data[i - 1];
        VLexer head = candidate->start;
        if ((builtin_head(&head) || search->local) && builtin_matches(head, search)) first = candidate;
        i = candidate->next;
    }
    if (first) {
        if (declaration) *declaration = first->start;
        return true;
    }
    /* Stop at a match. Unused portions of a builtin may use syntax outside
     * the frontend's subset, so indexing must stay as lazy as lookup. */
    return scan_builtin_scope(index->cursor, search, declaration, 0, index);
}

static bool contains_symbol(const char *source, const char *symbol, size_t len) {
    for (const char *match = source; (match = strstr(match, symbol)); match++) {
        if ((match == source || !v_name_char((unsigned char)match[-1])) &&
            !v_name_char((unsigned char)match[len])) return true;
    }
    return false;
}

static int find_builtin_in_file(VProgram *program, VBuiltinEntry *entry, const char *symbol,
                                const VBuiltinSearch *search, VLexer *declaration) {
    const char *path = entry->path;
    if (entry->file == -2) {
        entry->source = cf_load_source_owned(path);
        entry->file = -1;
    }
    int id = entry->file;
    bool loaded = id >= 0;
    char *source = loaded ? program->files[id].owned_source : entry->source;
    if (!source || !search->name.len) return -1;
    /* Conditional C declarations need the active branch for each lookup. */
    VBuiltinIndex *index = search->test_condition ? NULL : entry->index;
    if ((!index || index->cursor.token.kind) && !contains_symbol(source, symbol, search->name.len)) return -1;
    const char *saved = g_cf.diagnostic_file;
    g_cf.diagnostic_file = path;
    bool found;
    if (search->test_condition) {
        VLexer lex = {.next = source, .token.line = 1};
        v_advance(&lex);
        found = search_builtin_scope(lex, search, declaration, 0);
    } else {
        if (!index) {
            index = entry->index = calloc(1, sizeof(*index));
            if (!index) cf_die(0, "V: cannot allocate builtin index");
            index->cursor = (VLexer){.next = source, .token.line = 1};
            v_advance(&index->cursor);
        }
        found = search_builtin_index(index, search, declaration);
    }
    if (!loaded && found) {
        if (program->file_count == V_MAX_FILES) cf_die(0, "V: too many source files");
        id = program->file_count++;
        program->files[id] = (VFile){.path = duplicate(path), .owned_source = source,
                                      .module = V_BUILTIN_NAMESPACE};
        entry->file = id;
        entry->source = NULL;
    }
    g_cf.diagnostic_file = saved;
    return found ? id : -1;
}

static int compare_paths(const void *a, const void *b) {
    const char *left = *(char *const *)a, *right = *(char *const *)b;
    CfStr ignored;
    int left_rank = source_rank(left, &ignored);
    int right_rank = source_rank(right, &ignored);
    return left_rank == right_rank ? strcmp(left, right) : left_rank - right_rank;
}

static bool overridden_default(const char *path, char **paths, size_t count) {
    bool negated;
    if (define_marker(strrchr(path, '/') + 1, &negated)) return false;
    CfStr stem = source_stem(path);
    static const char marker[] = "_default";
    if (stem.len < sizeof(marker) || memcmp(stem.ptr + stem.len - (sizeof(marker) - 1),
                                          marker, sizeof(marker) - 1)) return false;
    CfStr base = cf_str(stem.ptr, stem.len - (sizeof(marker) - 1));
    for (size_t i = 0; i < count; i++) {
        if (define_marker(strrchr(paths[i], '/') + 1, &negated)) continue;
        CfStr other = source_stem(paths[i]);
        if (other.len <= base.len + 1 || other.ptr[base.len] != '_' ||
            memcmp(other.ptr, base.ptr, base.len)) continue;
        const char *platform = platform_suffix(other);
        if (platform && other.len == base.len + 1 + strlen(platform)) return true;
    }
    return false;
}

typedef struct {
    char **data;
    size_t count, capacity;
} VSourceFiles;

static VSourceFiles list_sources(const char *path, DIR *dir, bool builtin) {
    VSourceFiles files = {0};
    struct dirent *entry;
    while ((entry = readdir(dir))) {
        if (!module_file(entry->d_name, builtin)) continue;
        char full[PATH_MAX];
        join_path(full, path, entry->d_name);
        if (!regular_file(full)) continue;
        char **paths = cf_vec_reserve(files.data, &files.capacity, files.count + 1, sizeof(*paths));
        if (!paths) cf_die(0, "V: cannot allocate module file list");
        files.data = paths;
        files.data[files.count++] = duplicate(full);
    }
    closedir(dir);
    if (files.count) qsort(files.data, files.count, sizeof(*files.data), compare_paths);
    return files;
}

static void free_source_list(VSourceFiles files) {
    for (size_t i = 0; i < files.count; i++) free(files.data[i]);
    free(files.data);
}

static int find_builtin_declaration(VProgram *program, CfStr name, CfStr receiver, bool local,
                                    int kind, VLexer *declaration) {
    char symbol[CF_IDENT_SIZE];
    if (name.len >= sizeof(symbol)) return -1;
    cf_str_terminate(symbol, name);
    discover_vlib(program);
    if (!program->vlib[0]) return -1;
    VBuiltinCache *cache = &program->builtin;
    if (!cache->entries) {
        char directory[PATH_MAX];
        join_path(directory, program->vlib, "builtin");
        DIR *dir = opendir(directory);
        if (!dir) return -1;
        VSourceFiles files = list_sources(directory, dir, true);
        cache->entries = calloc(files.count + 1, sizeof(*cache->entries));
        if (!cache->entries) cf_die(0, "V: cannot allocate builtin source cache");
        for (size_t i = 0; i < files.count; i++) {
            if (overridden_default(files.data[i], files.data, files.count)) continue;
            cache->entries[cache->entry_count++] = (VBuiltinEntry){.path = duplicate(files.data[i]), .file = -2};
        }
        free_source_list(files);
    }
    if (!cache->entry_count) return -1;

    for (size_t i = 0; i < cache->match_count; i++) {
        const VBuiltinMatch *match = &cache->matches[i];
        if (match->kind == kind && match->local == local && cf_str_eq(match->name, name) &&
            cf_str_eq(match->receiver, receiver)) {
            if (match->file >= 0 && declaration) *declaration = match->declaration;
            return match->file;
        }
    }

    VBuiltinSearch search = {.name = name, .receiver = receiver, .local = local, .kind = kind};
    int found = -1;
    /* More specialized source files override their common counterparts. */
    for (size_t i = cache->entry_count; i && found < 0; i--) {
        VBuiltinEntry *entry = &cache->entries[i - 1];
        if (cache->c_functions.path && !strcmp(entry->path, cache->c_functions.path))
            entry = &cache->c_functions;
        found = find_builtin_in_file(program, entry, symbol, &search, declaration);
    }
    if (declaration) {
        VBuiltinMatch *matches = cf_vec_reserve(cache->matches, &cache->match_capacity,
                                                cache->match_count + 1, sizeof(*matches));
        if (!matches) cf_die(0, "V: cannot allocate builtin match cache");
        cache->matches = matches;
        matches[cache->match_count++] = (VBuiltinMatch){
            .name = name, .receiver = receiver, .declaration = found >= 0 ? *declaration : (VLexer){0},
            .kind = kind, .file = found, .local = local,
        };
    }
    return found;
}

int v_find_builtin_function(VProgram *program, CfStr name, CfStr receiver, bool local,
                            VLexer *declaration) {
    return find_builtin_declaration(program, name, receiver, local, V_FN, declaration);
}

int v_find_builtin_record(VProgram *program, CfStr name, bool local, VLexer *declaration) {
    return find_builtin_declaration(program, name, (CfStr){0}, local, V_STRUCT, declaration);
}

int v_find_builtin_enum(VProgram *program, CfStr name, bool local, VLexer *declaration) {
    return find_builtin_declaration(program, name, (CfStr){0}, local, V_ENUM, declaration);
}

int v_find_builtin_constant(VProgram *program, CfStr name, bool local, VLexer *declaration) {
    return find_builtin_declaration(program, name, (CfStr){0}, local, V_CONST, declaration);
}

/* Only builtin bodies can see private C declarations in other builtin
 * files. The caller already loaded the target-filtered builtin index. */
int v_find_local_builtin_c_function(VProgram *program, CfStr name, VCondition test_condition,
                                    void *context, VLexer *declaration) {
    char symbol[CF_IDENT_SIZE];
    if (name.len >= sizeof(symbol)) return -1;
    cf_str_terminate(symbol, name);
    VBuiltinSearch search = {.name = name, .receiver = CF_STR_LIT("C"), .kind = V_FN,
                            .local = true, .test_condition = test_condition, .context = context};
    for (size_t i = 0; i < program->builtin.entry_count; i++) {
        VBuiltinEntry *entry = &program->builtin.entries[i];
        if (!suffix(entry->path, ".c.v") || suffix(entry->path, "/cfns.c.v")) continue;
        int file = find_builtin_in_file(program, entry, symbol, &search, declaration);
        if (file >= 0) return file;
    }
    return -1;
}

int v_find_builtin_c_function(VProgram *program, CfStr name, VCondition test_condition,
                              void *context, VLexer *declaration) {
    char symbol[CF_IDENT_SIZE];
    if (name.len >= sizeof(symbol)) return -1;
    cf_str_terminate(symbol, name);
    discover_vlib(program);
    if (!program->vlib[0]) return -1;
    char directory[PATH_MAX], path[PATH_MAX];
    join_path(directory, program->vlib, "builtin");
    join_path(path, directory, "cfns.c.v");
    if (!regular_file(path)) return -1;
    VBuiltinSearch search = {.name = name, .receiver = CF_STR_LIT("C"), .kind = V_FN,
                            .local = true, .test_condition = test_condition, .context = context};
    VBuiltinCache *cache = &program->builtin;
    VBuiltinEntry *entry = &cache->c_functions;
    if (!entry->path) {
        for (size_t i = 0; i < cache->entry_count; i++)
            if (!strcmp(cache->entries[i].path, path))
                return find_builtin_in_file(program, &cache->entries[i], symbol, &search, declaration);
        *entry = (VBuiltinEntry){.path = duplicate(path), .file = -2};
    }
    return find_builtin_in_file(program, entry, symbol, &search, declaration);
}

static void load_directory(VProgram *program, uint16_t id, bool portable_bits, bool same_module_only) {
    const char *path = program->modules[id].directory;
    DIR *dir = opendir(path);
    if (!dir) cf_die(0, "V: cannot open module directory '%s': %s", path, strerror(errno));
    VSourceFiles files = list_sources(path, dir, false);
    if (!files.count && !same_module_only) cf_die(0, "V: no source files in module directory '%s'", path);
    if (portable_bits) {
        char standard[PATH_MAX];
        join_path(standard, path, "bits.v");
        portable_bits = regular_file(standard);
    }
    /* A file entry has already been loaded, possibly under a relative path or alias. */
    struct stat entry;
    bool have_entry = same_module_only && stat(program->files[0].path, &entry) == 0;
    for (size_t i = 0; i < files.count; i++) {
        if (have_entry && same_file(files.data[i], &entry)) continue;
        const char *name = strrchr(files.data[i], '/') + 1;
        /* The installed bits module includes portable versions of its asm routines. */
        if (portable_bits && (!strcmp(name, "bits.arm64.v") || !strcmp(name, "bits.amd64.v"))) continue;
        if (!overridden_default(files.data[i], files.data, files.count))
            load_file(program, id, files.data[i], NULL, same_module_only);
    }
    free_source_list(files);
}

/* Builtin methods are registered on first use, after the module passes.
 * Bring in the library used by numeric string conversions before those
 * passes, without making strconv visible to the importing source. */
static bool uses_numeric_conversion(VLexer lex) {
    static const char *names[] = {"int", "i8", "i16", "i32", "i64", "u8", "u16", "u32", "u64",
                                  "f32", "f64", "parse_int", "parse_uint"};
    while (lex.token.kind) {
        /* Interpolated expressions are one token until body lowering. */
        if (lex.token.kind == V_INTERPOLATED_STRING) {
            CfStr text = lex.token.text;
            if (memchr(text.ptr, '.', text.len)) return true;
            for (size_t i = 0; i + 3 <= text.len; i++) {
                if (text.ptr[i] == 'f' && (!memcmp(text.ptr + i, "f32", 3) || !memcmp(text.ptr + i, "f64", 3)))
                    return true;
            }
        }
        if (lex.token.kind == V_FLOAT || (lex.token.kind == V_NAME &&
            (cf_str_eq(lex.token.text, CF_STR_LIT("f32")) || cf_str_eq(lex.token.text, CF_STR_LIT("f64")))))
            return true;
        if (!take(&lex, '.')) {
            v_advance(&lex);
            continue;
        }
        /* A reflected spread can generate string.int() and similar
         * conversions for parameters only known during specialization. */
        if (lex.token.kind == '$' && lex.token.text.len > 1) {
            VLexer call = lex;
            v_advance(&call);
            if (take(&call, '(')) {
                while (call.token.kind && call.token.kind != ')') {
                    if (call.token.kind == V_INCLUSIVE) return true;
                    int k = call.token.kind;
                    if (k == '(' || k == '[' || k == '{') {
                        if (!v_skip_group(&call, k)) break;
                    } else v_advance(&call);
                }
            }
        }
        if (lex.token.kind != V_NAME) continue;
        CfStr name = lex.token.text;
        v_advance(&lex);
        if (lex.token.kind == '(')
            for (size_t i = 0; i < sizeof(names) / sizeof(*names); i++)
                if (cf_str_eq(name, cf_str_cstr(names[i]))) return true;
    }
    return false;
}

static void load_numeric_conversions(VProgram *program) {
    discover_vlib(program);
    if (!program->vlib[0]) return;
    char path[PATH_MAX], canonical[PATH_MAX];
    resolve_vlib_module(program, "strconv", path);
    if (!realpath(path, canonical) || loaded_module(program, canonical) >= 0) return;
    if (program->module_count == V_MAX_MODULES) cf_die(0, "V: too many modules");
    uint16_t id = program->module_count++;
    program->modules[id] = (VModule){.directory = duplicate(canonical)};
    load_directory(program, id, false, false);
}

void v_load_program(VProgram *program, const char *path, const char *source,
                    VCondition test_condition, void *context, bool library) {
    char canonical[PATH_MAX];
    if (!realpath(path ? path : ".", canonical)) cf_die(0, "V: cannot find input '%s'", path ? path : ".");
    bool grouped = path && directory(canonical);
    /* An entry file spells its name `main.v`, `main.c.v`, `main_linux.v` and
     * so on. Any of them owns the sibling sources of its module. */
    const char *base = strrchr(canonical, '/');
    base = base ? base + 1 : canonical;
    bool main_file = path && CF_CSTR_PREFIX(base, "main") && (base[4] == '.' || base[4] == '_');
    if (path && !grouped) parent(canonical);
    find_project_root(program->root, canonical);
    program->module_count = 1;
    program->modules[0] = (VModule){.directory = duplicate(canonical)};
    if (grouped) {
        load_directory(program, 0, false, false);
    } else {
        load_file(program, 0, path, source, false);
        CfStr name = program->modules[0].name;
        bool application = main_file && cf_str_eq(name, CF_STR_LIT("main"));
        bool test = v_is_test_file(path) && !cf_str_eq(name, CF_STR_LIT("builtin"));
        bool module_object = library && !cf_str_eq(name, CF_STR_LIT("main"));
        if (program->files[0].declares_module && (application || test || module_object))
            load_directory(program, 0, false, true);
    }
    bool conversions = false;
    for (uint16_t i = 0; i < program->file_count; i++) {
        VFile *file = &program->files[i];
        g_cf.diagnostic_file = file->path;
        read_header_imports(program, file, file->declarations, true, test_condition, context, 0);
        if (!conversions && uses_numeric_conversion(file->declarations)) {
            conversions = true;
            load_numeric_conversions(program);
        }
    }
}

void v_check_output(const VProgram *program, const char *path) {
    struct stat output;
    if (!path || stat(path, &output)) return;
    for (uint16_t i = 0; i < program->file_count; i++) {
        if (same_file(program->files[i].path, &output))
            cf_die(0, "output '%s' is an input file", path);
    }
}

static void free_builtin_entry(VBuiltinEntry *entry) {
    if (entry->index) free(entry->index->candidates.data);
    free(entry->index);
    free(entry->source);
    free(entry->path);
}

void v_free_program(VProgram *program) {
    for (uint16_t i = 0; i < program->file_count; i++) {
        free(program->files[i].path);
        free(program->files[i].owned_source);
        free(program->files[i].imports);
    }
    for (uint16_t i = 0; i < program->module_count; i++) free(program->modules[i].directory);
    for (size_t i = 0; i < program->manifest_count; i++) free(program->manifests[i].path);
    free(program->manifests);
    VBuiltinCache *builtin = &program->builtin;
    for (size_t i = 0; i < builtin->entry_count; i++) free_builtin_entry(&builtin->entries[i]);
    free(builtin->entries);
    free(builtin->matches);
    free_builtin_entry(&builtin->c_functions);
    *program = (VProgram){0};
}
